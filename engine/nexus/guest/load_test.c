// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS guest test of loading as games do it: fsp-srv is made a domain, its session is cloned for each loading
// thread, and all of them read the program's RomFS through the one storage object, while a thread on every core wakes
// every millisecond and takes the time. The RomFS is a pattern (tools/mknro.py --pattern). libnx's IPC headers.
// Original NEXUS code. The last line is "NEXUS-GUEST-TEST passed=<n> failed=<m>".
#include <string.h>

#include "switch/sf/service.h"
#include "switch/sf/tipc.h"

Result svcConnectToNamedPort(Handle* out, const char* name);
Result svcOutputDebugString(const char* s, u64 n);
Result svcSetHeapSize(u64* out, u64 size);
Result svcCreateThread(Handle* out, void (*entry)(void*), void* arg, void* stack_top, s32 prio, s32 core);
Result svcStartThread(Handle h);
void svcExitThread(void);
void svcSleepThread(s64 ns);
u64 svcGetSystemTick(void);
Result svcWaitSynchronization(s32* index, const Handle* handles, s32 count, s64 timeout);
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

enum { kReaders = 3, kPiece = 3 << 20 };
static u8 stacks[8][0x4000] __attribute__((aligned(0x1000)));
static Service storage[kReaders];
static u8* buffer[kReaders];
static s64 total;
static u32 wrong[kReaders], bad[kReaders], stop;
static u64 worst[4], turns[4];

static void reader(void* arg) { // each a part of its own, in pieces of an odd size
    const u32 id = (u32)(u64)arg;
    const s64 from = total / kReaders * id & ~15ll, to = total / kReaders * (id + 1) & ~15ll;
    for (s64 at = from; at < to;) {
        const u64 n = (u64)(to - at) < kPiece - 0x30 ? (u64)(to - at) : kPiece - 0x30;
        struct { s64 off; u64 size; } in = { at, n };
        if (serviceDispatchIn(&storage[id], 0, in, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out | SfBufferAttr_HipcMapTransferAllowsNonSecure }, .buffers = { { buffer[id], n } })) { ++bad[id]; break; }
        const u32* w = (const u32*)buffer[id];
        for (u64 k = 0; k < n / 4; k += 61) if (w[k] != (u32)((u64)at / 4 + k) * 0x9E3779B1u) ++wrong[id];
        at += (s64)n;
    }
    svcExitThread();
}
static void ticker(void* arg) {
    const u32 id = (u32)(u64)arg;
    u64 last = svcGetSystemTick();
    while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE)) {
        svcSleepThread(1000000);
        const u64 now = svcGetSystemTick();
        if (now - last > worst[id]) worst[id] = now - last;
        last = now;
        ++turns[id];
    }
    svcExitThread();
}

int nx_main(Handle main_thread) {
    (void)main_thread;
    Handle port = 0, h = 0;
    TipcService sm;
    check(!svcConnectToNamedPort(&port, "sm:"), "sm:", 0);
    tipcCreate(&sm, port);
    check(!tipcDispatch(&sm, 0, .in_send_pid = true), "RegisterClient", 0);
    u64 name = 0, heap = 0;
    memcpy(&name, "fsp-srv", 7);
    check(!tipcDispatchIn(&sm, 1, name, .out_handle_attrs = { SfOutHandleAttr_HipcMove }, .out_handles = &h), "fsp-srv", 0);
    Service fsp, rom;
    serviceCreate(&fsp, h);
    check(!serviceConvertToDomain(&fsp), "a domain", 0);
    const u64 none = 0;
    check(!serviceDispatchIn(&fsp, 1, none, .in_send_pid = true), "SetCurrentProcess", 0);
    check(!serviceDispatch(&fsp, 200, .out_num_objects = 1, .out_objects = &rom), "OpenDataStorageByCurrentProcess", 0);
    check(!serviceDispatchOut(&rom, 4, total) && total > (8 << 20), "its size", (u64)total);
    check(!svcSetHeapSize(&heap, 0x200000 * 8), "heap", 0);
    Handle threads[8];
    for (u32 k = 0; k < 4; ++k) {
        svcCreateThread(&threads[kReaders + k], ticker, (void*)(u64)k, stacks[kReaders + k] + sizeof stacks[0], 30, (s32)(k < 3 ? k : 0));
        svcStartThread(threads[kReaders + k]);
    }
    const u64 begin = svcGetSystemTick();
    for (u32 k = 0; k < kReaders; ++k) {
        buffer[k] = (u8*)heap + k * kPiece;
        if (serviceClone(&rom, &storage[k])) ++bad[k];
        svcCreateThread(&threads[k], reader, (void*)(u64)k, stacks[k] + sizeof stacks[0], 44, (s32)k);
        svcStartThread(threads[k]);
    }
    s32 i;
    for (u32 k = 0; k < kReaders; ++k) svcWaitSynchronization(&i, &threads[k], 1, -1);
    const u64 took = svcGetSystemTick() - begin;
    __atomic_store_n(&stop, 1, __ATOMIC_RELEASE);
    for (u32 k = 0; k < 4; ++k) svcWaitSynchronization(&i, &threads[kReaders + k], 1, -1);
    u64 longest = 0, all = 0;
    for (u32 k = 0; k < 4; ++k) { if (worst[k] > longest) longest = worst[k]; all += turns[k]; }
    for (u32 k = 0; k < kReaders; ++k) check(!wrong[k] && !bad[k], "what a thread read", wrong[k] + bad[k]);
    check(all > 0, "the other threads went on", all);
    put("read "); put_dec((u64)total >> 20); put(" MiB in "); put_dec(took / 19200); put(" ms; a thread that sleeps 1 ms was away for at most "); put_dec(longest * 10 / 192); put(" us"); flush();
    done();
    return 0;
}
