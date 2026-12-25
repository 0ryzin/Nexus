// SPDX-License-Identifier: GPL-3.0-or-later
// nvdrv through libnx's client code: the session (Initialize with a transfer memory, SetAruid, the
// cloned session libnx routes some ioctls through) and the devices, with libnx's own ioctl argument
// layouts (tests/third_party/libnx/nvidia_ioctl/*.c, unmodified). This file supplies the nvIoctl
// family those files call, with the same commands and buffer attributes as libnx's nv.c; arguments
// travel through guest memory. Kernel side: tests/test_ipc_harness.cpp.
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "switch/nvidia/ioctl.h"
#include "switch/services/nv.h"
#include "switch/sf/service.h"
#include "switch/sf/tipc.h"

Handle nx_connect_sm(void);
u64 nx_buffer(void);
void nx_write(u64 addr, const void* src, size_t n);
void nx_read(u64 addr, void* dst, size_t n);
int nx_event_signaled(u32 handle);
void nx_advance_ms(u64 ms);
int nx_gpu_thread(void); // NEXUS_GPU_THREAD=1: the GPU has a thread of its own
Handle nx_transfer_memory(u64 size); // a transfer memory object of the test process (harness)

static int checks, failures;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; printf("FAIL " __VA_ARGS__); printf("\n"); } } while (0)

static Service g_nv, g_nv_clone;
#define NV_GAP 0xF601u // the harness's code for "NEXUS reported a gap"

// guest memory used for ioctl arguments (inside the harness's buffer)
static u64 ArgIn(void) { return nx_buffer() + 0x8000; }
static u64 ArgOut(void) { return nx_buffer() + 0xA000; }
static u64 ExtraBuf(void) { return nx_buffer() + 0xC000; }
#define GPTR(a) ((void*)(uintptr_t)(a))

Result nvConvertError(int rc) { return rc ? 0x80000000u | (u32)rc : 0; } // keeps the NvError visible to the checks

static Service* SessionFor(u32 request) { // libnx's _nvGetSessionForRequest
    const u32 t = request & 0xC000FFFF;
    if (t == 0xC0004402 || t == 0xC000471C || t == 0xC0004808 || t == 0xC0000024 || t == 0xC0000025 || t == 0xC0000026 ||
        request == 0xC018481B || request == 0xC004001C || request == 0xC010001E || request == 0xC4C80203 || request == 0x400C060E)
        return &g_nv_clone;
    return &g_nv;
}

static Result DoIoctl(u32 cmd, u32 fd, u32 request, void* argp, const void* extra_in, size_t extra_in_size, void* extra_out, size_t extra_out_size) {
    const size_t size = _NV_IOC_SIZE(request);
    const u32 dir = _NV_IOC_DIR(request);
    const size_t in_size = (dir & _NV_IOC_WRITE) ? size : 0, out_size = (dir & _NV_IOC_READ) ? size : 0;
    if (in_size) nx_write(ArgIn(), argp, in_size);
    if (extra_in_size) nx_write(ExtraBuf(), extra_in, extra_in_size);
    const struct { u32 fd, request; } in = {fd, request};
    u32 error = 0;
    Result rc;
    if (cmd == 1)
        rc = serviceDispatchInOut(SessionFor(request), 1, in, error,
            .buffer_attrs = { SfBufferAttr_HipcAutoSelect | SfBufferAttr_In, SfBufferAttr_HipcAutoSelect | SfBufferAttr_Out },
            .buffers = { { in_size ? GPTR(ArgIn()) : NULL, in_size }, { out_size ? GPTR(ArgOut()) : NULL, out_size } });
    else if (cmd == 11)
        rc = serviceDispatchInOut(SessionFor(request), 11, in, error,
            .buffer_attrs = { SfBufferAttr_HipcAutoSelect | SfBufferAttr_In, SfBufferAttr_HipcAutoSelect | SfBufferAttr_In,
                              SfBufferAttr_HipcAutoSelect | SfBufferAttr_Out },
            .buffers = { { in_size ? GPTR(ArgIn()) : NULL, in_size }, { GPTR(ExtraBuf()), extra_in_size }, { out_size ? GPTR(ArgOut()) : NULL, out_size } });
    else
        rc = serviceDispatchInOut(SessionFor(request), 12, in, error,
            .buffer_attrs = { SfBufferAttr_HipcAutoSelect | SfBufferAttr_In, SfBufferAttr_HipcAutoSelect | SfBufferAttr_Out,
                              SfBufferAttr_HipcAutoSelect | SfBufferAttr_Out },
            .buffers = { { in_size ? GPTR(ArgIn()) : NULL, in_size }, { out_size ? GPTR(ArgOut()) : NULL, out_size }, { GPTR(ExtraBuf()), extra_out_size } });
    if (rc) return rc;
    if (out_size) nx_read(ArgOut(), argp, out_size);
    if (extra_out_size) nx_read(ExtraBuf(), extra_out, extra_out_size);
    return nvConvertError((int)error);
}
Result nvIoctl(u32 fd, u32 request, void* argp) { return DoIoctl(1, fd, request, argp, NULL, 0, NULL, 0); }
Result nvIoctl2(u32 fd, u32 request, void* argp, const void* inbuf, size_t inbuf_size) { return DoIoctl(11, fd, request, argp, inbuf, inbuf_size, NULL, 0); }
Result nvIoctl3(u32 fd, u32 request, void* argp, void* outbuf, size_t outbuf_size) { return DoIoctl(12, fd, request, argp, NULL, 0, outbuf, outbuf_size); }

