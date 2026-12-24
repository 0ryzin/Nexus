// SPDX-License-Identifier: GPL-3.0-or-later
// A very small game, as guest code: it opens the display, the GPU driver and the controllers through
// NEXUS's services with libnx's own client code (tests/third_party/libnx: its IPC headers, parcel.c and
// binder.c, unmodified), then draws one picture per display refresh with the CPU. The picture's colour
// shows what it sees: blue, green while A is held, violet while the right stick is pushed, red while the screen is touched, white while the
// controller is gone; a black square follows the left stick. It plays a tone of 1 kHz through the audio renderer
// with libnx's own driver, louder while A is held. A also vibrates the controller. Y asks for a name
// with the console's keyboard (yellow after "Zo\u00EB", grey after it was closed), L shows an error message. Minus starts it over
// (ExecuteProgram) with a word for itself: it is then orange. Plus ends it.
// tests/test_engine_game.cpp runs it through the NEXUS application's interface.
#include <string.h>

#include "switch/audio/driver.h"
#include "switch/display/binder.h"
#include "switch/display/buffer_producer.h"
#include "switch/display/parcel.h"
#include "switch/display/types.h"
#include "switch/nvidia/graphic_buffer.h"
#include "switch/nvidia/ioctl.h"
#include "switch/services/hid.h"
#include "switch/sf/service.h"
#include "switch/sf/tipc.h"

// guest/svc.S (only what is used here; nx.h has its own names for libnx's types)
Result svcConnectToNamedPort(Handle* out, const char* name);
Result svcOutputDebugString(const char* s, u64 n);
Result svcGetInfo(u64* out, u32 type, Handle h, u64 sub);
Result svcMapSharedMemory(Handle h, uintptr_t addr, uintptr_t size, u32 perm);
Result svcCreateTransferMemory(Handle* out, uintptr_t addr, uintptr_t size, u32 perm);
Result svcWaitSynchronization(s32* index, const Handle* handles, s32 count, s64 timeout);
Result svcResetSignal(Handle h);
Result svcSetHeapSize(u64* out, u64 size);
void* armGetTls(void) { void* p; __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(p)); return p; }

// what crt0.S and the compiler need
void* memset(void* d, int c, size_t n) { u8* p = d; while (n--) *p++ = (u8)c; return d; }
void* memmove(void* d, const void* s, size_t n) { u8* a = d; const u8* b = s; if (a < b) while (n--) *a++ = *b++; else while (n--) a[n] = b[n]; return d; }
void* memcpy(void* d, const void* s, size_t n) { u8* a = d; const u8* b = s; while (n--) *a++ = *b++; return d; }
int memcmp(const void* a, const void* b, size_t n) { const u8 *x = a, *y = b; for (; n--; ++x, ++y) if (*x != *y) return *x - *y; return 0; }
char* strncpy(char* d, const char* s, size_t n) { size_t k = 0; for (; k < n && s[k]; ++k) d[k] = s[k]; for (; k < n; ++k) d[k] = 0; return d; }
size_t strlen(const char* s) { size_t n = 0; while (s[n]) ++n; return n; }
typedef struct { u64 offset, info; s64 addend; } Rela;
void nx_relocate(u64 base, const u64* dyn) { // the program's own relative relocations
    const Rela* r = 0;
    u64 size = 0;
    for (; dyn[0]; dyn += 2) { if (dyn[0] == 7) r = (const Rela*)(base + dyn[1]); if (dyn[0] == 8) size = dyn[1]; }
    for (u64 i = 0; i < size / sizeof *r; ++i) *(u64*)(base + r[i].offset) = base + (u64)r[i].addend;
}

static void Say(const char* s) { svcOutputDebugString(s, strlen(s)); }
static void Need(Result r, const char* what) { // stops the program with the reason
    if (!r) return;
    char b[96] = "game_test: failed: ";
    size_t n = strlen(b);
    memcpy(b + n, what, strlen(what) + 1);
    n += strlen(what);
    b[n++] = ' ';
    for (int i = 28; i >= 0; i -= 4) b[n++] = "0123456789abcdef"[r >> i & 15];
    b[n++] = '\n';
    b[n] = 0;
    Say(b);
    __asm__ volatile("svc 0x7");
}
#define OBJ(s, cmd, out) serviceDispatch(s, cmd, .out_num_objects = 1, .out_objects = out)

