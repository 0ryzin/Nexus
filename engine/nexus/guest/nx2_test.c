// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS guest test of the Switch 2's graphics system (horizon/nx2.cpp), as far as it goes: am hands it out, it opens its sessions, the
// syncpoints' values and events, the display's refresh, memory and images by number. libnx's IPC headers. Original NEXUS code.
#include <string.h>

#include "switch/sf/service.h"
#include "switch/sf/tipc.h"

Result svcConnectToNamedPort(Handle* out, const char* name);
Result svcOutputDebugString(const char* s, u64 n);
Result svcCreateTransferMemory(Handle* out, u64 addr, u64 size, u32 perm);
Result svcSignalEvent(Handle h);
void svcSleepThread(s64 nano);
Result svcResetSignal(Handle h);
Result svcWaitSynchronization(s32* index, const Handle* handles, s32 count, s64 timeout);
u64 svcGetSystemTick(void);
void* armGetTls(void) { void* p; __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(p)); return p; }

void* memset(void* d, int c, size_t n) { u8* p = d; while (n--) *p++ = (u8)c; return d; }
void* memcpy(void* d, const void* s, size_t n) { u8* a = d; const u8* b = s; while (n--) *a++ = *b++; return d; }
size_t strlen(const char* s) { size_t n = 0; while (s[n]) ++n; return n; }
typedef struct { u64 offset, info; s64 addend; } Rela;
void nx_relocate(u64 base, const u64* dyn) {
    const Rela* r = 0;
    u64 size = 0;
    for (; dyn[0]; dyn += 2) { if (dyn[0] == 7) r = (const Rela*)(base + dyn[1]); if (dyn[0] == 8) size = dyn[1]; }
    for (u64 i = 0; i < size / sizeof *r; ++i) *(u64*)(base + r[i].offset) = base + (u64)r[i].addend;
}

Result svcWaitForAddress(void* addr, u32 type, s64 value, s64 timeout); // (the value is 64 bits wide for type 3)

static char line[200];
static u32 pos, passed, failed;
static void put(const char* s) { while (*s && pos < sizeof line - 2) line[pos++] = *s++; }
static void put_dec(u64 v) { char t[21]; int n = 0; do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v); while (n) { char c[2] = { t[--n], 0 }; put(c); } }
static void flush(void) { line[pos++] = '\n'; svcOutputDebugString(line, pos); pos = 0; }
static void check(int ok, const char* name, u64 a) {
    if (ok) ++passed; else ++failed;
    put(ok ? "ok " : "FAIL "); put(name); put(" "); put_dec(a); flush();
}
static void done(void) { put("NEXUS-GUEST-TEST passed="); put_dec(passed); put(" failed="); put_dec(failed); flush(); }

static u8 pages[0x3000] __attribute__((aligned(0x1000)));
static int comes(Handle h, s64 ns) { s32 i; return svcWaitSynchronization(&i, &h, 1, ns) == 0; }
#define OPEN(of, cmd, out) (!tipcDispatch(of, cmd, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &h) && h && (tipcCreate(out, h), 1))

// ---- nvdrv as the Switch 2's driver uses it, and a frame made with it ----
static u8 heap[0x40000] __attribute__((aligned(0x20000)));   // for the GPU: words, commands, launch descriptions
static u8 picture[0x40000] __attribute__((aligned(0x20000))); // 128 x 128 pixels of four bytes, in blocks
static u8 marks[0x2000] __attribute__((aligned(0x1000))); // where queues have their semaphores: written in the second page, read in the first
static Service nv;
static u32 nv_open(const char* path) {
    u32 out[2] = { ~0u, ~0u };
    serviceDispatchOut(&nv, 0, out, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In }, .buffers = { { path, strlen(path) } });
    return out[1] ? ~0u : out[0];
}
static u32 nv_ioctl(u32 fd, u32 type, u32 nr, void* arg, u32 size) {
    const u32 in[2] = { fd, 0xC0000000u | size << 16 | type << 8 | nr };
    u32 error = ~0u;
    const Result r = serviceDispatchInOut(&nv, 1, in, error, .buffer_attrs = { SfBufferAttr_HipcAutoSelect | SfBufferAttr_In, SfBufferAttr_HipcAutoSelect | SfBufferAttr_Out },
                                          .buffers = { { arg, size }, { arg, size } });
    return r ? r : error;
}
static u32* at;
static void inc(u32 sub, u32 method, u32 n, const u32* d) { *at++ = 1u << 29 | n << 16 | sub << 13 | method / 4; while (n--) *at++ = *d++; }
#define INC(sub, method, ...) do { const u32 d_[] = { __VA_ARGS__ }; inc(sub, method, sizeof d_ / 4, d_); } while (0)
static int soon(const volatile u32* w, u32 v) { for (u32 k = 0; k < 400; ++k) { if (*w == v) return 1; svcSleepThread(5000000); } return 0; }