Result nvOpen(u32* fd, const char* path) {
    struct { u32 fd, error; } out;
    const size_t n = strlen(path);
    nx_write(ExtraBuf(), path, n);
    Result rc = serviceDispatchOut(&g_nv, 0, out, .buffer_attrs = { SfBufferAttr_In | SfBufferAttr_HipcMapAlias }, .buffers = { { GPTR(ExtraBuf()), n } });
    if (!rc) rc = nvConvertError((int)out.error);
    if (!rc && fd) *fd = out.fd;
    return rc;
}
Result nvClose(u32 fd) {
    u32 error = 0;
    Result rc = serviceDispatchInOut(&g_nv, 2, fd, error);
    return rc ? rc : nvConvertError((int)error);
}
static Result QueryEvent(u32 fd, u32 id, Handle* h) {
    const struct { u32 fd, id; } in = {fd, id};
    u32 error = 0;
    *h = 0;
    Result rc = serviceDispatchInOut(&g_nv, 4, in, error, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = h);
    return rc ? rc : nvConvertError((int)error);
}

#ifndef NX_GNU_C
// Clang builds: libnx's nvchannel.c declares variable-length arrays inside structures, which only
// GCC accepts, so these few channel calls follow the same layouts with fixed-size structures.
Result nvioctlChannel_SetNvmapFd(u32 fd, u32 nvmap_fd) { struct { u32 fd; } d = {nvmap_fd}; return nvIoctl(fd, _NV_IOW(0x48, 0x01, d), &d); }
Result nvioctlChannel_AllocGpfifoEx2(u32 fd, u32 n, u32 flags, u32 u0, u32 u1, u32 u2, u32 u3, nvioctl_fence* f) {
    struct { u32 n, flags, u0; nvioctl_fence fence; u32 u1, u2, u3; } d = {n, flags, u0, {0, 0}, u1, u2, u3};
    Result rc = nvIoctl(fd, _NV_IOWR(0x48, 0x1A, d), &d);
    if (!rc) *f = d.fence;
    return rc;
}
Result nvioctlChannel_AllocObjCtx(u32 fd, u32 cls, u32 flags, u64* id) {
    struct { u32 cls, flags; u64 id; } d = {cls, flags, 0xDEADBEEF};
    Result rc = nvIoctl(fd, _NV_IOWR(0x48, 0x09, d), &d);
    if (!rc && id) *id = d.id;
    return rc;
}
Result nvioctlChannel_SetErrorNotifier(u32 fd, u32 enable) { struct { u64 off, size; u32 enable, pad; } d = {0, 0, enable, 0}; return nvIoctl(fd, _NV_IOWR(0x48, 0x0C, d), &d); }
Result nvioctlChannel_SetPriority(u32 fd, u32 p) { struct { u32 p; } d = {p}; return nvIoctl(fd, _NV_IOW(0x48, 0x0D, d), &d); }
Result nvioctlChannel_SubmitGpfifo(u32 fd, nvioctl_gpfifo_entry* e, u32 n, u32 flags, nvioctl_fence* f) {
    struct { u64 gpfifo; u32 n, flags; nvioctl_fence fence; nvioctl_gpfifo_entry entries[4]; } d;
    if (n > 4) return 1;
    memset(&d, 0, sizeof d);
    d.n = n; d.flags = flags; d.fence = *f;
    memcpy(d.entries, e, n * sizeof *e);
    const u32 size = 0x18 + 8 * n;
    Result rc = nvIoctl(fd, (3u << 30) | (size << 16) | (0x48 << 8) | 0x08, &d);
    if (!rc) *f = d.fence;
    return rc;
}
#endif

static void Session(void) {
    TipcService sm;
    tipcCreate(&sm, nx_connect_sm());
    tipcDispatch(&sm, 0, .in_send_pid = true);
    u64 name = 0;
    memcpy(&name, "nvdrv", 5);
    Handle h = 0;
    CHECK(tipcDispatchIn(&sm, 1, name, .out_handle_attrs = { SfOutHandleAttr_HipcMove }, .out_handles = &h) == 0, "nvdrv from sm:");
    serviceCreate(&g_nv, h);
    u32 fd = 0;
    CHECK(nvOpen(&fd, "/dev/nvmap") == NV_GAP, "Open before Initialize is reported as a NEXUS gap");
    const Handle tmem = nx_transfer_memory(0x30000);
    const u32 tmem_size = 0x30000;
    const u64 aruid = 0x100;
    CHECK(serviceDispatchIn(&g_nv, 3, tmem_size, .in_num_handles = 2, .in_handles = { 0xFFFF8001, tmem }) == 0, "Initialize(transfer memory)");
    CHECK(serviceDispatchIn(&g_nv, 8, aruid, .in_send_pid = true) == 0, "SetAruid");
    CHECK(serviceCloneEx(&g_nv, 1, &g_nv_clone) == 0, "CloneCurrentObjectEx");
    CHECK(nvOpen(&fd, "/dev/nvhost-msenc") == NV_GAP, "a device NEXUS does not implement is a gap");
    CHECK(nvClose(77) == (0x80000000u | 11), "Close of an unknown fd: BadValue");
}