static TipcService sm;
static void Get(const char* name, Service* out) {
    u64 n = 0;
    memcpy(&n, name, strlen(name));
    Handle h = 0;
    Need(tipcDispatchIn(&sm, 1, n, .out_handle_attrs = { SfOutHandleAttr_HipcMove }, .out_handles = &h), name);
    serviceCreate(out, h);
}

// ---- the GPU driver: only memory objects are needed ----
static Service nv;
static u32 Ioctl(u32 fd, u32 request, void* argp) {
    const size_t size = _NV_IOC_SIZE(request);
    const u32 dir = _NV_IOC_DIR(request);
    const struct { u32 fd, request; } in = { fd, request };
    u32 error = 0;
    Need(serviceDispatchInOut(&nv, 1, in, error,
        .buffer_attrs = { SfBufferAttr_HipcAutoSelect | SfBufferAttr_In, SfBufferAttr_HipcAutoSelect | SfBufferAttr_Out },
        .buffers = { { argp, dir & _NV_IOC_WRITE ? size : 0 }, { argp, dir & _NV_IOC_READ ? size : 0 } }), "ioctl");
    return error;
}
static u32 MemoryObject(u32 fd, void* at, u32 size) { // its global id
    struct { u32 size, handle; } create = { size, 0 };
    struct { u32 handle, heaps, flags, align; u8 kind, pad[7]; u64 addr; } alloc = { 0, 0, 1, 0x1000, 0, {0}, (u64)at };
    struct { u32 id, handle; } id = { 0, 0 };
    Need(Ioctl(fd, _NV_IOWR(0x01, 0x01, create), &create), "nvmap create");
    alloc.handle = id.handle = create.handle;
    Need(Ioctl(fd, _NV_IOWR(0x01, 0x04, alloc), &alloc), "nvmap alloc");
    Need(Ioctl(fd, _NV_IOWR(0x01, 0x0E, id), &id), "nvmap id");
    return id.id;
}

// ---- the display's buffer queue (Android's IGraphicBufferProducer; libnx's buffer_producer.c is for GCC only) ----
static Binder binder;
static void Token(Parcel* p) { parcelCreate(p); parcelWriteInterfaceToken(p, "android.gui.IGraphicBufferProducer"); }

enum { W = 320, H = 180, Buffers = 3 };
static u32 (*pixels[Buffers])[W];