static void draws(TipcService* gsv, TipcService* gpu, TipcService* vi, u32 unused) {
    (void)unused;
    Handle h = 0;
    check(!tipcDispatch(gsv, 1402, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &h) && h, "the driver's session", h);
    serviceCreate(&nv, h);
    // the program's memory for the GPU, at its own address; the first word page of a two-page range is written by the queues
    const u64 words = (u64)heap, commands = (u64)heap + 0x4000, place = (u64)picture;
    const u64 ranges[2][2] = { { words, words + sizeof heap - 1 }, { place, place + sizeof picture - 1 } };
    u32 id[2] = { 0, 0 };
    check(!tipcDispatchInOut(gpu, 101, ranges[0], id[0]) && !tipcDispatchInOut(gpu, 101, ranges[1], id[1]) && id[0] && id[1] && id[0] != id[1], "memory for the GPU", id[1]);
    const u32 space = nv_open("/dev/nvhost-as-gpu"), group = nv_open("/dev/nvhost-tsg-gpu"), channel = nv_open("/dev/nvhost-gpu");
    check(space != ~0u && group != ~0u && channel != ~0u, "devices", channel);
    const u32 control = nv_open("/dev/nvhost-ctrl-gpu"), map_in[2] = { control, 0xC0084713 };
    u8 arg[8] = { 0 }, places[24];
    u32 failed_with = ~0u;
    memset(places, 0xC0, sizeof places);
    check(!serviceDispatchInOut(&nv, 12, map_in, failed_with, .buffer_attrs = { SfBufferAttr_HipcAutoSelect | SfBufferAttr_In, SfBufferAttr_HipcAutoSelect | SfBufferAttr_Out, SfBufferAttr_HipcAutoSelect | SfBufferAttr_Out },
                                .buffers = { { arg, 8 }, { arg, 8 }, { places, sizeof places } }) && !failed_with && !places[0] && !places[1] && places[23] == 5, "where the shader processors are", places[23]);
    struct { u32 flags, fd, big, pad; u64 start, end, split; } as = { 5, 0, 0, 0, 0x8000000, 0xC000000000ull, 0 };
    u32 fd = channel, priority[2] = { 0, 0 }, join[6] = { channel, 0, 0, 0, 0, 0 };
    struct { u32 cls, flags; u64 id; } object = { 0xC797, 0, 0 };
    struct { u32 entries, jobs, flags, fence[2], pad[3]; } fifo = { 0x800, 0, 0, { 0, 0 }, { 0, 0, 0 } };
    check(!nv_ioctl(space, 0x41, 0x09, &as, sizeof as) && !nv_ioctl(channel, 0x48, 0x20, priority, 4) && !nv_ioctl(space, 0x41, 0x01, &fd, 4) && !nv_ioctl(group, 0x54, 0x0B, join, sizeof join),
          "an address space, a group", 0);
    check(!nv_ioctl(channel, 0x48, 0x1A, &fifo, sizeof fifo) && !nv_ioctl(channel, 0x48, 0x09, &object, sizeof object), "a queue", fifo.fence[0]);
    // colour target 0: 128 x 128 RGBA8 in blocks of 8 GOBs, cleared; then a word that says so
    volatile u32* const said = (volatile u32*)heap;
    said[0] = said[4] = 0;
    at = (u32*)commands;
    INC(0, 0, 0xC797);
    INC(1, 0, 0); // (nothing)
    INC(0, 0x800, (u32)(place >> 32), (u32)place, 128, 128, 0xD5, 3 << 4);
    INC(0, 0x121C, 1);
    INC(0, 0xFF4, 128 << 16, 128 << 16);
    INC(0, 0xD80, 0x3F800000, 0x3F000000, 0, 0x3F800000); // red 1, green 0.5, blue 0
    INC(0, 0x19D0, 0x3C);
    INC(0, 0x5C, (u32)words, (u32)(words >> 32), 0x600D, 0, 1u); // SEM_EXECUTE: release, one word
    const u64 middle = (u64)at;
    // a second entry waits for a word that the program writes later
    INC(0, 0x5C, (u32)(words + 16), (u32)((words + 16) >> 32), 7, 0, 0u | 1u << 12); // acquire: equal
    INC(0, 0x5C, (u32)(words + 32), (u32)((words + 32) >> 32), 0x900D, 0, 1u);
    const u64 end = (u64)at;
    struct { u64 fifo; u32 n, flags, fence[2]; u64 entry[2]; } submit = { 0, 2, 0x102, { 0, 1 }, { commands | (middle - commands) / 4 << 42, middle | (end - middle) / 4 << 42 } };
    check(!nv_ioctl(channel, 0x48, 0x08, &submit, sizeof submit), "work for it", submit.fence[1]);
    check(soon(&said[0], 0x600D), "the GPU's word", said[0]);
    check(((volatile u32*)picture)[0] == 0xFF0080FF || ((volatile u32*)picture)[0] == 0xFF007FFF, "a cleared target", ((volatile u32*)picture)[0]);
    check(said[8] == 0, "a queue that waits", said[8]);
    said[4] = 7;
    check(soon(&said[8], 0x900D), "and goes on", said[8]);
    // memory of the GPU's own, drawn to by the first queue and copied out by a second one, which waits for the first
    const u64 mark = (u64)marks, own = 0x8100000000ull, range[2] = { mark, mark + sizeof marks - 1 };
    const struct __attribute__((packed)) { u32 space; u64 first, last; u32 flags, w[3], slot; } region = { 1, own, own + 0x1FFFFF, 0, { 0, 0, 0 }, 4 };
    u32 id2 = 0, four = 4;
    Handle built = 0;
    check(!tipcDispatchInOut(gpu, 101, range, id2) && !tipcDispatchIn(gpu, 12, four, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &built), "semaphores' pages", id2);
    svcResetSignal(built);
    check(!tipcDispatchIn(gpu, 214, region) && comes(built, 1000000000), "a region of the GPU's own", 0);
    // tiles of a sparse texture: one put at the program's memory, one taken away
    struct { u64 address, size; u8 no_write, cached, r12, kind, kind2, r15; u16 r16; u32 memory, r1c; u64 offset; } tiles[2] = { { 0x8300000000ull, 0x10000, 0, 0, 0, 8, 0, 0, 0, id[1], 0, 0 }, { 0x8300010000ull, 0x10000, 0, 0, 0, 6, 0, 0, 0, 0, 0, 0 } };
    const struct { u64 one; u32 space, bytes[2], sync, slot, pad; } tile_job = { 1, 1, { 40, 0 }, 0, 4, 0 };
    u8 kinds[2] = { 0, 0 };
    u64 tiles_done = 0;
    svcResetSignal(built);
    check(!tipcDispatchInOut(gpu, 216, tile_job, tiles_done, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In, SfBufferAttr_HipcMapAlias | SfBufferAttr_Out }, .buffers = { { tiles, sizeof tiles }, { kinds, sizeof kinds } }) &&
          tiles_done == 2 && kinds[0] == 8 && kinds[1] == 6 && comes(built, 1000000000), "tiles of a texture", tiles_done);
    const u32 group2 = nv_open("/dev/nvhost-tsg-gpu"), channel2 = nv_open("/dev/nvhost-gpu");
    join[0] = fd = channel2;
    object.cls = 0xC7B5;
    fifo.entries = 0x800;
    check(!nv_ioctl(channel2, 0x48, 0x20, priority, 4) && !nv_ioctl(space, 0x41, 0x01, &fd, 4) && !nv_ioctl(group2, 0x54, 0x0B, join, sizeof join) && !nv_ioctl(channel2, 0x48, 0x1A, &fifo, sizeof fifo) &&
          !nv_ioctl(channel2, 0x48, 0x09, &object, sizeof object), "a second queue", channel2);
    volatile u32* const word = (volatile u32*)marks;
    at = (u32*)(heap + 0x6000);
    const u64 copy = (u64)at;
    INC(4, 0, 0xC7B5);
    INC(0, 0x5C, (u32)(mark + 0x10), (u32)((mark + 0x10) >> 32), 3, 0, 3u | 1u << 12); // from 3 on
    INC(4, 0x400, (u32)(own >> 32), (u32)own, (u32)((words + 0x8000) >> 32), (u32)(words + 0x8000), 512, 512, 512, 8);
    INC(4, 0x300, 2u | 1u << 2 | 1u << 7 | 1u << 8 | 1u << 9);
    INC(0, 0x5C, (u32)(mark + 0x1020), (u32)((mark + 0x1020) >> 32), 5, 0, 1u);
    const u64 copied = (u64)at;
    INC(0, 0x800, (u32)(own >> 32), (u32)own, 512, 8, 0xD5, 1 << 12); // rows
    INC(0, 0xD80, 0, 0, 0x3F800000, 0x3F800000);
    INC(0, 0x19D0, 0x3C);
    INC(0, 0x5C, (u32)(mark + 0x1010), (u32)((mark + 0x1010) >> 32), 3, 0, 1u);
    const u64 drawn = (u64)at;
    struct { u64 fifo; u32 n, flags, fence[2]; u64 entry; } one = { 0, 1, 0x100, { 0, 0 }, copy | (copied - copy) / 4 << 42 };
    const u32 first = nv_ioctl(channel2, 0x48, 0x08, &one, sizeof one);
    one.fence[0] = one.fence[1] = 0;
    one.entry = copied | (drawn - copied) / 4 << 42;
    check(!first && !nv_ioctl(channel, 0x48, 0x08, &one, sizeof one), "work for both", 0);
    check(soon(&word[8], 5) && word[4] == 3 && ((volatile u32*)(heap + 0x8000))[5] == 0xFFFF0000, "one after the other", ((volatile u32*)(heap + 0x8000))[5]);
    // shown: an image of that memory
    const struct __attribute__((packed)) { u32 mode; u64 size; } make = { 3, sizeof picture };
    u32 memory = 0, image = 0;
    tipcDispatchInOut(gsv, 111, make, memory);
    const struct __attribute__((packed)) { u32 id; u64 address, size; u32 parent; u64 offset; } bind = { memory, place, sizeof picture, id[1], 0 };
    struct { u32 about[16], count, memory; } im = { { 0, 2, 127 | 127 << 16, 0, 6, 8, 1, 1 }, 1, memory };
    check(!tipcDispatchIn(gsv, 423, bind) && !tipcDispatchInOut(gsv, 429, im, image) && image, "an image of it", image);
    struct { u64 token; u32 slot, image, w4, size, w6[4], interval, w11[5], recorder, w17[3], counter, w21, value, w23, w24, w25; } frame = { 0 };
    frame.image = image;
    frame.size = 127 | 127 << 16;
    frame.interval = 1 << 16;
    frame.recorder = 1;
    frame.counter = ~submit.fence[0];
    frame.value = submit.fence[1];
    struct { u64 free; u32 counter, w3, value, w5; } shown = { 0 };
    check(!tipcDispatchInOut(vi, 229, frame, shown) && shown.free, "a frame", shown.value);
    // when it was shown (recorder 0): not yet at first
    const struct __attribute__((packed)) { u32 recorder; u64 which, most; } when = { 0, 0x11, 2 };
    struct { u64 bytes; u32 pending, pad; } told = { 0, 1, 0 };
    u64 ticks[2] = { 0, 0 };
    for (u32 k = 0; k < 200 && told.pending; ++k) {
        if (tipcDispatchInOut(vi, 53, when, told, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out }, .buffers = { { ticks, sizeof ticks } })) break;
        svcSleepThread(5000000);
    }
    check(told.bytes == 16 && !told.pending && ticks[0] && ticks[1], "when it was shown", told.bytes);
    struct { u32 slot, counter; u64 value; u32 mode, pad; } wait = { 6, shown.counter, shown.value, 0, 0 };
    Handle ev = 0;
    const u32 slot = 6;
    TipcService sync;
    tipcDispatch(gsv, 202, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &h);
    tipcCreate(&sync, h);
    check(!tipcDispatchIn(&sync, 22, slot, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &ev) && !tipcDispatchIn(&sync, 201, wait) && comes(ev, 2000000000), "the frame was taken", shown.value);
}

