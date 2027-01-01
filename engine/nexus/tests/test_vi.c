// SPDX-License-Identifier: GPL-3.0-or-later
// vi:u and the buffer queue through libnx's client code: the session calls follow libnx's
// services/vi.c (commands, argument layouts, buffer attributes); the binder protocol is libnx's own
// display/binder.c, parcel.c and, with GCC, buffer_producer.c (unmodified, see
// tests/third_party/libnx/README.md). binderTransactParcel is supplied here so the parcels travel
// through guest memory; it sends what libnx's does. Kernel side: tests/test_ipc_harness.cpp.
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "switch/display/binder.h"
#include "switch/display/parcel.h"
#include "switch/display/types.h"
#include "switch/nvidia/graphic_buffer.h"
#include "switch/sf/service.h"
#include "switch/sf/tipc.h"
#ifdef NX_GNU_C
#include "switch/display/buffer_producer.h"
#endif

Handle nx_connect_sm(void);
u64 nx_buffer(void);
void nx_write(u64 addr, const void* src, size_t n);
void nx_read(u64 addr, void* dst, size_t n);
int nx_event_signaled(u32 handle);
void nx_event_clear(u32 handle);
void nx_advance_ms(u64 ms);
u64 nx_frame_count(void);
int nx_gpu_thread(void);
u32 nx_frame_format(u64 index);
int nx_frame(u64 i, u64* layer, u32* w, u32* h, u32* layout, u32* pitch, u8* first, size_t n);
u32 nx_nv_buffer(u32 size, u64 addr); // test_nv.c

static int checks, failures;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; printf("FAIL " __VA_ARGS__); printf("\n"); } } while (0)
#define NV_GAP 0xF601u
#define GPTR(a) ((void*)(uintptr_t)(a))
static u64 ParcelIn(void) { return nx_buffer() + 0x10000; }
static u64 ParcelOut(void) { return nx_buffer() + 0x11000; }
static u64 Window(void) { return nx_buffer() + 0x12000; }

// libnx's binderTransactParcel (3.0.0+ form: TransactParcelAuto), through guest memory
Result binderTransactParcel(Binder* b, u32 code, void* data, size_t data_size, void* reply, size_t reply_size, u32 flags) {
    if (!b->created || !b->initialized) return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    const struct { s32 session_id; u32 code; u32 flags; } in = {b->id, code, flags};
    nx_write(ParcelIn(), data, data_size);
    Result rc = serviceDispatchIn(b->relay, 3, in,
        .buffer_attrs = { SfBufferAttr_HipcAutoSelect | SfBufferAttr_In, SfBufferAttr_HipcAutoSelect | SfBufferAttr_Out },
        .buffers = { { GPTR(ParcelIn()), data_size }, { GPTR(ParcelOut()), reply_size } });
    if (!rc) nx_read(ParcelOut(), reply, reply_size);
    return rc;
}

static Service g_vi, g_ads, g_relay;
#define BINDER_ERR(e) MAKERESULT(Module_LibnxBinder, LibnxBinderError_##e)

static Result session(Service* s, u32 cmd, Service* out) { return serviceDispatch(s, cmd, .out_num_objects = 1, .out_objects = out); }

static u64 AmLayer(void) { // appletOE -> proxy -> ISelfController::CreateManagedDisplayLayer, as libnx does it
    TipcService sm;
    tipcCreate(&sm, nx_connect_sm());
    tipcDispatch(&sm, 0, .in_send_pid = true);
    u64 name = 0;
    memcpy(&name, "appletOE", 8);
    Handle h = 0;
    tipcDispatchIn(&sm, 1, name, .out_handle_attrs = { SfOutHandleAttr_HipcMove }, .out_handles = &h);
    Service oe, proxy, self;
    serviceCreate(&oe, h);
    serviceConvertToDomain(&oe);
    u64 pid = 0;
    serviceDispatchIn(&oe, 0, pid, .in_send_pid = true, .in_num_handles = 1, .in_handles = { 0xFFFF8001 }, .out_num_objects = 1, .out_objects = &proxy);
    session(&proxy, 1, &self);
    u64 layer = 0;
    CHECK(serviceDispatchOut(&self, 40, layer) == 0 && layer, "am CreateManagedDisplayLayer");
    return layer;
}