static void NvMap(u32* map_fd, u32* handle_out) {
    u32 fd = 0, h = 0, id = 0, v = 0;
    CHECK(nvOpen(&fd, "/dev/nvmap") == 0 && fd, "open /dev/nvmap");
    *map_fd = fd;
    CHECK(nvioctlNvmap_Create(fd, 0x20000, &h) == 0 && h, "nvmap CREATE");
    CHECK(nvioctlNvmap_Alloc(fd, h, 0, 1, 0x20000, 0, GPTR(nx_buffer() + 0x41001)) == (0x80000000u | 11), "nvmap ALLOC of memory that is not page aligned: BadValue");
    CHECK(nvioctlNvmap_Alloc(fd, h, 0, 1, 0x20000, 0, GPTR(nx_buffer() + 0x41000)) == 0, "nvmap ALLOC: a larger alignment is the device's, not the address's (libnx framebufferCreate)");
    CHECK(nvioctlNvmap_Free(fd, h) == 0 && nvioctlNvmap_Create(fd, 0x20000, &h) == 0 && h, "FREE, CREATE again");
    CHECK(nvioctlNvmap_Alloc(fd, h, 0, 1, 0x1000, 0, GPTR(nx_buffer() + 0x40000)) == 0, "nvmap ALLOC");
    CHECK(nvioctlNvmap_Alloc(fd, h, 0, 1, 0x1000, 0, GPTR(nx_buffer() + 0x40000)) == (0x80000000u | 13), "second ALLOC: AlreadyAllocated");
    CHECK(nvioctlNvmap_Param(fd, h, NvMapParam_Size, &v) == 0 && v == 0x20000, "PARAM size %x", v);
    CHECK(nvioctlNvmap_Param(fd, h, NvMapParam_Alignment, &v) == 0 && v == 0x1000, "PARAM alignment");
    CHECK(nvioctlNvmap_Param(fd, h, NvMapParam_Heap, &v) == 0 && v == 0x40000000, "PARAM heap: 0x40000000");
    CHECK(nvioctlNvmap_GetId(fd, h, &id) == 0 && id, "GET_ID");
    u32 h2 = 0;
    CHECK(nvioctlNvmap_FromId(fd, id, &h2) == 0 && h2, "FROM_ID");
    // the libnx wrapper does not return FREE's outputs: read the argument it sent back
    struct { u32 handle, pad; u64 address; u32 size, flags; } fr = {h2, 0, 0, 0, 0};
    CHECK(nvIoctl(fd, _NV_IOWR(0x01, 0x05, fr), &fr) == 0 && fr.address == 0 && fr.size == 0x20000, "FREE of one of two references: not freed yet");
    u32 tmp = 0;
    CHECK(nvioctlNvmap_Create(fd, 0x1000, &tmp) == 0, "CREATE another");
    struct { u32 handle, pad; u64 address; u32 size, flags; } fr2 = {tmp, 0, 0, 0, 0};
    CHECK(nvIoctl(fd, _NV_IOWR(0x01, 0x05, fr2), &fr2) == 0 && fr2.size == 0x1000, "FREE of the last reference");
    CHECK(nvioctlNvmap_Param(fd, tmp, NvMapParam_Size, &v) == (0x80000000u | 11), "PARAM on a freed handle: BadValue");
    *handle_out = h;
}

static void AddressSpace(u32 map_handle, u32* as_fd_out) {
    u32 fd = 0;
    CHECK(nvOpen(&fd, "/dev/nvhost-as-gpu") == 0, "open /dev/nvhost-as-gpu");
    *as_fd_out = fd;
    u64 off = 0;
    CHECK(nvioctlNvhostAsGpu_AllocSpace(fd, 4, 0x10000, 0, 0x10000, &off) == (0x80000000u | 3), "ALLOC_SPACE before INITIALIZE_EX: NotInitialized");
    CHECK(nvioctlNvhostAsGpu_InitializeEx(fd, 1, 0x10000) == 0, "INITIALIZE_EX (libnx: flags 1, big pages 64 KiB)");
    CHECK(nvioctlNvhostAsGpu_InitializeEx(fd, 1, 0x10000) == (0x80000000u | 13), "second INITIALIZE_EX: AlreadyAllocated");
    nvioctl_va_region r[2];
    memset(r, 0, sizeof r);
    CHECK(nvioctlNvhostAsGpu_GetVARegions(fd, r) == 0 && r[0].page_size == 0x1000 && r[1].page_size == 0x10000 &&
          r[0].offset + r[0].pages * 0x1000 <= r[1].offset && r[1].offset + r[1].pages * 0x10000 <= (1ull << 40) && r[0].offset != 0,
          "GET_VA_REGIONS: small then big pages inside 40 bits (%llx/%llx)", (unsigned long long)r[0].offset, (unsigned long long)r[1].offset);
    CHECK(nvioctlNvhostAsGpu_AllocSpace(fd, 4, 0x10000, 0, 0x10000, &off) == 0 && off >= r[1].offset && (off & 0xFFFF) == 0, "ALLOC_SPACE 4 big pages");
    u64 mapped = 0;
    CHECK(nvioctlNvhostAsGpu_MapBufferEx(fd, NvMapBufferFlags_FixedOffset, -1, map_handle, 0, 0, 0x20000, off + 0x10000, &mapped) == 0 &&
          mapped == off + 0x10000, "MAP_BUFFER_EX at a fixed offset inside the reservation");
    u64 other = 0;
    CHECK(nvioctlNvhostAsGpu_MapBufferEx(fd, NvMapBufferFlags_FixedOffset, -1, map_handle, 0, 0, 0x20000, off + 0x20000, &other) == (0x80000000u | 11),
          "overlapping fixed mapping: BadValue");
    CHECK(nvioctlNvhostAsGpu_MapBufferEx(fd, NvMapBufferFlags_FixedOffset, -1, map_handle, 0, 0, 0x20000, off, &other) == (0x80000000u | 11),
          "fixed mapping running into the next one: BadValue");
    CHECK(nvioctlNvhostAsGpu_MapBufferEx(fd, NvMapBufferFlags_FixedOffset, -1, map_handle, 0, 0, 0x10000, r[1].offset + r[1].pages * 0x10000 - 0x10000, &other) ==
          (0x80000000u | 11), "fixed mapping outside any reservation: BadValue");
    CHECK(nvioctlNvhostAsGpu_MapBufferEx(fd, 0, -1, map_handle, 0x1000, 0x1000, 0x3000, 0, &other) == 0 && other && other != mapped &&
          other >= r[0].offset && other < r[1].offset, "MAP_BUFFER_EX at a free address (small pages)");
    CHECK(nvioctlNvhostAsGpu_MapBufferEx(fd, 0, -1, map_handle, 0x1000, 0x1000, 0x1800, 0, &other) == NV_GAP, "unaligned mapping size is a gap (the console panics)");
    CHECK(nvioctlNvhostAsGpu_UnmapBuffer(fd, other) == 0, "UNMAP_BUFFER");
    { // 0x21000 bytes in pages of 64 KiB: the driver's object is the size rounded up to its alignment, and all of that can be mapped
        u32 mfd = 0, h = 0;
        CHECK(nvOpen(&mfd, "/dev/nvmap") == 0 && nvioctlNvmap_Create(mfd, 0x21000, &h) == 0 && nvioctlNvmap_Alloc(mfd, h, 0, 1, 0x10000, 0, GPTR(nx_buffer() + 0x40000)) == 0, "an object of 0x21000 bytes");
        CHECK(nvioctlNvhostAsGpu_MapBufferEx(fd, 0, -1, h, 0x10000, 0, 0x30000, 0, &other) == 0 && other >= r[1].offset, "MAP_BUFFER_EX: up to its alignment");
        CHECK(nvioctlNvhostAsGpu_UnmapBuffer(fd, other) == 0, "and unmapped");
        CHECK(nvioctlNvhostAsGpu_MapBufferEx(fd, 0, -1, h, 0x10000, 0, 0x40000, 0, &other) == (0x80000000u | 11), "MAP_BUFFER_EX: not further");
        nvClose(mfd);
    }
    CHECK(nvioctlNvhostAsGpu_UnmapBuffer(fd, other) == 0, "UNMAP_BUFFER twice: no error, as the driver");
    CHECK(nvioctlNvhostAsGpu_FreeSpace(fd, off, 4, 0x10000) == 0, "FREE_SPACE (with its mapping)");
    CHECK(nvioctlNvhostAsGpu_MapBufferEx(fd, NvMapBufferFlags_FixedOffset, -1, map_handle, 0, 0, 0x20000, off + 0x10000, &other) == (0x80000000u | 11), "the mapping went with its reservation");
    // a sparse reservation, filled piece by piece (REMAP), as virtual memory pools are
    struct { u16 flags, kind; u32 handle, from, to, pages; } e[2];
    CHECK(nvioctlNvhostAsGpu_AllocSpace(fd, 8, 0x10000, 3 - 1, 0x10000, &off) == 0, "ALLOC_SPACE, sparse");
    memset(e, 0, sizeof e);
    e[0].kind = 0xFE; e[0].handle = map_handle; e[0].from = 1; e[0].to = (u32)(off >> 16) + 2; e[0].pages = 1;
    e[1] = e[0]; e[1].from = 0; e[1].to += 3;
    CHECK(nvIoctl(fd, _NV_IOC(_NV_IOC_WRITE, 0x41, 0x14, sizeof e), e) == 0, "REMAP: two pieces");
    e[0].handle = 0;
    CHECK(nvIoctl(fd, _NV_IOC(_NV_IOC_WRITE, 0x41, 0x14, sizeof e[0]), e) == 0, "REMAP: nothing in the place of the first");
    e[1].from = 0x7000;
    CHECK(nvIoctl(fd, _NV_IOC(_NV_IOC_WRITE, 0x41, 0x14, sizeof e[1]), &e[1]) == (0x80000000u | 11), "REMAP past the end of the object: BadValue");
    e[1].from = 0; e[1].to += 8;
    CHECK(nvIoctl(fd, _NV_IOC(_NV_IOC_WRITE, 0x41, 0x14, sizeof e[1]), &e[1]) == (0x80000000u | 11), "REMAP outside a sparse reservation: BadValue");
    CHECK(nvioctlNvhostAsGpu_FreeSpace(fd, off, 8, 0x10000) == 0, "FREE_SPACE");
}