// A film's player: images handed over before the start wait for the pictures, which come at their times.
static void film(TipcService* gsv, TipcService* sync) {
    TipcService codec, dec;
    Handle h = 0;
    check(OPEN(gsv, 902, &codec) && OPEN(&codec, 1, &dec), "a film's decoder", h);
    static const char name[] __attribute__((aligned(16))) = "video/av1";
    const struct { u32 width, height, rate; } about = { 64, 64, 30 };
    check(!tipcDispatchIn(&dec, 101, about, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In }, .buffers = { { name, sizeof name } }), "its codec", 0);
    struct { u32 about[16], count, memory; } im = { .about = { 0, 1, 63 | 63 << 16 }, .count = 2 };
    struct { u64 size, align; } need = { 0, 0 };
    const struct { u32 about[16], count; } ask = { .about = { 0, 1, 63 | 63 << 16 }, .count = 2 };
    check(!tipcDispatchInOut(gsv, 991, ask, need) && need.size && need.size <= sizeof picture, "what its images need", need.size);
    const struct __attribute__((packed)) { u32 mode; u64 size; } make = { 3, sizeof picture };
    tipcDispatchInOut(gsv, 111, make, im.memory);
    const struct __attribute__((packed)) { u32 id; u64 address, size; u32 parent; u64 offset; } place = { im.memory, (u64)picture, sizeof picture, 1, 0 };
    u32 image = 0;
    check(!tipcDispatchIn(gsv, 114, place) && !tipcDispatchInOut(gsv, 911, im, image) && image, "its images", image);
    struct Fence { u32 counter, mode; u64 value; } first = { 0, 0, 0 }, second = { 0, 0, 0 }, now = { 0, 0, 0 };
    const struct { u32 image, pad; struct Fence done; } back = { image + 1, 0, { ~3u, 0, 0 } };
    check(!tipcDispatchInOut(&dec, 311, image, first) && !tipcDispatchInOut(&dec, 314, back, second) && second.value == first.value + 1, "handed over before the start", second.value);
    const u32 slot = 9;
    Handle ev = 0;
    struct { u32 slot, counter; u64 value; u32 mode, pad; } wait = { 9, first.counter, first.value, 0, 0 };
    check(!tipcDispatchIn(sync, 22, slot, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &ev) && !tipcDispatchIn(sync, 201, wait) && !comes(ev, 0), "no picture yet", 0);
    check(!tipcDispatchOut(&dec, 3, now, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &h) && !tipcDispatch(&dec, 6) && !comes(ev, 20000000), "started, no picture yet", 0);
    u32 shown[16] = { 0 };
    check(tipcDispatchOut(&dec, 213, shown) == 0x1c286f, "none to take", 0);
    // two frames of one colour (made by libaom)
    static const u8 packet[] __attribute__((aligned(16))) = { 0x12, 0x00, 0x0A, 0x0A, 0x00, 0x00, 0x00, 0x02, 0xAF, 0xFF, 0x9B, 0x5F, 0x20, 0x08, 0x32, 0x14, 0x10, 0x00, 0xA8, 0x00, 0x00, 0x02, 0x40, 0x00, 0x00, 0x03, 0xCE, 0x20, 0xBC, 0x54, 0xA7, 0x46, 0x4E, 0x03, 0x8E, 0xC0 };
    static const u8 packet2[] __attribute__((aligned(16))) = { 0x12, 0x00, 0x32, 0x11, 0x30, 0x03, 0xC0, 0x80, 0x00, 0x00, 0x46, 0xA8, 0x00, 0x00, 0x02, 0x40, 0x00, 0x20, 0x00, 0x99, 0x10 };
    u64 n = 0;
    struct { u64 time; u8 last; u8 pad[7]; } at0 = { 0, 0, { 0 } }, at1 = { 200000, 1, { 0 } };
    check(!tipcDispatchInOut(&dec, 109, at0, n, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In }, .buffers = { { packet, sizeof packet } }) && comes(ev, 1000000000), "the first picture", n);
    const volatile u8* const seen = picture;
    check(seen[0] == 101 && seen[64 * 63 + 63] == 101 && seen[64 * 128] == 95 && seen[64 * 128 + 1] == 187 && seen[64 * 128 + 64 * 31 + 62] == 95, "decoded", seen[0] | seen[64 * 128] << 8 | seen[64 * 128 + 1] << 16);
    check(!tipcDispatchOut(&dec, 213, shown) && shown[0] == image && shown[1] == 64, "taken", shown[0]);
    wait.value = second.value;
    const u64 from = svcGetSystemTick();
    check(!tipcDispatchInOut(&dec, 109, at1, n, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In }, .buffers = { { packet2, sizeof packet2 } }) && !tipcDispatchIn(sync, 201, wait) && comes(ev, 2000000000), "the second", n);
    const u64 ms = (svcGetSystemTick() - from) / 31250; // (31.25 ticks a us on this system)
    check(!tipcDispatchOut(&dec, 213, shown) && shown[0] == image + 1 && (shown[8] & 0xFF) == 1 && ms > 60 && ms < 1500, "at its time, and the last", ms);
    struct Fence third = { 0, 0, 0 };
    check(!tipcDispatch(&dec, 207) && !tipcDispatchInOut(&dec, 314, back, third) && third.value == second.value + 1, "given back after the end", third.value);
    wait.value = third.value;
    check(!tipcDispatchIn(sync, 201, wait) && comes(ev, 1000000000), "nothing waits for it", 0);
}