static void Sessions(void) {
    TipcService sm;
    tipcCreate(&sm, nx_connect_sm());
    tipcDispatch(&sm, 0, .in_send_pid = true);
    Handle h = 0;
    u64 name = 0;
    // the manager's service, which homebrew asks for first (libnx's viInitialize): 2 GetDisplayService(1) with its sub-services
    memcpy(&name, "vi:m", 4);
    Service vim, mads, relay, sys, man, indirect;
    const u32 manager = 1;
    CHECK(tipcDispatchIn(&sm, 1, name, .out_handle_attrs = { SfOutHandleAttr_HipcMove }, .out_handles = &h) == 0, "vi:m from sm:");
    serviceCreate(&vim, h);
    CHECK(serviceDispatchIn(&vim, 2, manager, .out_num_objects = 1, .out_objects = &mads) == 0 && session(&mads, 100, &relay) == 0 && session(&mads, 101, &sys) == 0 &&
          session(&mads, 102, &man) == 0 && session(&mads, 103, &indirect) == 0, "vi:m: the system's and the manager's display services");
    const u64 display1 = 1;
    struct { s32 w, h; } logical = {0, 0};
    s64 zmax = 0;
    CHECK(serviceDispatchInOut(&sys, 1203, display1, logical) == 0 && logical.w == 1280 && logical.h == 720 && serviceDispatchInOut(&sys, 1202, display1, zmax) == 0 && zmax > 0, "their view of the display");
    serviceClose(&indirect); serviceClose(&man); serviceClose(&sys); serviceClose(&relay); serviceClose(&mads); serviceClose(&vim);
    memcpy(&name, "vi:u", 4);
    CHECK(tipcDispatchIn(&sm, 1, name, .out_handle_attrs = { SfOutHandleAttr_HipcMove }, .out_handles = &h) == 0, "vi:u from sm:");
    serviceCreate(&g_vi, h);
    const u32 one = 1, zero = 0;
    Service bad;
    CHECK(serviceDispatchIn(&g_vi, 0, one, .out_num_objects = 1, .out_objects = &bad) == 0xA72, "vi:u GetDisplayService(1): 0xA72");
    CHECK(serviceDispatchIn(&g_vi, 0, zero, .out_num_objects = 1, .out_objects = &g_ads) == 0, "vi:u GetDisplayService(0)");
    CHECK(session(&g_ads, 101, &bad) == 0xA72 && session(&g_ads, 102, &bad) == 0xA72, "system/manager display services from vi:u: 0xA72");
    CHECK(session(&g_ads, 100, &g_relay) == 0, "GetRelayService");
}

typedef struct { char data[0x40]; } DisplayName;

static void Display(u64* display_id, Handle* vsync) {
    DisplayName dn = {{0}};
    strcpy(dn.data, "Television");
    u64 id = 0, external = 0;
    CHECK(serviceDispatchInOut(&g_ads, 1010, dn, id) == MAKERESULT(114, 7), "OpenDisplay of a name that the console does not have: NotFound");
    memset(&dn, 0, sizeof dn);
    strcpy(dn.data, "External");
    CHECK(serviceDispatchInOut(&g_ads, 1010, dn, external) == 0 && external && serviceDispatchIn(&g_ads, 1020, external) == 0, "OpenDisplay(External), closed again");
    memset(&dn, 0, sizeof dn);
    strcpy(dn.data, "Default");
    CHECK(serviceDispatchInOut(&g_ads, 1010, dn, id) == 0 && id && id != external, "OpenDisplay(Default)");
    struct { s64 w, h; } res = {0, 0};
    CHECK(serviceDispatchInOut(&g_ads, 1102, id, res) == 0 && res.w == 1920 && res.h == 1080, "GetDisplayResolution: 1080p (switchbrew)");
    Handle ev = 0;
    CHECK(serviceDispatchIn(&g_ads, 5202, id, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &ev) == 0 && ev, "GetDisplayVsyncEvent");
    nx_event_clear(ev);
    nx_advance_ms(10);
    CHECK(!nx_event_signaled(ev), "no vsync after 10 ms");
    nx_advance_ms(7);
    CHECK(nx_event_signaled(ev), "vsync after 17 ms (60 Hz)");
    *display_id = id;
    *vsync = ev;
}