static void Ctrl(void) {
    u32 fd = 0, v = 0;
    CHECK(nvOpen(&fd, "/dev/nvhost-ctrl") == 0, "open /dev/nvhost-ctrl");
    CHECK(nvioctlNvhostCtrl_SyncptRead(fd, 0, &v) == (0x80000000u | 11), "SYNCPT_READ of syncpoint 0: BadValue");
    CHECK(nvioctlNvhostCtrl_SyncptRead(fd, 192, &v) == (0x80000000u | 11), "SYNCPT_READ past the 192 syncpoints: BadValue");
    const u32 sp = 100;
    u32 before = 0, after = 0;
    { // a second open file has slots of its own (Final Fantasy Resonance: the film player and the graphics library)
        u32 second = 0;
        Handle a = 0, b = 0;
        CHECK(nvOpen(&second, "/dev/nvhost-ctrl") == 0 && nvioctlNvhostCtrl_SyncptRead(fd, sp, &before) == 0, "open it again");
        CHECK(nvioctlNvhostCtrl_EventRegister(fd, 0) == 0 && QueryEvent(fd, NV_EVENT_ID_CTRL__SYNCPT(0, sp), &a) == 0 && nvioctlNvhostCtrl_EventWaitAsync(fd, sp, before + 1, -1, 0) == (0x80000000u | 5), "the first waits in slot 0");
        CHECK(nvioctlNvhostCtrl_EventRegister(second, 0) == 0 && QueryEvent(second, NV_EVENT_ID_CTRL__SYNCPT(0, sp), &b) == 0 && nvioctlNvhostCtrl_EventWaitAsync(second, sp, before + 2, -1, 0) == (0x80000000u | 5), "the second in its own slot 0");
        CHECK(nvioctlNvhostCtrl_SyncptIncr(fd, sp) == 0 && nx_event_signaled(a) && !nx_event_signaled(b), "the first is told");
        CHECK(nvioctlNvhostCtrl_SyncptIncr(fd, sp) == 0 && nx_event_signaled(b), "then the second");
        CHECK(nvioctlNvhostCtrl_EventUnregister(fd, 0) == 0 && nvClose(second) == 0, "and closed");
    }
    CHECK(nvioctlNvhostCtrl_SyncptRead(fd, sp, &before) == 0, "SYNCPT_READ");
    CHECK(nvioctlNvhostCtrl_EventRegister(fd, 5) == 0, "EVENT_REGISTER slot 5");
    CHECK(nvioctlNvhostCtrl_EventRegister(fd, 5) == 0, "EVENT_REGISTER again: a new event");
    Handle ev = 0;
    CHECK(QueryEvent(fd, NV_EVENT_ID_CTRL__SYNCPT(5, sp), &ev) == 0 && ev, "QueryEvent for the slot");
    CHECK(QueryEvent(fd, NV_EVENT_ID_CTRL__SYNCPT(6, sp), &ev) == (0x80000000u | 11) || ev, "QueryEvent for an unregistered slot: BadValue");
    QueryEvent(fd, NV_EVENT_ID_CTRL__SYNCPT(5, sp), &ev);
    CHECK(nvioctlNvhostCtrl_EventWaitAsync(fd, sp, before + 2, -1, 5) == (0x80000000u | 5), "EVENT_WAIT_ASYNC not reached yet: Timeout");
    CHECK(nvioctlNvhostCtrl_EventUnregister(fd, 5) == (0x80000000u | 14), "EVENT_UNREGISTER of an armed slot: Busy");
    CHECK(nvioctlNvhostCtrl_SyncptIncr(fd, sp) == 0 && !nx_event_signaled(ev), "one increment: event still clear");
    CHECK(nvioctlNvhostCtrl_SyncptIncr(fd, sp) == 0 && nx_event_signaled(ev), "second increment reaches the threshold: event signaled");
    CHECK(nvioctlNvhostCtrl_SyncptRead(fd, sp, &after) == 0 && after == before + 2, "SYNCPT_READ after two increments");
    CHECK(nvioctlNvhostCtrl_SyncptWait(fd, sp, before + 1, 0) == 0, "SYNCPT_WAIT on a reached threshold");
    CHECK(nvioctlNvhostCtrl_SyncptWait(fd, sp, after + 1, 0) == (0x80000000u | 5), "SYNCPT_WAIT timeout 0 on a future value: Timeout");
    u32 out = 0;
    CHECK(nvioctlNvhostCtrl_EventWait(fd, sp, before + 1, -1, 5, &out) == 0 && out == after, "EVENT_WAIT reached: the syncpoint value");
    CHECK(nvioctlNvhostCtrl_EventWait(fd, sp, after + 5, 0, 5, &out) == (0x80000000u | 5) && out == 0, "EVENT_WAIT that only asks: Timeout");
    CHECK(nvioctlNvhostCtrl_EventWait(fd, sp, after + 1, 100, 5, &out) == (0x80000000u | 5) && (out & 0xFFFF0000u) == (sp << 16 | 1u << 28), "EVENT_WAIT arms a slot and gives its id (%x)", out);
    Handle found = 0;
    CHECK(QueryEvent(fd, out, &found) == 0 && found && !nx_event_signaled(found), "QueryEvent for that id");
    CHECK(nvioctlNvhostCtrl_SyncptIncr(fd, sp) == 0 && nx_event_signaled(found), "its event, once the syncpoint is there");
    CHECK(nvioctlNvhostCtrl_EventWait(fd, sp, after + 2, 100, 5, &out) == (0x80000000u | 5) && nvioctlNvhostCtrl_EventSignal(fd, out) == 0 && nvioctlNvhostCtrl_EventUnregister(fd, out & 0xFF) == 0, "EVENT_SIGNAL gives up a wait");
    struct { char domain[0x41], name[0x41], value[0x101]; } config = {"nv", "NV_MEMORY_PROFILER", ""};
    CHECK(nvIoctl(fd, _NV_IOWR(0x00, 0x1B, config), &config) == (0x80000000u | 0x30006), "GET_CONFIG: no such setting");
    struct { u64 mask; } batch = {1u << 7};
    CHECK(nvioctlNvhostCtrl_EventRegister(fd, 7) == 0 && nvIoctl(fd, _NV_IOWR(0x00, 0x21, batch), &batch) == 0 && nvioctlNvhostCtrl_EventWaitAsync(fd, sp, after + 9, -1, 7) == (0x80000000u | 4), "EVENT_UNREGISTER_BATCH");
    CHECK(nvioctlNvhostCtrl_EventUnregister(fd, 5) == 0, "EVENT_UNREGISTER");
}