static void Preallocate(s32 slot, u32 nvmap_id) {
    struct { u32 magic, width, height, stride, format, usage, pid, refs, fds, ints; NvGraphicBuffer g; } b;
    memset(&b, 0, sizeof b);
    NvGraphicBuffer g;
    memset(&g, 0, sizeof g);
    g.unk0 = -1;
    g.nvmap_id = nvmap_id;
    g.magic = 0xDAFFCAFF;
    g.pid = 42;
    g.usage = GRALLOC_USAGE_HW_COMPOSER | GRALLOC_USAGE_HW_RENDER | GRALLOC_USAGE_HW_TEXTURE;
    g.format = g.ext_format = PIXEL_FORMAT_RGBA_8888;
    g.stride = W;
    g.total_size = W * H * 4;
    g.num_planes = 1;
    g.planes[0].width = W;
    g.planes[0].height = H;
    g.planes[0].color_format = NvColorFormat_A8B8G8R8;
    g.planes[0].layout = NvLayout_Pitch;
    g.planes[0].pitch = W * 4;
    g.planes[0].kind = NvKind_Pitch;
    g.planes[0].size = W * H * 4;
    const u32 ints = (sizeof(NvGraphicBuffer) - sizeof(NativeHandle)) / 4;
    b.magic = 0x47424652; b.width = W; b.height = H; b.stride = W; b.format = PIXEL_FORMAT_RGBA_8888; b.usage = g.usage; b.pid = 42; b.ints = ints;
    memcpy(&b.g, &g.header + 1, ints * 4);
    Parcel in, out;
    Token(&in);
    parcelCreate(&out);
    parcelWriteInt32(&in, slot);
    parcelWriteInt32(&in, 1);
    parcelWriteFlattenedObject(&in, &b, 40 + ints * 4);
    Need(parcelTransact(&binder, 14, &in, &out), "SET_PREALLOCATED_BUFFER");
}
static s32 Dequeue(void) { // -1: none is free yet
    Parcel in, out;
    Token(&in);
    parcelCreate(&out);
    parcelWriteInt32(&in, 1); // do not wait
    parcelWriteUInt32(&in, W);
    parcelWriteUInt32(&in, H);
    parcelWriteInt32(&in, PIXEL_FORMAT_RGBA_8888);
    parcelWriteUInt32(&in, GRALLOC_USAGE_HW_COMPOSER | GRALLOC_USAGE_HW_RENDER | GRALLOC_USAGE_HW_TEXTURE);
    Need(parcelTransact(&binder, 3, &in, &out), "DEQUEUE_BUFFER");
    const s32 slot = parcelReadInt32(&out);
    if (parcelReadInt32(&out)) { size_t n = 0; parcelReadFlattenedObject(&out, &n); }
    return parcelReadInt32(&out) ? -1 : slot;
}
static void Request(s32 slot) {
    Parcel in, out;
    Token(&in);
    parcelCreate(&out);
    parcelWriteInt32(&in, slot);
    Need(parcelTransact(&binder, 1, &in, &out), "REQUEST_BUFFER");
}
static void Queue(s32 slot) {
    BqBufferInput q;
    memset(&q, 0, sizeof q);
    q.crop.right = W;
    q.crop.bottom = H;
    q.swapInterval = 1;
    Parcel in, out;
    Token(&in);
    parcelCreate(&out);
    parcelWriteInt32(&in, slot);
    parcelWriteFlattenedObject(&in, &q, sizeof q);
    Need(parcelTransact(&binder, 7, &in, &out), "QUEUE_BUFFER");
}