static s32 OpenLayer(u64 display, u64 layer) {
    DisplayName dn = {{0}};
    strcpy(dn.data, "Default");
    const struct { DisplayName name; u64 layer_id; u64 aruid; } in = {dn, layer, 0x100};
    u64 size = 0;
    Result rc = serviceDispatchInOut(&g_ads, 2020, in, size, .in_send_pid = true,
        .buffer_attrs = { SfBufferAttr_Out | SfBufferAttr_HipcMapAlias }, .buffers = { { GPTR(Window()), 0x100 } });
    CHECK(rc == 0 && size >= 0x10 && size <= 0x100, "OpenLayer (0x%x)", rc);
    u8 w[0x100];
    nx_read(Window(), w, sizeof w);
    // libnx's viCreateLayer: the parcel header, then the binder id at payload word 2
    ParcelHeader* hdr = (ParcelHeader*)w;
    CHECK(hdr->payload_off + hdr->payload_size <= size && hdr->payload_size >= 3 * 4, "native window parcel bounds");
    const u32* payload = (const u32*)&w[hdr->payload_off];
    CHECK(payload[0] == 2 && !memcmp(&w[hdr->payload_off + 0x18], "dispdrv", 8), "native window: 2, ..., \"dispdrv\" (switchbrew)");
    (void)display;
    return (s32)payload[2];
}

#ifdef NX_GNU_C
static void FillBuffer(NvGraphicBuffer* g, u32 nvmap_id, u32 w, u32 h) {
    memset(g, 0, sizeof *g);
    g->header.num_ints = (sizeof(NvGraphicBuffer) - sizeof(NativeHandle)) / 4;
    g->unk0 = -1;
    g->nvmap_id = nvmap_id;
    g->magic = 0xDAFFCAFF;
    g->pid = 42;
    g->usage = GRALLOC_USAGE_HW_COMPOSER | GRALLOC_USAGE_HW_RENDER | GRALLOC_USAGE_HW_TEXTURE;
    g->format = g->ext_format = PIXEL_FORMAT_RGBA_8888;
    g->stride = w;
    g->total_size = w * h * 4;
    g->num_planes = 1;
    g->planes[0].width = w;
    g->planes[0].height = h;
    g->planes[0].color_format = NvColorFormat_A8B8G8R8;
    g->planes[0].layout = NvLayout_Pitch;
    g->planes[0].pitch = w * 4;
    g->planes[0].kind = NvKind_Pitch;
    g->planes[0].size = w * h * 4;
}