int nx_main(Handle main_thread) {
    (void)main_thread;
    Handle port = 0, h = 0;
    TipcService sm, gsv, sync, gpu, vi;
    svcConnectToNamedPort(&port, "sm:");
    tipcCreate(&sm, port);
    tipcDispatch(&sm, 0, .in_send_pid = true);
    u64 name = 0;
    memcpy(&name, "appletOE", 8);
    check(!tipcDispatchIn(&sm, 1, name, .out_handle_attrs = { SfOutHandleAttr_HipcMove }, .out_handles = &h), "appletOE", 0);
    Service oe, proxy, self, functions, scale;
    serviceCreate(&oe, h);
    serviceConvertToDomain(&oe);
    const u64 none = 0;
    check(!serviceDispatchIn(&oe, 10, none, .in_send_pid = true, .in_num_handles = 1, .in_handles = { 0xFFFF8001 }, .out_num_objects = 1, .out_objects = &proxy) &&
          !serviceDispatch(&proxy, 1, .out_num_objects = 1, .out_objects = &self) && !serviceDispatch(&proxy, 20, .out_num_objects = 1, .out_objects = &functions) &&
          !serviceDispatch(&proxy, 60, .out_num_objects = 1, .out_objects = &scale), "am's objects", 0);
    u16 two = 1;
    u8 one = 1;
    u32 three[3] = { 0, 1, 1 };
    check(!serviceDispatchOut(&functions, 320, two) && !serviceDispatchOut(&functions, 321, one) && !two && !one && !serviceDispatchOut(&scale, 10, three) && three[0] == 10, "am's commands", three[0]);
    h = 0;
    check(!serviceDispatch(&self, 2000, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &h) && h, "the graphics system, outside the domain", h);
    tipcCreate(&gsv, h);

    // a wait for a 64-bit value: all of it is compared
    {
        static _Alignas(8) u64 word = 0x500000007ull;
        const Result same = svcWaitForAddress(&word, 3, 0x500000007ll, 0), other = svcWaitForAddress(&word, 3, 0x600000007ll, 0);
        check(same == (1 | 117 << 9), "WaitIfEqual64, equal", same);
        check(other == (1 | 125 << 9), "WaitIfEqual64, another high half", other);
    }

    // a game's saves are there without being asked for, as is cache storage; another application's is not
    {
        Service fsp, opened;
        memcpy(&name, "fsp-srv", 8);
        h = 0;
        tipcDispatchIn(&sm, 1, name, .out_handle_attrs = { SfOutHandleAttr_HipcMove }, .out_handles = &h);
        serviceCreate(&fsp, h);
        struct { u8 space, pad[7]; u64 app, user[2], system; u8 type, rank; u16 index; u32 pad2; u64 unknown[3]; } save = { 1, { 0 }, 0, { 0x11, 0x22 }, 0, 1, 0, 0, 0, { 0 } };
        serviceDispatch(&fsp, 1, .in_send_pid = true);
        check(!serviceDispatchIn(&fsp, 51, save, .out_num_objects = 1, .out_objects = &opened), "the user's save", 0);
        save.type = 5; save.user[0] = save.user[1] = 0;
        check(!serviceDispatchIn(&fsp, 51, save, .out_num_objects = 1, .out_objects = &opened), "cache storage", 0);
        save.type = 1; save.app = 0x0100000000099000ull;
        const Result r = serviceDispatchIn(&fsp, 51, save, .out_num_objects = 1, .out_objects = &opened);
        check(r == (2 | 1002 << 9), "another application's save", r);
    }

    const u64 token = 0x123456789ABCDEFull;
    u64 back = 0;
    check(!tipcDispatchInOut(&gsv, 0, token, back) && back == token, "a handshake", 0);
    const u64 wanted = 6;
    check(!tipcDispatchInOut(&gsv, 115, wanted, back) && back == 6, "features", back);
    check(OPEN(&gsv, 202, &sync) && OPEN(&gsv, 497, &gpu) && OPEN(&gsv, 305, &vi), "its sessions", h);

    // the syncpoints' values in shared memory
    Handle theirs[2], events[2] = { 0, 0 };
    svcCreateTransferMemory(&theirs[0], (u64)pages, 0x1000, 3);
    svcCreateTransferMemory(&theirs[1], (u64)pages + 0x1000, 0x2000, 1);
    const u32 ask[2] = { 1, 0x1F8 };
    check(!tipcDispatchIn(&gsv, 204, ask, .in_num_handles = 2, .in_handles = { theirs[0], theirs[1] }, .out_handle_attrs = { SfOutHandleAttr_HipcCopy, SfOutHandleAttr_HipcCopy }, .out_handles = events) &&
          events[0] && events[1] && !svcSignalEvent(events[0]) && svcSignalEvent(events[1]) == 0xE401, "204: two events, the first for the game to signal", events[1]);
    const volatile u32* head = (const volatile u32*)(pages + 0x1000);
    check(head[0] == 1 && head[2] == 0x1F8 && head[3] == 0x40, "its header", head[2]);
    volatile u64* bits = (volatile u64*)(pages + head[6]);
    const volatile u64* answered = (const volatile u64*)(pages + 0x1000 + head[7]);
    bits[0] ^= 1 << 3; // a wait for syncpoint 3
    check(comes(events[1], 1000000000) && answered[0] == bits[0], "an answer to a wait", answered[0]);

    // the same through a slot's event
    u32 slot = 5, slots = 0;
    Handle ev = 0;
    check(!tipcDispatchOut(&sync, 1, slots) && slots == 32 && !tipcDispatchIn(&sync, 22, slot, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &ev) && !comes(ev, 0), "a slot's event", slots);
    struct { u32 slot, counter; u64 value; u32 mode, pad; } wait = { 5, ~3u, 0, 0, 0 };
    check(!tipcDispatchIn(&sync, 201, wait) && comes(ev, 0), "a value that is reached", 0);
    wait.value = 1;
    check(!tipcDispatchIn(&sync, 201, wait) && !comes(ev, 0), "one that is not", 0);
    check(!tipcDispatchIn(&sync, 202, slot) && comes(ev, 0), "given up", 0);
    const u32 counter = ~3u;
    struct { u32 lo, hi, pad; } value = { 1, 1, 1 };
    check(!tipcDispatchInOut(&sync, 103, counter, value) && !value.lo && !value.hi, "a counter's value", value.lo);

    // the GPU's numbers
    u32 range[2] = { 9, 0 }, space = 0, device = 0;
    u64 va[3] = { 0, 0, 0 };
    const u64 label[3] = { 0x7570476D52764Eull, 0, 0 };
    check(!tipcDispatchOut(&gpu, 11, range) && !range[0] && range[1] == 31 && !tipcDispatchOut(&gpu, 33, space) && space, "events, an address space", range[1]);
    check(!tipcDispatchOut(&gpu, 203, va) && va[1] == 0x8000000 && va[1] + va[2] == 0xC000000000ull && !tipcDispatchInOut(&gpu, 41, label, device) && device == 1, "its addresses, a device", device);
    const u32 job = 2;
    ev = 0;
    check(!tipcDispatchIn(&gpu, 12, job, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &ev) && !comes(ev, 0) && !tipcDispatchIn(&gpu, 21, job) && comes(ev, 0), "a job's event", 0);

    // the display
    const u32 event = 0;
    const struct { u64 display; u32 slot, pad; } bind = { 0x00746C7561666564ull, 0, 0 };
    Handle refresh = 0;
    check(!tipcDispatchIn(&vi, 31, event, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &refresh) && !tipcDispatchIn(&vi, 261, bind), "the refresh event", 0);
    svcResetSignal(refresh);
    comes(refresh, 100000000);
    svcResetSignal(refresh);
    const u64 t0 = svcGetSystemTick();
    u32 n = 0;
    for (; n < 6 && comes(refresh, 100000000); ++n) svcResetSignal(refresh);
    const u64 ms = (svcGetSystemTick() - t0) / 31250;
    check(n == 6 && ms > 50 && ms < 400, "six refreshes, 60 a second", ms);

    // memory and an image of it
    const struct __attribute__((packed)) { u32 mode; u64 size; } make = { 3, 0xF00000 };
    u32 memory = 0;
    check(!tipcDispatchInOut(&gsv, 111, make, memory) && memory, "native memory", memory);
    const struct __attribute__((packed)) { u32 id; u64 address, size; u32 parent; u64 offset; } place = { memory, 0x210A974000, 0xF00000, 1, 0 };
    check(!tipcDispatchIn(&gsv, 423, place), "its place", 0);
    struct { u32 about[16], count, memory; } im = { .count = 1, .memory = memory };
    u32 image = 0;
    check(!tipcDispatchInOut(&gsv, 429, im, image) && image && !tipcDispatchIn(&gsv, 315, image), "an image for the window", image);
    im.memory = memory + 7;
    check(tipcDispatchInOut(&gsv, 429, im, image) == 0xE401, "an image of memory that is not there", 0);
    draws(&gsv, &gpu, &vi, 0);
    film(&gsv, &sync);
    // the service never answers a session's end: the kernel says that it is closed (the console's film library insists on it)
    const Handle ending = sync.session;
    hipcMakeRequestInline(armGetTls(), .type = TipcCommandType_Close);
    const Result ended = svcSendSyncRequest(ending), again = svcSendSyncRequest(ending);
    check(ended == 0xF601 && again == 0xF601 && !svcCloseHandle(ending), "a session's end", ended);
    done();
    return 0;
}