// ---- the console's own screens: the keyboard and the error message ----
static Service creator;
static u8 swkbd[0x4C8], error_message[0x1014], text[0x7D8];
static void PushStorage(Service* applet, const void* p, u64 n) {
    Service st, acc;
    const s64 size = (s64)n, off = 0;
    Need(serviceDispatchIn(&creator, 10, size, .out_num_objects = 1, .out_objects = &st), "CreateStorage");
    Need(OBJ(&st, 0, &acc), "storage Open");
    Need(serviceDispatchIn(&acc, 10, off, .buffer_attrs = { SfBufferAttr_HipcAutoSelect | SfBufferAttr_In }, .buffers = { { p, n } }), "storage Write");
    Need(serviceDispatch(applet, 100, .in_num_objects = 1, .in_objects = { &st }), "PushInData");
    serviceClose(&acc);
}
static void StartApplet(Service* applet, u32 id, const void* arg, u64 n) {
    static const u32 common[8] = { 1, 0x20, 1, 0, 0, 0, 0, 0 };
    const struct { u32 id, mode; } in = { id, 0 };
    Need(serviceDispatchIn(&creator, 0, in, .out_num_objects = 1, .out_objects = applet), "CreateLibraryApplet");
    PushStorage(applet, common, sizeof common);
    PushStorage(applet, arg, n);
    Need(serviceDispatch(applet, 10), "applet Start");
}
static int AppletDone(Service* applet) { u8 done = 0; Need(serviceDispatchOut(applet, 1, done), "applet IsCompleted"); return done; }
static u32 KeyboardColour(Service* applet) { // from its answer
    Service st, acc;
    const s64 off = 0;
    Need(OBJ(applet, 101, &st), "PopOutData");
    Need(OBJ(&st, 0, &acc), "storage Open");
    Need(serviceDispatchIn(&acc, 11, off, .buffer_attrs = { SfBufferAttr_HipcAutoSelect | SfBufferAttr_Out }, .buffers = { { text, sizeof text } }), "storage Read");
    serviceClose(&acc);
    if (text[0]) return 0xFF808080;
    static const u8 zoe[] = { 'Z', 0, 'o', 0, 0xEB, 0, 0, 0 };
    return memcmp(text + 4, zoe, sizeof zoe) ? 0xFF000080 : 0xFF20C0C0;
}
static Service functions;
static void OpenApplets(void) {
    Service oe, proxy;
    const u64 pid = 0;
    Get("appletOE", &oe);
    Need(serviceConvertToDomain(&oe), "appletOE domain");
    Need(serviceDispatchIn(&oe, 0, pid, .in_send_pid = true, .in_num_handles = 1, .in_handles = { 0xFFFF8001 }, .out_num_objects = 1, .out_objects = &proxy), "application proxy");
    // As games do with fsp-srv: a clone of a domain's session reaches the same domain, both ways.
    Service copy, self, common;
    u8 focus = 0;
    Need(serviceClone(&proxy, &copy), "clone of a domain session");
    Need(OBJ(&copy, 0, &self), "the clone knows the domain's object");
    copy = self;
    copy.session = proxy.session;
    const Handle cloned = self.session;
    Need(serviceDispatchOut(&copy, 9, focus), "the domain knows the clone's object");
    svcCloseHandle(cloned);
    Need(OBJ(&proxy, 0, &common), "the domain is there after the clone's end");
    Need(OBJ(&proxy, 11, &creator), "library applet creator");
    Need(OBJ(&proxy, 20, &functions), "application functions");
    Service acc; // a save for the user who plays, as games make one at their start
    const u64 none = 0;
    struct { u64 lo, hi; } user = { 0, 0 };
    u64 missing = 0;
    Get("acc:u0", &acc);
    Need(serviceDispatchInOut(&acc, 51, none, user), "TrySelectUserWithoutInteraction");
    Need(serviceDispatchInOut(&functions, 20, user, missing), "EnsureSaveData");
    static const char title[] = "Your name";
    for (u32 i = 0; i < sizeof title; ++i) swkbd[0x24 + 2 * i] = (u8)title[i];
    swkbd[0x3AC] = 8; // at most, at least
    swkbd[0x3B0] = 2;
    error_message[0] = 2;
    error_message[8] = 42;
    memcpy(error_message + 0x14, "The boat sank.", 15);
}