static void Queue(s32 binder_id, Handle vsync) {
    Binder b;
    binderCreate(&b, binder_id);
    CHECK(binderInitSession(&b, &g_relay) == 0, "binderInitSession (AdjustRefcount weak, strong)");
    Event release;
    CHECK(binderGetNativeHandle(&b, 0x0F, &release) == 0 && release.revent, "GetNativeHandle(0x0F): buffer-release event");
    BqBufferOutput out;
    memset(&out, 0, sizeof out);
    s32 v = 0;
    NvMultiFence fence;
    s32 slot = -1;
    CHECK(bqDequeueBuffer(&b, true, 0, 0, PIXEL_FORMAT_RGBA_8888, 0, &slot, &fence) == BINDER_ERR(NoInit), "DEQUEUE before CONNECT: NO_INIT");
    CHECK(bqConnect(&b, NATIVE_WINDOW_API_CPU, false, &out) == 0 && out.width == 1920 && out.height == 1080, "CONNECT (CPU)");
    CHECK(bqConnect(&b, NATIVE_WINDOW_API_CPU, false, &out) == BINDER_ERR(BadValue), "second CONNECT: BAD_VALUE");
    CHECK(bqQuery(&b, NATIVE_WINDOW_WIDTH, &v) == 0 && v == 1920 && bqQuery(&b, NATIVE_WINDOW_HEIGHT, &v) == 0 && v == 1080, "QUERY width/height");

    // two 64x16 pitch-linear RGBA buffers in guest memory, as nvmap objects
    const u32 W = 64, H = 16;
    const u64 mem[2] = {nx_buffer() + 0x80000, nx_buffer() + 0x82000};
    NvGraphicBuffer gb[2];
    for (int i = 0; i < 2; ++i) {
        const u32 id = nx_nv_buffer(0x1000, mem[i]);
        CHECK(id != 0, "nvmap buffer %d", i);
        FillBuffer(&gb[i], id, W, H);
        BqGraphicBuffer bg = {W, H, W, i ? 0 : PIXEL_FORMAT_RGBA_8888, gb[i].usage, &gb[i].header}; // (the second as libnx sends it for a window used before)
        CHECK(bqSetPreallocatedBuffer(&b, i, &bg) == 0, "SET_PREALLOCATED_BUFFER %d", i);
    }
    CHECK(bqDequeueBuffer(&b, true, W, H, PIXEL_FORMAT_RGBA_8888, gb[0].usage, &slot, &fence) == 0 && slot == 0, "DEQUEUE: slot 0");
    CHECK(bqRequestBuffer(&b, slot, NULL) == 0, "REQUEST_BUFFER");
    u8 px[16];
    for (int i = 0; i < 16; ++i) px[i] = (u8)(0xA0 + i);
    nx_write(mem[0], px, sizeof px);
    BqBufferInput qin;
    memset(&qin, 0, sizeof qin);
    qin.swapInterval = 1;
    qin.crop.right = W;
    qin.crop.bottom = H;
    CHECK(bqQueueBuffer(&b, 0, &qin, &out) == 0 && out.numPendingBuffers == 1, "QUEUE slot 0: one pending");
    CHECK(bqQueueBuffer(&b, 0, &qin, &out) == BINDER_ERR(BadValue), "QUEUE of a slot not dequeued: BAD_VALUE");
    CHECK(bqDequeueBuffer(&b, true, W, H, PIXEL_FORMAT_RGBA_8888, gb[0].usage, &slot, &fence) == 0 && slot == 1, "DEQUEUE: slot 1");
    px[0] = 0x55;
    nx_write(mem[1], px, sizeof px);
    CHECK(bqQueueBuffer(&b, 1, &qin, &out) == 0 && out.numPendingBuffers == 2, "QUEUE slot 1: two pending");
    CHECK(bqDequeueBuffer(&b, true, W, H, PIXEL_FORMAT_RGBA_8888, gb[0].usage, &slot, &fence) == BINDER_ERR(WouldBlock), "asynchronous DEQUEUE with none free: WOULD_BLOCK");
    CHECK(bqDequeueBuffer(&b, false, W, H, PIXEL_FORMAT_RGBA_8888, gb[0].usage, &slot, &fence) == BINDER_ERR(WouldBlock), "synchronous DEQUEUE too");
    CHECK(!nx_event_signaled(release.revent), "with none free the event is reset (libnx waits for it and does not reset it itself)");
    CHECK(bqQuery(&b, 9, &v) == 0 && v == 1 && bqQuery(&b, 3, &v) == 0 && v == 0, "QUERY: two pictures wait");

    const u64 f0 = nx_frame_count();
    nx_event_clear(release.revent);
    nx_event_clear(vsync);
    nx_advance_ms(17);
    u64 layer = 0;
    u32 fw = 0, fh = 0, layout = 0, pitch = 0;
    u8 first[16];
    CHECK(nx_frame_count() == f0 + 1 && nx_frame(f0, &layer, &fw, &fh, &layout, &pitch, first, 16) && fw == W && fh == H && layout == 1 &&
          pitch == W * 4 && first[0] == 0xA0 && first[15] == 0xAF, "refresh shows slot 0 with its pixels");
    CHECK(!nx_event_signaled(release.revent) && nx_event_signaled(vsync), "first refresh: nothing released yet, vsync signaled");
    nx_advance_ms(17);
    CHECK(nx_frame_count() == f0 + 2 && nx_frame(f0 + 1, &layer, &fw, &fh, &layout, &pitch, first, 16) && first[0] == 0x55, "next refresh shows slot 1");
    CHECK(nx_frame_format(f0 + 1) == PIXEL_FORMAT_RGBA_8888, "with the format of its memory, not the missing one beside it (%u)", nx_frame_format(f0 + 1));
    CHECK(nx_event_signaled(release.revent), "showing slot 1 released slot 0 (event signaled)");
    CHECK(bqDequeueBuffer(&b, true, W, H, PIXEL_FORMAT_RGBA_8888, gb[0].usage, &slot, &fence) == 0 && slot == 0 && fence.num_fences == 0, "DEQUEUE after release: slot 0");
    CHECK(bqCancelBuffer(&b, slot, &fence) == 0, "CANCEL_BUFFER");
    { // what FINAL FANTASY RESONANCE asks after its first picture
        Parcel in, answer;
        parcelCreate(&in);
        parcelCreate(&answer);
        parcelWriteInterfaceToken(&in, "android.gui.IGraphicBufferProducer");
        parcelWriteInt32(&in, 8);
        CHECK(parcelTransact(&b, 17, &in, &answer) == 0 && parcelReadInt32(&answer) == 0 && parcelReadInt32(&answer) == 0, "GET_BUFFER_HISTORY: none");
    }
    nx_advance_ms(17);
    CHECK(nx_frame_count() == f0 + 2, "no new frame without a queued buffer");
    // a swap interval of 2: each picture stays for two refreshes (a game with 30 pictures a second)
#define TURN(n, what) do { \
        CHECK(bqDequeueBuffer(&b, true, W, H, PIXEL_FORMAT_RGBA_8888, gb[0].usage, &slot, &fence) == 0 && slot == (n), "DEQUEUE: slot %d " what, (n)); \
        CHECK(bqQueueBuffer(&b, slot, &qin, &out) == 0, "QUEUE " what); } while (0)
    qin.swapInterval = 2;
    TURN(0, "with interval 2");
    nx_advance_ms(17);
    CHECK(nx_frame_count() == f0 + 3, "shown at once");
    TURN(1, "with interval 2");
    nx_advance_ms(17);
    CHECK(nx_frame_count() == f0 + 3, "one refresh later: still the same picture");
    CHECK(bqDequeueBuffer(&b, true, W, H, PIXEL_FORMAT_RGBA_8888, gb[0].usage, &slot, &fence) == BINDER_ERR(WouldBlock), "whose buffer is not free");
    nx_advance_ms(17);
    CHECK(nx_frame_count() == f0 + 4, "two refreshes later: the next one");
    nx_advance_ms(34);
    if (nx_gpu_thread()) { // a picture that comes after its refresh does not wait for the next one
        nx_advance_ms(3);
        TURN(0, "late");
        nx_advance_ms(2);
        CHECK(nx_frame_count() == f0 + 5, "a late picture is shown as soon as it is there");
        TURN(1, "after a late one");
        nx_advance_ms(2);
        CHECK(nx_frame_count() == f0 + 5, "and stays for its time");
        nx_advance_ms(34);
        CHECK(nx_frame_count() == f0 + 6, "then the next one");
        nx_advance_ms(34);
    }
    const u64 f2 = nx_frame_count();
    // pictures that need not be shown: a newer one takes the place of the one that waits
    qin.swapInterval = 0;
    qin.unk = 1;
    TURN(0, "asynchronous");
    BqGraphicBuffer third = {W, H, W, PIXEL_FORMAT_RGBA_8888, gb[0].usage, &gb[0].header};
    CHECK(bqSetPreallocatedBuffer(&b, 2, &third) == 0, "a third buffer");
    CHECK(bqDequeueBuffer(&b, true, W, H, PIXEL_FORMAT_RGBA_8888, gb[0].usage, &slot, &fence) == 0 && slot == 2, "DEQUEUE: slot 2");
    CHECK(bqQueueBuffer(&b, slot, &qin, &out) == 0 && out.numPendingBuffers == 1, "slot 0 left the queue");
    CHECK(bqDequeueBuffer(&b, true, W, H, PIXEL_FORMAT_RGBA_8888, gb[0].usage, &slot, &fence) == 0 && slot == 0, "and is free");
    CHECK(bqDetachBuffer(&b, slot) == 0 && bqDetachBuffer(&b, slot) == BINDER_ERR(BadValue), "DETACH_BUFFER, once");
    nx_advance_ms(17);
    CHECK(nx_frame_count() == f2 + 1, "one new picture");
    qin.swapInterval = 1;
    qin.unk = 0;
    CHECK(bqDisconnect(&b, NATIVE_WINDOW_API_CPU) == 0, "DISCONNECT");
    CHECK(bqDisconnect(&b, NATIVE_WINDOW_API_CPU) == BINDER_ERR(BadValue), "DISCONNECT twice: BAD_VALUE");

    // a queued buffer whose GPU fence nothing will reach: reported at the refresh, not shown
    CHECK(bqConnect(&b, NATIVE_WINDOW_API_CPU, false, &out) == 0, "CONNECT again");
    CHECK(bqDequeueBuffer(&b, true, W, H, PIXEL_FORMAT_RGBA_8888, gb[0].usage, &slot, &fence) == BINDER_ERR(WouldBlock), "the buffers went with DISCONNECT");
    for (int round = 0; round < 2; ++round) { // the window is made anew; then once more while its picture is shown
        for (int i = 0; i < 2; ++i) {
            BqGraphicBuffer bg = {W, H, W, PIXEL_FORMAT_RGBA_8888, gb[i].usage, &gb[i].header};
            CHECK(bqSetPreallocatedBuffer(&b, i, &bg) == 0, "SET_PREALLOCATED_BUFFER %d again", i);
        }
        const u64 before = nx_frame_count();
        TURN(0, "of the new window");
        nx_advance_ms(17);
        CHECK(nx_frame_count() == before + 1, "shown");
    }
    CHECK(bqDequeueBuffer(&b, true, W, H, PIXEL_FORMAT_RGBA_8888, gb[0].usage, &slot, &fence) == 0, "DEQUEUE");
    qin.fence.num_fences = 1;
    qin.fence.fences[0].id = 150;
    qin.fence.fences[0].value = 1000;
    CHECK(bqQueueBuffer(&b, slot, &qin, &out) == 0, "QUEUE with a fence");
    const u64 f1 = nx_frame_count();
    nx_advance_ms(17);
    CHECK(nx_frame_count() == f1 && bqQuery(&b, NATIVE_WINDOW_WIDTH, &v) == NV_GAP, "unreached fence: not shown, reported as a gap");
}
#endif