static void CtrlGpu(void) {
    u32 fd = 0;
    CHECK(nvOpen(&fd, "/dev/nvhost-ctrl-gpu") == 0, "open /dev/nvhost-ctrl-gpu");
    nvioctl_gpu_characteristics g;
    memset(&g, 0, sizeof g);
    CHECK(nvioctlNvhostCtrlGpu_GetCharacteristics(fd, &g) == 0, "GET_CHARACTERISTICS");
    CHECK(g.arch == 0x120 && g.impl == 0xB && g.rev == 0xA1 && g.num_gpc == 1 && g.L2_cache_size == 0x40000 && g.num_tpc_per_gpc == 2 &&
          g.big_page_size == 0x20000 && g.available_big_page_sizes == 0x30000 && g.gpu_va_bit_count == 0x28 && g.flags == 0x55 &&
          g.twod_class == 0x902D && g.threed_class == 0xB197 && g.compute_class == 0xB1C0 && g.gpfifo_class == 0xB06F &&
          g.inline_to_memory_class == 0xA140 && g.dma_copy_class == 0xB0B5 && g.sm_arch_sm_version == 0x503 && g.rop_l2_en_mask_0 == 0x21D70 &&
          g.chipname == 0x6230326D67ull, "characteristics fields at libnx's offsets");
    nvioctl_zcull_info z;
    CHECK(nvioctlNvhostCtrlGpu_ZCullGetInfo(fd, &z) == 0 && z.width_align_pixels == 0x20 && z.aliquot_total == 0x800 && z.subregion_count == 0x10, "ZCULL_GET_INFO");
    u32 masks[2] = {0xFFFFFFFF, 0xFFFFFFFF};
    CHECK(nvioctlNvhostCtrlGpu_GetTpcMasks(fd, masks, sizeof masks) == 0 && masks[0] == 3 && masks[1] == 0, "GET_TPC_MASKS: two TPCs in GPC 0");
    nvioctl_gpu_time t0, t1;
    CHECK(nvioctlNvhostCtrlGpu_GetGpuTime(fd, &t0) == 0, "GET_GPU_TIME");
    nx_advance_ms(13);
    CHECK(nvioctlNvhostCtrlGpu_GetGpuTime(fd, &t1) == 0 && t1.timestamp - t0.timestamp >= 7999000 && t1.timestamp - t0.timestamp <= 8001000,
          "GET_GPU_TIME advances 8,000,000 PTIMER ticks (1.625 ns) in 13 ms (%llu)", (unsigned long long)(t1.timestamp - t0.timestamp));
}