// ---- sound: libnx's audio driver on audren:u ----
u32 g_audrenRevision = AUDREN_REVISION_4;
static u8 audio_memory[0x20000] __attribute__((aligned(0x1000)));
static size_t audio_used;
void* __libnx_aligned_alloc(size_t alignment, size_t size) { // (never given back: the driver is made once)
    const size_t at = (audio_used + alignment - 1) / alignment * alignment;
    if (at + size > sizeof audio_memory) return 0;
    audio_used = at + size;
    return audio_memory + at;
}
void* __libnx_alloc(size_t size) { return __libnx_aligned_alloc(16, size); }
void __libnx_free(void* p) { (void)p; }
static Service audio;
Result audrenRequestUpdateAudioRenderer(const void* in, size_t in_size, void* out, size_t out_size, void* perf, size_t perf_size) {
    return serviceDispatch(&audio, 4, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out, SfBufferAttr_HipcMapAlias | SfBufferAttr_Out, SfBufferAttr_HipcMapAlias | SfBufferAttr_In },
                           .buffers = { { out, out_size }, { perf, perf_size }, { in, in_size } });
}
static AudioDriver driver;
static s16 tone[0x1000 / 2] __attribute__((aligned(0x1000)));
static AudioDriverWaveBuf wave;
static void OpenSound(u64 work_at) {
    static const AudioRendererConfig config = { .output_rate = AudioRendererOutputRate_48kHz, .num_voices = 4, .num_effects = 0, .num_sinks = 1, .num_mix_objs = 1, .num_mix_buffers = 2 };
    struct { s32 sample_rate, sample_count, mix_buffers, submixes, voices, sinks, effects, unk1; u8 unk2, pad[3]; s32 splitters, unk3, unk4; u32 revision; } param = {48000, 240, 2, 0, 4, 1, 0, 0, 0, {0}, 0, 0, 0, AUDREN_REVISION_4};
    const u64 aruid = 0x100;
    u64 size = 0;
    Service manager;
    Get("audren:u", &manager);
    Need(serviceDispatchInOut(&manager, 1, param, size), "GetWorkBufferSize");
    if (size > 0x80000) Need(1, "the audio renderer's work buffer");
    Handle work = 0;
    Need(svcCreateTransferMemory(&work, work_at, size, 0), "audio work memory");
    const struct { __typeof__(param) p; u32 pad; u64 size, aruid; } in = {param, 0, size, aruid};
    Need(serviceDispatchIn(&manager, 0, in, .in_send_pid = true, .in_num_handles = 2, .in_handles = { work, 0xFFFF8001 }, .out_num_objects = 1, .out_objects = &audio), "OpenAudioRenderer");
    Need(audrvCreate(&driver, &config, 2), "audrvCreate");
    static const u8 channels[] = {0, 1};
    audrvDeviceSinkAdd(&driver, AUDREN_DEFAULT_DEVICE_NAME, 2, channels);
    for (u32 i = 0; i < 960; ++i) tone[i] = i % 48 < 24 ? 8000 : -8000; // 20 ms of 1 kHz
    const int pool = audrvMemPoolAdd(&driver, tone, sizeof tone);
    audrvMemPoolAttach(&driver, pool);
    wave.data_raw = tone;
    wave.size = 960 * 2;
    wave.end_sample_offset = 960;
    wave.is_looping = true;
    if (!audrvVoiceInit(&driver, 0, 1, PcmFormat_Int16, 48000)) Need(2, "audrvVoiceInit");
    audrvVoiceSetDestinationMix(&driver, 0, AUDREN_FINAL_MIX_ID);
    audrvVoiceSetMixFactor(&driver, 0, 0.5f, 0, 0);
    audrvVoiceSetMixFactor(&driver, 0, 0.5f, 0, 1);
    audrvVoiceAddWaveBuf(&driver, 0, &wave);
    audrvVoiceStart(&driver, 0);
    Need(audrvUpdate(&driver), "audrvUpdate");
    Need(serviceDispatch(&audio, 5), "StartAudioRenderer");
}

static int WordFromBefore(void) { // what the program left for itself when it asked to be started over
    Service st, acc;
    const u32 channel = 1;
    const s64 off = 0;
    char word[8] = {0};
    if (serviceDispatchIn(&functions, 1, channel, .out_num_objects = 1, .out_objects = &st)) return 0;
    Need(OBJ(&st, 0, &acc), "storage Open");
    Need(serviceDispatchIn(&acc, 11, off, .buffer_attrs = { SfBufferAttr_HipcAutoSelect | SfBufferAttr_Out }, .buffers = { { word, sizeof word } }), "storage Read");
    s32 before = -5;
    Need(serviceDispatchOut(&functions, 123, before), "GetPreviousProgramIndex");
    return memcmp(word, "again!!", 8) == 0 && before == 0;
}
static void StartOver(void) {
    Service st, acc;
    const s64 size = 8, off = 0;
    Need(serviceDispatchIn(&creator, 10, size, .out_num_objects = 1, .out_objects = &st), "CreateStorage");
    Need(OBJ(&st, 0, &acc), "storage Open");
    Need(serviceDispatchIn(&acc, 10, off, .buffer_attrs = { SfBufferAttr_HipcAutoSelect | SfBufferAttr_In }, .buffers = { { "again!!", 8 } }), "storage Write");
    Need(serviceDispatch(&functions, 122, .in_num_objects = 1, .in_objects = { &st }), "UnpopToUserChannel");
    const struct { u32 kind, pad; u64 value; } self = { 2, 0, 0 };
    Need(serviceDispatchIn(&functions, 120, self), "ExecuteProgram");
    for (;;) svcWaitSynchronization(0, 0, 0, 1000000000);
}