static s32 Layers(u64 display) {
    const u64 layer = AmLayer();
    const s32 binder = OpenLayer(display, layer);
    CHECK(binder > 0, "binder id from the native window");
#ifdef NX_GNU_C
    // stray layer (CreateStrayLayer / DestroyStrayLayer), then the managed layer's queue
    const struct { u32 flags, pad; u64 display; } in = {0, 0, display};
    struct { u64 layer, size; } out = {0, 0};
    CHECK(serviceDispatchInOut(&g_ads, 2030, in, out, .buffer_attrs = { SfBufferAttr_Out | SfBufferAttr_HipcMapAlias },
                               .buffers = { { GPTR(Window()), 0x100 } }) == 0 && out.layer && out.layer != layer && out.size, "CreateStrayLayer");
    CHECK(serviceDispatchIn(&g_ads, 2031, out.layer) == 0, "DestroyStrayLayer");
    const struct { u64 mode, layer; } sm = {2, layer};
    CHECK(serviceDispatchIn(&g_ads, 2101, sm) == 0, "SetLayerScalingMode");
#endif
    return binder;
}

int nx_vi_tests(void) {
    Sessions();
    u64 display = 0;
    Handle vsync = 0;
    Display(&display, &vsync);
    const s32 binder = Layers(display);
#ifdef NX_GNU_C
    Queue(binder, vsync);
#else
    (void)binder;
    printf("vi: buffer-queue checks need libnx's buffer_producer.c, which only GCC compiles; skipped in this build\n");
#endif
    printf("vi: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