u32 nx_nv_buffer(u32 size, u64 addr);

static void Channel(u32 map_fd, u32 as_fd) {
    u32 fd = 0;
    CHECK(nvOpen(&fd, "/dev/nvhost-gpu") == 0, "open /dev/nvhost-gpu");
    CHECK(nvioctlChannel_SetNvmapFd(fd, as_fd) == (0x80000000u | 11), "SET_NVMAP_FD with a non-nvmap fd: BadValue");
    CHECK(nvioctlChannel_SetNvmapFd(fd, map_fd) == 0, "SET_NVMAP_FD");
    u64 obj = 0;
    CHECK(nvioctlChannel_AllocObjCtx(fd, NvClassNumber_3D, 0, &obj) == NV_GAP, "ALLOC_OBJ_CTX before binding an address space is a gap");
    CHECK(nvioctlNvhostAsGpu_BindChannel(as_fd, fd) == 0, "BIND_CHANNEL");
    nvioctl_fence f = {0, 0};
    { // the first development kits' form of the same call, and the wait base that no channel has
        u32 old = 0;
        struct { u32 n, jobs, flags, id, value, r[3]; } first = {0x800, 0, 0, 0, 0, {0}};
        struct { u32 module, value; } base = {1, 9};
        CHECK(nvOpen(&old, "/dev/nvhost-gpu") == 0 && nvIoctl(old, _NV_IOWR(0x48, 0x18, first), &first) == 0 && first.id > 0 && first.id < 192, "ALLOC_GPFIFO_EX");
        CHECK(nvIoctl(old, _NV_IOWR(0x00, 0x03, base), &base) == 0 && base.value == 0, "GET_WAITBASE");
        nvClose(old);
    }
    CHECK(nvioctlChannel_AllocGpfifoEx2(fd, 0x800, 1, 0, 0, 0, 0, &f) == 0 && f.id > 0 && f.id < 192, "ALLOC_GPFIFO_EX2 returns the channel's syncpoint");
    CHECK(nvioctlChannel_AllocObjCtx(fd, NvClassNumber_3D, 0, &obj) == 0, "ALLOC_OBJ_CTX 3D");
    CHECK(nvioctlChannel_AllocObjCtx(fd, NvClassNumber_3D, 0, &obj) == (0x80000000u | 13), "ALLOC_OBJ_CTX 3D twice: AlreadyAllocated");
    CHECK(nvioctlChannel_AllocObjCtx(fd, 0x1234, 0, &obj) == (0x80000000u | 11), "ALLOC_OBJ_CTX of an unknown class: BadValue");
    CHECK(nvioctlChannel_SetErrorNotifier(fd, 1) == 0 && nvioctlChannel_SetPriority(fd, NvChannelPriority_Medium) == 0, "SET_ERROR_NOTIFIER, SET_PRIORITY");
    Handle ev = 0;
    CHECK(QueryEvent(fd, NvEventId_Gpu_ErrorNotifier, &ev) == 0 && ev && !nx_event_signaled(ev), "QueryEvent ErrorNotifier: clear");
    nvioctl_fence g = {0, 0};
    nvioctl_gpfifo_entry none[1] = {{0}};
    CHECK(nvioctlChannel_SubmitGpfifo(fd, none, 0, 2 /* fence_get */, &g) == 0 && g.id == f.id && g.value == f.value + 1,
          "SUBMIT_GPFIFO with no entries and fence_get: the syncpoint's next value (%u -> %u)", f.value, g.value);
    u32 ctrl = 0, v = 0;
    nvOpen(&ctrl, "/dev/nvhost-ctrl");
    CHECK(nvioctlNvhostCtrl_SyncptRead(ctrl, g.id, &v) == 0 && v == g.value, "the fence is reached once the work is done");
    // A real submission: a pushbuffer in guest memory, mapped into the channel's address space,
    // run by the command processor. It binds the 3D class, releases a host semaphore and writes eight
    // bytes with inline-to-memory (pushbuffer format: clb06f.h NVB06F_DMA_*).
    const u64 pbm = nx_buffer() + 0x50000;
    const u32 id = nx_nv_buffer(0x2000, pbm);
    u64 gva = 0;
    CHECK(id && nvioctlNvhostAsGpu_MapBufferEx(as_fd, 0, -1, id, 0x1000, 0, 0x2000, 0, &gva) == 0 && gva, "map the pushbuffer into the GPU address space");
#define INC(sub, m, n) ((1u << 29) | ((u32)(n) << 16) | ((sub) << 13) | ((m) / 4))
#define NONINC(sub, m, n) ((3u << 29) | ((u32)(n) << 16) | ((sub) << 13) | ((m) / 4))
    const u32 hi = (u32)(gva >> 32), lo = (u32)gva;
    const u32 pbw[] = {INC(0, 0x000, 1), NvClassNumber_3D,
                       INC(0, 0x010, 3), hi, lo + 0x1000, 0xC0FFEE, INC(0, 0x01C, 1), 2u | (1u << 24),
                       INC(0, 0x180, 5), 8, 1, hi, lo + 0x1100, 0, INC(0, 0x1B0, 1), 1, NONINC(0, 0x1B4, 2), 0x11223344, 0x55667788};
    nx_write(pbm, pbw, sizeof pbw);
    nvioctl_gpfifo_entry pe;
    pe.desc = (gva & 0xFFFFFFFC) | (((gva >> 32) & 0xFF) << 32) | ((u64)(sizeof pbw / 4) << 42);
    nvioctl_fence pf = {0, 0};
    CHECK(nvioctlChannel_SubmitGpfifo(fd, &pe, 1, 2, &pf) == 0 && pf.id == f.id && pf.value == g.value + 1, "SUBMIT_GPFIFO of a real pushbuffer, fence_get");
    u32 sem = 0, i2m[2] = {0, 0};
    nx_read(pbm + 0x1000, &sem, 4);
    nx_read(pbm + 0x1100, i2m, 8);
    CHECK(sem == 0xC0FFEE && i2m[0] == 0x11223344 && i2m[1] == 0x55667788, "the GPU wrote guest memory (semaphore %x, inline data %x %x)", sem, i2m[0], i2m[1]);
    CHECK(nvioctlNvhostCtrl_SyncptRead(ctrl, pf.id, &v) == 0 && v == pf.value, "the submission's fence is reached");
    // as libnx's and the console's graphics libraries do it: the commands raise the syncpoint themselves, and say how often
    const u32 raise[] = {INC(0, 0x0B2, 0) & 0, INC(0, 0x074, 1), (pf.id << 8) | 1, INC(0, 0x074, 1), (pf.id << 8) | 1};
    nx_write(pbm + 0x300, raise + 1, sizeof raise - 4);
    pe.desc = ((gva + 0x300) & 0xFFFFFFFC) | ((((gva + 0x300) >> 32) & 0xFF) << 32) | ((u64)4 << 42);
    nvioctl_fence own = {0, 2};
    CHECK(nvioctlChannel_SubmitGpfifo(fd, &pe, 1, 0x104, &own) == 0 && own.id == pf.id && own.value == pf.value + 2, "SUBMIT_GPFIFO with increments of its own (%u, %u)", own.id, own.value);
    CHECK(nvioctlNvhostCtrl_SyncptRead(ctrl, own.id, &v) == 0 && v == own.value, "reached (%u)", v);
    own.value = 1;
    CHECK(nvioctlChannel_SubmitGpfifo(fd, &pe, 1, 0x101, &own) == (0x80000000u | 4), "not together with a fence to wait for");
    pf.value += 2;
    // a draw (BEGIN, DRAW_VERTEX_ARRAY, END) with no shader programs set up stops the channel with a gap
    const u32 draw[] = {INC(0, 0x1618, 1), 4, INC(0, 0xD78, 1), 3, INC(0, 0x1614, 1), 0};
    nx_write(pbm + 0x200, draw, sizeof draw);
    pe.desc = ((gva + 0x200) & 0xFFFFFFFC) | ((((gva + 0x200) >> 32) & 0xFF) << 32) | ((u64)6 << 42);
    CHECK((nvioctlChannel_SubmitGpfifo(fd, &pe, 1, 2, &pf) == NV_GAP) != nx_gpu_thread(), "a draw without shader programs is a NEXUS gap (with a GPU thread: of the next request)");
#undef INC
#undef NONINC
    nvioctl_gpfifo_entry e;
    e.desc = 0x1000 | ((u64)16 << 42);
    nvioctl_fence h = {0, 0};
    CHECK(nvioctlChannel_SubmitGpfifo(fd, &e, 1, 2, &h) == NV_GAP, "after a stop, further work on the channel is refused (reported, not silently queued)");
}