int nx_main(Handle main_thread) {
    (void)main_thread;
    Handle port = 0;
    Need(svcConnectToNamedPort(&port, "sm:"), "sm:");
    tipcCreate(&sm, port);
    Need(tipcDispatch(&sm, 0, .in_send_pid = true), "sm: RegisterClient");
    u64 heap = 0;
    Need(svcSetHeapSize(&heap, 0x400000), "heap");

    Get("nvdrv", &nv);
    Handle work = 0;
    Need(svcCreateTransferMemory(&work, heap, 0x100000, 0), "transfer memory");
    const u32 work_size = 0x100000;
    u32 error = 0;
    Need(serviceDispatchInOut(&nv, 3, work_size, error, .in_num_handles = 2, .in_handles = { 0xFFFF8001, work }), "nvdrv Initialize");
    struct { u32 fd, error; } opened;
    static const char nvmap[] = "/dev/nvmap";
    Need(serviceDispatchOut(&nv, 0, opened, .buffer_attrs = { SfBufferAttr_In | SfBufferAttr_HipcMapAlias }, .buffers = { { nvmap, sizeof nvmap - 1 } }), "nvdrv Open");

    Service vi, display, relay;
    Get("vi:u", &vi);
    const u32 zero = 0;
    Need(serviceDispatchIn(&vi, 0, zero, .out_num_objects = 1, .out_objects = &display), "GetDisplayService");
    Need(OBJ(&display, 100, &relay), "GetRelayService");
    struct { char data[0x40]; } name = { "Default" };
    u64 display_id = 0;
    Need(serviceDispatchInOut(&display, 1010, name, display_id), "OpenDisplay");
    Handle vsync = 0;
    Need(serviceDispatchIn(&display, 5202, display_id, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &vsync), "vsync event");
    const struct { u32 flags, pad; u64 display; } stray = { 0, 0, display_id };
    struct { u64 layer, size; } layer;
    static u8 window[0x100];
    Need(serviceDispatchInOut(&display, 2030, stray, layer, .buffer_attrs = { SfBufferAttr_Out | SfBufferAttr_HipcMapAlias }, .buffers = { { window, sizeof window } }), "CreateStrayLayer");
    const ParcelHeader* h = (const ParcelHeader*)window;
    binderCreate(&binder, *(const s32*)&window[h->payload_off + 8]);
    Need(binderInitSession(&binder, &relay), "binder session");
    Parcel in, out;
    Token(&in);
    parcelCreate(&out);
    parcelWriteInt32(&in, 0);
    parcelWriteInt32(&in, NATIVE_WINDOW_API_CPU);
    parcelWriteInt32(&in, 0);
    Need(parcelTransact(&binder, 10, &in, &out), "CONNECT");
    for (s32 i = 0; i < Buffers; ++i) {
        pixels[i] = (void*)(heap + 0x100000 + 0x40000ull * (u32)i);
        Preallocate(i, MemoryObject(opened.fd, pixels[i], 0x40000));
    }

    Service hid, resource;
    Get("hid", &hid);
    const u64 aruid = 0x100;
    Need(serviceDispatchIn(&hid, 0, aruid, .in_send_pid = true, .out_num_objects = 1, .out_objects = &resource), "hid CreateAppletResource");
    Handle shared = 0;
    Need(serviceDispatch(&resource, 0, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &shared), "hid shared memory");
    u64 region = 0;
    svcGetInfo(&region, 14, 0xFFFF8001, 0);
    const HidSharedMemory* pad = (const HidSharedMemory*)(region + 0x800000);
    Need(svcMapSharedMemory(shared, (uintptr_t)pad, 0x40000, 1), "map hid");
    const struct { u32 v, pad; u64 aruid; } styles = { HidNpadStyleTag_NpadFullKey | HidNpadStyleTag_NpadHandheld, 0, aruid };
    Need(serviceDispatchIn(&hid, 100, styles, .in_send_pid = true), "SetSupportedNpadStyleSet");
    static const u32 ids[2] = { HidNpadIdType_No1, HidNpadIdType_Handheld };
    Need(serviceDispatchIn(&hid, 102, aruid, .buffer_attrs = { SfBufferAttr_HipcPointer | SfBufferAttr_In }, .buffers = { { ids, sizeof ids } }, .in_send_pid = true), "SetSupportedNpadIdType");
    Need(serviceDispatchIn(&hid, 103, aruid, .in_send_pid = true), "ActivateNpad");
    Need(serviceDispatchIn(&hid, 11, aruid, .in_send_pid = true), "ActivateTouchScreen");
    OpenApplets();
    OpenSound(heap + 0x200000);
    Say("game_test: running\n");

    int requested[Buffers] = {0}, was_a = 0, let_go = 0, open = 0; // open: the console's keyboard (1) or error message (2)
    u32 background = WordFromBefore() ? 0xFF0080FF : 0xFFC04020;
    Service applet;
    for (;;) {
        s32 which = 0;
        Need(svcWaitSynchronization(&which, &vsync, 1, 1000000000), "waiting for the display");
        svcResetSignal(vsync);
        Need(audrvUpdate(&driver), "audrvUpdate");
        const HidNpadInternalState* one = &pad->npad.entries[0].internal_state;
        const HidNpadInternalState* hand = &pad->npad.entries[8].internal_state;
        const HidNpadCommonLifo* l = hand->style_set ? &hand->handheld_lifo : &one->full_key_lifo;
        const int connected = hand->style_set || one->style_set;
        const HidNpadCommonState s = l->storage[l->header.tail].state;
        const s32 touches = pad->touchscreen.lifo.storage[pad->touchscreen.lifo.header.tail].state.count;
        if (s.buttons & HidNpadButton_Plus) break;
        if (!(s.buttons & HidNpadButton_Minus)) let_go = 1; // (the key may still be held from the run before)
        else if (let_go) StartOver();
        const int a = (s.buttons & HidNpadButton_A) != 0;
        if (a != was_a) {
            const struct { u32 handle; HidVibrationValue v; u32 pad; u64 aruid; } vib = { hand->style_set ? 4 | 0x20 << 8 : 3, { a ? 0.5f : 0, 160, a ? 0.5f : 0, 320 }, 0, aruid };
            Need(serviceDispatchIn(&hid, 201, vib, .in_send_pid = true), "SendVibrationValue");
            was_a = a;
            audrvVoiceSetMixFactor(&driver, 0, a ? 1.0f : 0.5f, 0, 0);
            audrvVoiceSetMixFactor(&driver, 0, a ? 1.0f : 0.5f, 0, 1);
        }
        if (!open && s.buttons & HidNpadButton_Y) { StartApplet(&applet, 0x11, swkbd, sizeof swkbd); open = 1; }
        else if (!open && s.buttons & HidNpadButton_L) { StartApplet(&applet, 0x0E, error_message, sizeof error_message); open = 2; }
        else if (!open && s.buttons & HidNpadButton_R) { // a command no service has: the engine stops here, or answers as the console does
            const Result r = serviceDispatch(&hid, 9999);
            background = r == MAKERESULT(10, 221) ? 0xFF20C0C0 : 0xFFFFFFFF;
        }
        else if (open && AppletDone(&applet)) {
            background = open == 1 ? KeyboardColour(&applet) : 0xFFC04020;
            serviceClose(&applet);
            open = 0;
        }
        const s32 slot = Dequeue();
        if (slot < 0 || slot >= Buffers) continue;
        if (!requested[slot]) { Request(slot); requested[slot] = 1; }
        const s32 lx = s.analog_stick_r.x, ly = s.analog_stick_r.y;
        const int looks = lx > 3000 || lx < -3000 || ly > 3000 || ly < -3000; // the camera stick: the mouse
        const u32 colour = !connected ? 0xFFFFFFFF : touches ? 0xFF2020C0 : a ? 0xFF40C020 : looks ? 0xFFC020C0 : background; // ABGR
        for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) pixels[slot][y][x] = colour;
        const int cx = W / 2 + s.analog_stick_l.x * (W / 2 - 20) / 32767, cy = H / 4 - s.analog_stick_l.y * (H / 4 - 20) / 32767;
        for (int y = cy - 10; y < cy + 10; ++y) for (int x = cx - 10; x < cx + 10; ++x) pixels[slot][y][x] = 0xFF000000;
        Queue(slot);
    }
    Say("game_test: ended by the player\n");
    return 0;
}
