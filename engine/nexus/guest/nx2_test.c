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
          events[0] && events[1], "204", events[1]);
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
    check(!tipcDispatchOut(&gpu, 203, va) && va[1] == 0x8000000 && va[1] + va[2] == 0xC100000000ull && !tipcDispatchInOut(&gpu, 41, label, device) && device == 1, "its addresses, a device", device);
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
    done();
    return 0;
}