#ifdef NX_GNU_C
#include "video_picture.inc"
// The video engines through libnx's channel functions: buffers mapped for them, command lists with a fence.
static u32 g_list[256], g_words;
static void Put3(u32 a, u32 b, u32 c) { g_list[g_words++] = a; g_list[g_words++] = b; g_list[g_words++] = c; }
static void Method(u32 m, u32 v) { Put3(1u << 28 | 0x10u << 16 | 2, m >> 2, v); } // THI_METHOD0, METHOD1
static nvioctl_fence Kick(u32 fd, u32 ctrl, u32 handle, u64 mem, u32 offset, u32 cls, u32 syncpt) {
    u32 words[260];
    words[0] = cls << 6; // SETCL
    Method(0x300, 0x100);
    memcpy(words + 1, g_list, g_words * 4);
    words[g_words + 1] = 2u << 28 | 1; // THI_INCR_SYNCPT, when the work is done
    words[g_words + 2] = 1u << 8 | syncpt;
    nx_write(mem + offset, words, (g_words + 3) * 4);
    const nvioctl_cmdbuf cmd = {handle, offset, g_words + 3};
    const nvioctl_syncpt_incr incr = {syncpt, 1, 0xFFFFFFFF, 0, 0};
    nvioctl_fence f = {0, 0};
    CHECK(nvioctlChannel_Submit(fd, &cmd, 1, NULL, NULL, 0, &incr, 1, &f, 1) == 0 && f.id == syncpt, "SUBMIT to a video engine");
    CHECK(nvioctlNvhostCtrl_SyncptWait(ctrl, f.id, f.value, 1000000) == 0, "its fence is reached");
    g_words = 0;
    return f;
}
static void VideoEngines(u32 map_fd) {
    u32 vic = 0, dec = 0, ctrl = 0, sync_vic = 0, sync_dec = 0, h = 0, rate = 0;
    CHECK(nvOpen(&vic, "/dev/nvhost-vic") == 0 && nvOpen(&dec, "/dev/nvhost-nvdec") == 0 && nvOpen(&ctrl, "/dev/nvhost-ctrl") == 0, "open the video engines");
    u32 jpg = 0, sync_jpg = 0;
    CHECK(nvOpen(&jpg, "/dev/nvhost-nvjpg") == 0 && nvioctlChannel_SetNvmapFd(jpg, map_fd) == 0 && nvioctlChannel_GetSyncpt(jpg, 0, &sync_jpg) == 0 && sync_jpg && nvClose(jpg) == 0, "the JPEG unit can be opened");
    CHECK(nvioctlChannel_SetNvmapFd(vic, map_fd) == 0 && nvioctlChannel_SetNvmapFd(dec, map_fd) == 0, "SET_NVMAP_FD");
    CHECK(nvioctlChannel_GetSyncpt(vic, 0, &sync_vic) == 0 && nvioctlChannel_GetSyncpt(dec, 0, &sync_dec) == 0 && sync_vic && sync_dec && sync_vic != sync_dec, "each has a syncpoint of its own");
    CHECK(nvioctlChannel_SetModuleClockRate(dec, 0x75, 998400) == 0 && nvioctlChannel_GetModuleClockRate(dec, 0x75, &rate) == 0 && rate == 998400, "clock rate");
    CHECK(nvioctlChannel_SetSubmitTimeout(vic, 1000) == 0, "SET_SUBMIT_TIMEOUT");
    const u64 mem = nx_buffer() + 0x40000; // (the test's nvmap memory again)
    CHECK(nvioctlNvmap_Create(map_fd, 0x20000, &h) == 0 && nvioctlNvmap_Alloc(map_fd, h, 0, 0, 0x1000, 0, GPTR(mem)) == 0, "a buffer for them");
    nvioctl_command_buffer_map mv = {h, 0}, md = {h, 0};
    CHECK(nvioctlChannel_MapCommandBuffer(vic, &mv, 1, false) == 0 && mv.iova && !(mv.iova & 0xFFF), "MAP_BUFFER");
    CHECK(nvioctlChannel_MapCommandBuffer(dec, &md, 1, false) == 0 && md.iova, "MAP_BUFFER for the other engine");
    const u32 io = md.iova >> 8, setup = 0x0, slices = 0x1000, list = 0x5000, status = 0x6000, luma = 0x8000, chroma = 0xC000, config = 0x10000, out = 0x12000;
    // a picture (blocks of 2 GOBs, 128 bytes a row)
    u8 zero[0x38] = {0};
    nx_write(mem + setup, kVideoSetup, sizeof kVideoSetup);
    nx_write(mem + slices, kVideoSlices, sizeof kVideoSlices);
    nx_write(mem + status, zero, sizeof zero);
    Method(0x200, 3);
    Method(0x404, io + (setup >> 8));
    Method(0x408, io + (slices >> 8));
    Method(0x424, io + (status >> 8));
    Method(0x430, io + (luma >> 8));
    Method(0x474, io + (chroma >> 8));
    Kick(dec, ctrl, h, mem, list, 0xF0, sync_dec);
    u32 st[4];
    nx_read(mem + status, st, sizeof st);
    CHECK(st[0] == 7 * 5 && !st[1] && !st[3], "NVDEC's status: %u blocks, %u bad, error %u", st[0], st[1], st[3]);
    // out of the blocks with VIC: NV12 to rows of 256 bytes
    static u8 c[0x610];
#define BITS(at, from, n, v) do { u64 w_; memcpy(&w_, c + (at), 8); w_ |= (u64)(v) << (from); memcpy(c + (at), &w_, 8); (void)(n); } while (0)
    BITS(0x18, 16, 14, 111); BITS(0x18, 48, 14, 79);                                       // the output's rectangle
    BITS(0x20, 0, 7, 67); BITS(0x20, 32, 14, 111); BITS(0x20, 46, 14, 79);                 // NV12, 112 x 80
    BITS(0x28, 0, 14, 255); BITS(0x28, 14, 14, 79); BITS(0x28, 32, 14, 127); BITS(0x28, 46, 14, 39);
    BITS(0x90, 0, 1, 1); BITS(0xA0, 32, 10, 1023); BITS(0xA0, 42, 1, 1);
    BITS(0xB0, 32, 30, 111u << 16); BITS(0xB8, 32, 30, 79u << 16);
    BITS(0xC0, 16, 14, 111); BITS(0xC0, 48, 14, 79);
    BITS(0xD0, 0, 7, 67); BITS(0xD0, 11, 4, 1); BITS(0xD0, 15, 4, 1); BITS(0xD0, 32, 14, 111); BITS(0xD0, 46, 14, 79);
    BITS(0xD8, 0, 14, 127); BITS(0xD8, 14, 14, 95); BITS(0xD8, 32, 14, 63); BITS(0xD8, 46, 14, 47);
    nx_write(mem + config, c, sizeof c);
    Method(0x200, 0);
    Method(0x704, 0x61 << 16);
    Method(0x708, io + (config >> 8));
    Method(0x400, io + (luma >> 8));
    Method(0x404, io + (chroma >> 8));
    Method(0x720, io + (out >> 8));
    Method(0x724, io + ((out + 0x6000) >> 8));
    Kick(vic, ctrl, h, mem, list, 0x5D, sync_vic);
    u32 hash = 0;
    for (u32 y = 0; y < 80; ++y) { u8 row[112]; nx_read(mem + out + y * 256, row, sizeof row); for (u32 x = 0; x < 112; ++x) hash = hash * 31 + row[x]; }
    CHECK(hash == kVideoHash, "the picture is ffmpeg's (%08x)", hash);
    CHECK(nvioctlChannel_UnmapCommandBuffer(vic, &mv, 1, false) == 0 && nvioctlChannel_UnmapCommandBuffer(dec, &md, 1, false) == 0, "UNMAP_BUFFER");
    CHECK(nvClose(vic) == 0 && nvClose(dec) == 0 && nvClose(ctrl) == 0, "close the video engines");
    CHECK(nvioctlNvmap_Free(map_fd, h) == 0, "FREE");
}
#endif

// For the display test: an nvmap buffer over guest memory at `addr`; returns its id (0 on failure).
u32 nx_nv_buffer(u32 size, u64 addr) {
    static u32 fd;
    if (!fd && nvOpen(&fd, "/dev/nvmap") != 0) return 0;
    u32 h = 0, id = 0;
    if (nvioctlNvmap_Create(fd, size, &h) || nvioctlNvmap_Alloc(fd, h, 0, 1, 0x1000, 0, GPTR(addr)) || nvioctlNvmap_GetId(fd, h, &id)) return 0;
    return id;
}

int nx_nv_tests(void) {
    Session();
    u32 map_fd = 0, handle = 0, as_fd = 0;
    NvMap(&map_fd, &handle);
#ifdef NX_GNU_C
    VideoEngines(map_fd);
#endif
    AddressSpace(handle, &as_fd);
    Ctrl();
    CtrlGpu();
    Channel(map_fd, as_fd);
    printf("nvdrv: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
