// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS step-1 guest test. Runs as guest code on NEXUS's CPU interpreter, kernel and host services.
// Every check prints "ok <name>" or "FAIL <name> ..." through svcOutputDebugString; the last line is
// "NEXUS-GUEST-TEST passed=<n> failed=<m>". The host test (tests/run_guest_tests.py) requires
// failed=0, the expected pass count, and a normal process exit.
#include "nx.h"

// ---------------- tiny runtime ----------------
void* memset(void* d, int c, size_t n) { u8* p = d; while (n--) *p++ = (u8)c; return d; }
void* memcpy(void* d, const void* s, size_t n) { u8* a = d; const u8* b = s; while (n--) *a++ = *b++; return d; }
size_t nx_strlen(const char* s) { size_t n = 0; while (s[n]) ++n; return n; }

#if defined(__aarch64__)
typedef struct { u64 r_offset, r_info; s64 r_addend; } Rela;
typedef struct { s64 tag; u64 val; } Dyn;
void nx_relocate(u64 base, const Dyn* dyn) {
    const Rela* rela = 0;
    u64 relasz = 0;
    for (; dyn->tag; ++dyn) {
        if (dyn->tag == 7) rela = (const Rela*)(base + dyn->val);
        if (dyn->tag == 8) relasz = dyn->val;
    }
    for (u64 i = 0; rela && i < relasz / sizeof(Rela); ++i) {
        if ((u32)rela[i].r_info != 1027) svcBreak(0, 0xBAD0, rela[i].r_info); // only R_AARCH64_RELATIVE expected
        *(u64*)(base + rela[i].r_offset) = base + (u64)rela[i].r_addend;
    }
}
#else // AArch32: REL relocations, addend in place
typedef struct { u32 r_offset, r_info; } Rel;
typedef struct { s32 tag; u32 val; } Dyn;
void nx_relocate(u32 base, const Dyn* dyn) {
    const Rel* rel = 0;
    u32 relsz = 0;
    for (; dyn->tag; ++dyn) {
        if (dyn->tag == 17) rel = (const Rel*)(uptr)(base + dyn->val); // DT_REL
        if (dyn->tag == 18) relsz = dyn->val;                         // DT_RELSZ
    }
    for (u32 i = 0; rel && i < relsz / sizeof(Rel); ++i) {
        if ((rel[i].r_info & 0xFF) != 23) svcBreak(0, 0xBAD0, rel[i].r_info); // only R_ARM_RELATIVE expected
        *(u32*)(uptr)(base + rel[i].r_offset) += base;
    }
}
#endif

static u8 locked_page[0x1000] __attribute__((aligned(0x1000))); // its permission is locked for good
static char line[256];
static u32 pos;
static void put(const char* s) { while (*s && pos < sizeof line - 1) line[pos++] = *s++; }
static void put_hex(u64 v) {
    char b[19]; b[0] = '0'; b[1] = 'x';
    int n = 0; char t[16];
    do { t[n++] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v);
    for (int i = 0; i < n; ++i) b[2 + i] = t[n - 1 - i];
    b[2 + n] = 0;
    put(b);
}
static void put_dec(u64 v) { char t[21]; int n = 0; do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v); while (n) { char c[2] = {t[--n], 0}; put(c); } }
static void flush(void) { line[pos++] = '\n'; svcOutputDebugString(line, pos); pos = 0; }

static u32 passed, failed;
// The handler of this program's faults (crt0.S calls it): notes the fault and steps over the instruction, always 32 bits.
static volatile u32 exceptions, exception_kind, exception_esr;
static volatile u64 exception_far;
#if defined(__aarch64__)
#define FAULT_STORE "str %w0, [%1]"
#define FAULT_UNDEFINED ".inst 0"
Result nx_exception(u32 kind, u64* r) { exception_kind = kind; exception_esr = (u32)(r[13] >> 32); exception_far = r[14]; r[11] += 4; exceptions = exceptions + 1; return 0; }
#else
#if defined(__thumb__)
#define FAULT_STORE "str.w %0, [%1]"
#define FAULT_UNDEFINED "udf.w #0"
#else
#define FAULT_STORE "str %0, [%1]"
#define FAULT_UNDEFINED "udf #0"
#endif
Result nx_exception(u32 kind, u32* r) { exception_kind = kind; exception_esr = r[15]; exception_far = r[16]; r[10] += 4; exceptions = exceptions + 1; return 0; }
#endif
static void check(int ok, const char* name, u64 a, u64 b) {
    if (ok) { ++passed; put("ok "); put(name); }
    else { ++failed; put("FAIL "); put(name); put(" "); put_hex(a); put(" "); put_hex(b); }
    flush();
}
#define CHECK(c, name, a, b) check((c), (name), (u64)(a), (u64)(b))

#define TIMED_OUT 0xEA01u
#define CANCELLED 0xEC01u
#define INVALID_HANDLE 0xE401u
#define INVALID_SIZE 0xCA01u
#define INVALID_PRIORITY 0xE001u
#define NOT_FOUND 0xF201u
#define WAIT_MASK 0x40000000u

// ---------------- user-space mutex / condvar (as Horizon software uses the arbitration SVCs) --------
static void mutex_lock(u32* m) {
    const u32 self = self_handle();
    for (;;) {
        u32 v = __atomic_load_n(m, __ATOMIC_ACQUIRE);
        if (v == 0) {
            if (__atomic_compare_exchange_n(m, &v, self, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
            continue;
        }
        if (!(v & WAIT_MASK)) {
            u32 want = v | WAIT_MASK;
            if (!__atomic_compare_exchange_n(m, &v, want, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) continue;
            v = want;
        }
        svcArbitrateLock(v & ~WAIT_MASK, m, self);
        if ((__atomic_load_n(m, __ATOMIC_ACQUIRE) & ~WAIT_MASK) == self) return;
    }
}
static u32 arbitrate_returns;
static void mutex_lock_counted(u32* m) {
    const u32 self = self_handle();
    for (;;) {
        u32 v = __atomic_load_n(m, __ATOMIC_ACQUIRE);
        if (v == 0) {
            if (__atomic_compare_exchange_n(m, &v, self, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
            continue;
        }
        if (!(v & WAIT_MASK)) {
            u32 want = v | WAIT_MASK;
            if (!__atomic_compare_exchange_n(m, &v, want, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) continue;
            v = want;
        }
        svcArbitrateLock(v & ~WAIT_MASK, m, self);
        ++arbitrate_returns;
        if ((__atomic_load_n(m, __ATOMIC_ACQUIRE) & ~WAIT_MASK) == self) return;
    }
}
static void mutex_unlock(u32* m) {
    u32 v = self_handle();
    if (__atomic_compare_exchange_n(m, &v, 0, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) return;
    svcArbitrateUnlock(m);
}

// ---------------- worker threads ----------------
typedef struct {
    Handle self;
    int kind;
    Handle ev_in, ev_out;
    u32* mutex;
    u32* counter;
    u32* cv;
    u32* addr;
    volatile u32 result;
    volatile u32 progress;
    volatile u32 began;
} Work;

static void worker(void* arg) {
    Work* w = arg;
    set_self_handle(w->self);
    w->began = 1;
    s32 idx = -1;
    switch (w->kind) {
    case 0: // wait for an event, then signal back
        w->result = svcWaitSynchronization(&idx, &w->ev_in, 1, -1);
        w->progress = (u32)idx + 1;
        svcSignalEvent(w->ev_out);
        break;
    case 1: // contended mutex: 500 increments, yielding inside the critical section
        for (int i = 0; i < 500; ++i) {
            mutex_lock(w->mutex);
            u32 c = *w->counter;
            if ((i & 15) == 0) svcSleepThread(0);
            *w->counter = c + 1;
            mutex_unlock(w->mutex);
        }
        break;
    case 2: // consumer: wait on the condition variable until the counter is non-zero
        mutex_lock(w->mutex);
        while (*w->counter == 0) svcWaitProcessWideKeyAtomic(w->mutex, w->cv, w->self, -1);
        w->progress = *w->counter;
        *w->counter = 0;
        mutex_unlock(w->mutex);
        break;
    case 3: // wait forever on an event: CancelSynchronization ends it
        w->result = svcWaitSynchronization(&idx, &w->ev_in, 1, -1);
        break;
    case 5: // blocks on a held mutex: the kernel must put it to sleep, not let it spin
        mutex_lock_counted(w->mutex);
        w->progress = 1;
        mutex_unlock(w->mutex);
        break;
    case 6: // counts for ever, until told to stop
        while (!*(volatile u32*)w->addr) ++w->progress;
        break;
    case 4: // address arbitration: wait while *addr == 0
        w->result = svcWaitForAddress(w->addr, 2 /* WaitIfEqual */, 0, -1);
        w->progress = *w->addr;
        break;
    }
    svcExitThread();
}

static u8* heap;
static u64 heap_used;
static void* alloc(u64 n) { void* p = heap + heap_used; heap_used += (n + 15) & ~15ull; return p; }

static Handle start_worker(Work* w, int core) {
    Handle h = 0;
    u8* stack = alloc(0x10000);
    Result r = svcCreateThread(&h, worker, w, stack + 0x10000, 44, core);
    if (r) { CHECK(0, "create worker", r, core); return 0; }
    w->self = h;
    svcStartThread(h);
    return h;
}

// The worker has reached the call it waits in, or its loop: it runs, and had 20 ms for it. (Emulated time may be real.)
static void let_it_get_there(Work* w) {
    while (!w->began) svcSleepThread(1000000);
    svcSleepThread(20000000);
}

// ---------------- IPC (HIPC + CMIF, written by hand) ----------------
static Handle g_copied; // the first copied handle of the last reply
// Builds a CMIF request in TLS: [hdr0 hdr1 (handle desc + pid)] [B desc] raw{pad SFCI ver cmd token args}
static Result ipc(Handle session, u32 type, u32 cmd, const void* args, u32 args_len, int send_pid,
                  void* bbuf, u32 bsize, void* out, u32 out_len, Handle* moved) {
    u32* m = tls();
    memset(m, 0, 0x100);
    u32 w = 2;
    const u32 nb = bbuf ? 1 : 0;
    const u32 raw_words = (16 + 16 + args_len + 3) / 4;
    m[0] = type | (nb << 24);
    m[1] = raw_words | (send_pid ? 0x80000000u : 0);
    if (send_pid) { m[w++] = 1; w += 2; } // send pid; the kernel fills the pid words
    if (nb) {
        u64 a = U64(bbuf);
        m[w++] = bsize;
        m[w++] = (u32)a;
        m[w++] = (u32)(((a >> 32) & 0xF) << 28) | (u32)(((a >> 36) & 7) << 2);
    }
    u8* raw = (u8*)m + w * 4;
    u8* cmif = (u8*)(uptr)((U64(raw) + 15) & ~15ull);
    u32* h = (u32*)cmif;
    h[0] = 0x49434653; h[1] = 0; h[2] = cmd; h[3] = 0;
    memcpy(cmif + 16, args, args_len);
    Result r = svcSendSyncRequest(session);
    if (r) return r;
    // reply: [hdr0 hdr1 (handle desc, handles)] raw{pad SFCO ver result token out}
    u32 rw = 2;
    if (m[1] & 0x80000000u) {
        u32 hd = m[rw++];
        u32 ncopy = (hd >> 1) & 15, nmove = (hd >> 5) & 15;
        if (hd & 1) rw += 2;
        if (ncopy) g_copied = m[rw];
        rw += ncopy;
        if (nmove && moved) *moved = m[rw];
        rw += nmove;
    }
    u8* rc = (u8*)(uptr)((U64((u8*)m + rw * 4) + 15) & ~15ull);
    u32* rh = (u32*)rc;
    if (rh[0] != 0x4F434653) return 0xDEAD;
    memcpy(out, rc + 16, out_len);
    return rh[2];
}

int nx_main(Handle main_thread) {
    put("NEXUS guest test: hello from guest code, main thread handle "); put_hex(main_thread); flush();
    CHECK(main_thread != 0 && main_thread != CUR_THREAD, "main thread handle", main_thread, 0);

    // ---- memory ----
    MemoryInfo mi; u32 pi = 0;
    Result r = svcQueryMemory(&mi, &pi, U64(&nx_main));
    CHECK(r == 0 && mi.type == 3 && mi.perm == 5, "QueryMemory: own code is Code, R-X", mi.type, mi.perm);
    static const char ro_marker[] = "read-only data";
    r = svcQueryMemory(&mi, &pi, U64(ro_marker));
    CHECK(r == 0 && mi.type == 3 && mi.perm == 1 && ro_marker[0] == 'r', "QueryMemory: read-only data is Code, R--", mi.type, mi.perm);
    u64 heap_region = 0, heap_region_size = 0, total = 0, used = 0;
    svcGetInfo(&heap_region, 4, CUR_PROCESS, 0);
    svcGetInfo(&heap_region_size, 5, CUR_PROCESS, 0);
    svcGetInfo(&total, 6, CUR_PROCESS, 0);
    CHECK(heap_region && heap_region_size >= 0x200000 && total > 0, "GetInfo heap region and total memory", heap_region, total);
    u64 heap_addr = 0;
    r = svcSetHeapSize(&heap_addr, 0x400000);
    CHECK(r == 0 && heap_addr == heap_region, "SetHeapSize 4 MiB at the heap region", r, heap_addr);
    heap = (u8*)(uptr)heap_addr;
    for (u32 i = 0; i < 0x400000; i += 0x1000) heap[i] = (u8)(i >> 12);
    int good = 1;
    for (u32 i = 0; i < 0x400000; i += 0x1000) good &= heap[i] == (u8)(i >> 12);
    CHECK(good, "heap reads back what was written", 0, 0);
    r = svcQueryMemory(&mi, &pi, heap_addr);
    CHECK(r == 0 && mi.type == 5 && mi.perm == 3 && mi.addr == heap_addr && mi.size == 0x400000, "QueryMemory: heap is Normal, RW-", mi.type, mi.size);
    u64 ignored = 0;
    CHECK(svcSetHeapSize(&ignored, 0x100000) == INVALID_SIZE, "SetHeapSize rejects a size that is not 2 MiB aligned", 0, 0);
    svcGetInfo(&used, 7, CUR_PROCESS, 0);
    CHECK(used >= 0x400000, "GetInfo used memory includes the heap", used, 0);
    u64 bad = 0;
    CHECK(svcGetInfo(&bad, 4, 0x1234, 0) == INVALID_HANDLE, "GetInfo with a bad handle", 0, 0);
    r = svcSetMemoryPermission(heap_addr + 0x3FF000, 0x1000, 1);
    svcQueryMemory(&mi, &pi, heap_addr + 0x3FF000);
    CHECK(r == 0 && mi.perm == 1 && mi.addr == heap_addr + 0x3FF000, "SetMemoryPermission makes a heap page read-only", r, mi.perm);
    svcSetMemoryPermission(heap_addr + 0x3FF000, 0x1000, 3);
    // svcMapMemory into the stack region, write through the alias, read back after unmapping
    u64 stack_region = 0;
    svcGetInfo(&stack_region, 14, CUR_PROCESS, 0);
    const u64 alias = stack_region + 0x1000000;
    r = svcMapMemory(alias, heap_addr + 0x200000, 0x10000);
    svcQueryMemory(&mi, &pi, heap_addr + 0x200000);
    CHECK(r == 0 && (mi.attr & 1), "MapMemory locks the source", r, mi.attr);
    *(volatile u32*)(alias + 0x40) = 0xC0FFEE;
    r = svcUnmapMemory(alias, heap_addr + 0x200000, 0x10000);
    CHECK(r == 0 && *(volatile u32*)(heap_addr + 0x200040) == 0xC0FFEE, "UnmapMemory: source sees the alias's write", r, *(volatile u32*)(heap_addr + 0x200040));
    // svcCreateTransferMemory: the source is locked with the given permission until the handle closes
    Handle tmem = 0, ignored_h = 0;
    r = svcCreateTransferMemory(&tmem, heap_addr + 0x210000, 0x10000, 0);
    svcQueryMemory(&mi, &pi, heap_addr + 0x210000);
    CHECK(r == 0 && tmem && (mi.attr & 1) && mi.perm == 0 && mi.size == 0x10000, "CreateTransferMemory locks the source with no access", r, mi.perm);
    CHECK(svcCreateTransferMemory(&ignored_h, heap_addr + 0x210000, 0x10000, 0) == 0xD401, "CreateTransferMemory of lent memory: InvalidCurrentMemory", 0, 0);
    CHECK(svcCreateTransferMemory(&ignored_h, heap_addr + 0x220000, 0x10000, 2) == 0xD801, "CreateTransferMemory write-only: InvalidNewMemoryPermission", 0, 0);
    r = svcCloseHandle(tmem);
    svcQueryMemory(&mi, &pi, heap_addr + 0x210000);
    CHECK(r == 0 && !(mi.attr & 1) && mi.perm == 3, "closing the transfer memory restores the source", mi.attr, mi.perm);
    heap_used = 0x10000;

    // ---- threads, events, waits ----
    Handle w1 = 0, r1 = 0, w2 = 0, r2 = 0;
    CHECK(svcCreateEvent(&w1, &r1) == 0 && svcCreateEvent(&w2, &r2) == 0, "CreateEvent", 0, 0);
    Work* a = alloc(sizeof(Work));
    memset(a, 0, sizeof *a);
    a->kind = 0; a->ev_in = r1; a->ev_out = w2;
    Handle ta = start_worker(a, 1);
    let_it_get_there(a);
    CHECK(a->progress == 0, "worker is still blocked before the event is signaled", a->progress, 0);
    svcSignalEvent(w1);
    s32 idx = -1;
    r = svcWaitSynchronization(&idx, &r2, 1, 1000000000);
    CHECK(r == 0 && idx == 0 && a->result == 0 && a->progress == 1, "event round trip between two threads", r, a->result);
    r = svcWaitSynchronization(&idx, &ta, 1, 1000000000);
    CHECK(r == 0, "waiting on a thread handle returns when it exits", r, 0);
    svcClearEvent(w2);
    const u64 t0 = svcGetSystemTick();
    r = svcWaitSynchronization(&idx, &r2, 1, 2000000); // 2 ms
    const u64 t1 = svcGetSystemTick();
    // upper bound too: virtual time skips to the next deadline, so a wrong (huge) timeout would also
    // "time out" at once; 1 s of ticks is far beyond 2 ms plus scheduling
    CHECK(r == TIMED_OUT && t1 - t0 >= 38400 && t1 - t0 < 19200000, "timeout: TimedOut after 2 ms of ticks", r, t1 - t0);
    CHECK(svcWaitSynchronization(&idx, &r2, 1, 0) == TIMED_OUT, "timeout 0 polls", 0, 0);
    CHECK(svcResetSignal(r2) == 0xFA01, "ResetSignal on an unsignaled event is InvalidState", 0, 0);
    Handle bogus = 0x7FFF;
    CHECK(svcWaitSynchronization(&idx, &bogus, 1, 0) == INVALID_HANDLE, "waiting on a bad handle", 0, 0);
    s32 prio = 0;
    CHECK(svcGetThreadPriority(&prio, CUR_THREAD) == 0 && prio == 44, "GetThreadPriority", prio, 0);
    Handle dummy;
    CHECK(svcCreateThread(&dummy, worker, 0, heap + 0x8000, 64, 0) == INVALID_PRIORITY, "CreateThread rejects priority 64", 0, 0);
    u64 tid = 0;
    CHECK(svcGetThreadId(&tid, CUR_THREAD) == 0 && tid != 0, "GetThreadId", tid, 0);

    // ---- contended user-space mutex across three cores ----
    static u32 mutex, counter;
    Work m1, m2;
    memset(&m1, 0, sizeof m1); memset(&m2, 0, sizeof m2);
    m1.kind = m2.kind = 1;
    m1.mutex = m2.mutex = &mutex; m1.counter = m2.counter = &counter;
    Handle tm1 = start_worker(&m1, 1), tm2 = start_worker(&m2, 2);
    for (int i = 0; i < 500; ++i) {
        mutex_lock(&mutex);
        u32 c = counter;
        if ((i & 15) == 0) svcSleepThread(0);
        counter = c + 1;
        mutex_unlock(&mutex);
    }
    Handle both[2] = {tm1, tm2};
    svcWaitSynchronization(&idx, &both[0], 1, -1);
    svcWaitSynchronization(&idx, &both[1], 1, -1);
    CHECK(counter == 1500 && mutex == 0, "mutex: 3 threads x 500 increments, no lost update", counter, mutex);

    // ---- a contended lock sleeps in the kernel until the owner releases it ----
    static u32 held;
    Work b1; memset(&b1, 0, sizeof b1);
    b1.kind = 5; b1.mutex = &held;
    mutex_lock(&held);
    Handle tb = start_worker(&b1, 1);
    let_it_get_there(&b1); // 5 ms with the lock held
    CHECK(b1.progress == 0 && (held & WAIT_MASK), "a waiter sets the waiter flag and does not get the lock", b1.progress, held);
    mutex_unlock(&held);
    svcWaitSynchronization(&idx, &tb, 1, -1);
    CHECK(b1.progress == 1 && arbitrate_returns == 1 && held == 0, "ArbitrateLock slept once and handed the lock over", arbitrate_returns, held);

    // ---- condition variable ----
    static u32 cv, cmutex, value;
    Work c1; memset(&c1, 0, sizeof c1);
    c1.kind = 2; c1.mutex = &cmutex; c1.counter = &value; c1.cv = &cv;
    Handle tc = start_worker(&c1, 1);
    let_it_get_there(&c1);
    CHECK(cv == 1, "condition key is set while a thread waits", cv, 0);
    mutex_lock(&cmutex);
    value = 42;
    svcSignalProcessWideKey(&cv, 1);
    mutex_unlock(&cmutex);
    svcWaitSynchronization(&idx, &tc, 1, -1);
    CHECK(c1.progress == 42 && value == 0, "condition variable: consumer woke and saw the value", c1.progress, value);
    CHECK(cv == 0, "condition key cleared when no waiter is left", cv, 0);

    // ---- CancelSynchronization ----
    Handle w3, r3;
    svcCreateEvent(&w3, &r3);
    Work k1; memset(&k1, 0, sizeof k1);
    k1.kind = 3; k1.ev_in = r3; k1.result = 1;
    Handle tk = start_worker(&k1, 2);
    let_it_get_there(&k1);
    svcCancelSynchronization(tk);
    svcWaitSynchronization(&idx, &tk, 1, -1);
    CHECK(k1.result == CANCELLED, "CancelSynchronization interrupts a wait", k1.result, 0);

    // ---- address arbitration ----
    static u32 word;
    Work d1; memset(&d1, 0, sizeof d1);
    d1.kind = 4; d1.addr = &word; d1.result = 1;
    Handle td = start_worker(&d1, 1);
    let_it_get_there(&d1);
    word = 7;
    svcSignalToAddress(&word, 0, 0, 1);
    svcWaitSynchronization(&idx, &td, 1, -1);
    CHECK(d1.result == 0 && d1.progress == 7, "WaitForAddress woken by SignalToAddress", d1.result, d1.progress);

    // the signal that also tells through the word who still waits: 1 more without a waiter, 1 less when all that wait are woken
    Work d2; memset(&d2, 0, sizeof d2);
    d2.kind = 4; d2.addr = &word; d2.result = 1;
    word = 0;
    Handle td2 = start_worker(&d2, 1);
    let_it_get_there(&d2);
    r = svcSignalToAddress(&word, 2, 0, 1);
    const u32 after_one = word;
    svcWaitSynchronization(&idx, &td2, 1, -1);
    const Result nobody = svcSignalToAddress(&word, 2, (s32)after_one, 1), wrong_value = svcSignalToAddress(&word, 2, 5, 1);
    CHECK(r == 0 && d2.result == 0 && after_one == 0xFFFFFFFFu && nobody == 0 && word == 0 && wrong_value != 0, "SignalAndModifyByWaitingCountIfEqual", after_one, word);

    // ---- handles ----
    CHECK(svcCloseHandle(w3) == 0 && svcCloseHandle(w3) == INVALID_HANDLE, "CloseHandle, then the handle is invalid", 0, 0);
    CHECK(svcSignalEvent(w3) == INVALID_HANDLE, "a closed event handle cannot be signaled", 0, 0);

    // ---- IPC: sm: and csrng ----
    Handle sm = 0;
    r = svcConnectToNamedPort(&sm, "sm:");
    CHECK(r == 0 && sm, "ConnectToNamedPort(\"sm:\")", r, sm);
    Handle nope = 0;
    CHECK(svcConnectToNamedPort(&nope, "nexus-nope") == NOT_FOUND, "ConnectToNamedPort of an unknown name is NotFound", 0, 0);
    u64 reserved = 0;
    u32 dummy_out;
    r = ipc(sm, 4, 0, &reserved, 8, 1, 0, 0, &dummy_out, 0, 0);
    CHECK(r == 0, "sm: RegisterClient", r, 0);
    u16 pbs = 0;
    r = ipc(sm, 5, 3, 0, 0, 0, 0, 0, &pbs, 2, 0);
    CHECK(r == 0 && pbs != 0, "CMIF control QueryPointerBufferSize", r, pbs);
    u64 name = 0;
    memcpy(&name, "csrng", 5);
    Handle rng = 0;
    r = ipc(sm, 4, 1, &name, 8, 0, 0, 0, &dummy_out, 0, &rng);
    CHECK(r == 0 && rng, "sm: GetServiceHandle(\"csrng\") moves a session handle", r, rng);
    u8* buf = alloc(64);
    memset(buf, 0, 64);
    r = ipc(rng, 4, 0, 0, 0, 0, buf, 64, &dummy_out, 0, 0);
    u32 nonzero = 0;
    for (int i = 0; i < 64; ++i) nonzero += buf[i] != 0;
    CHECK(r == 0 && nonzero > 32, "csrng GenerateRandomBytes fills a B buffer", r, nonzero);
    // ---- shared memory: hid's, mapped with svcMapSharedMemory ----
    memcpy(&name, "hid\0\0\0\0\0", 8);
    Handle hid = 0, res = 0;
    r = ipc(sm, 4, 1, &name, 8, 0, 0, 0, &dummy_out, 0, &hid);
    u64 aruid = 0x100;
    if (r == 0) r = ipc(hid, 4, 0, &aruid, 8, 1, 0, 0, &dummy_out, 0, &res); // CreateAppletResource
    g_copied = 0;
    if (r == 0) r = ipc(res, 4, 0, 0, 0, 0, 0, 0, &dummy_out, 0, 0);       // GetSharedMemoryHandle
    const Handle shm = g_copied;
    CHECK(r == 0 && shm, "hid shared memory handle (copied)", r, shm);
    // a free spot outside heap and alias: just below the code region's end would be in use, so use
    // the stack region's upper part
    u64 sr_base = 0, sr_size = 0;
    svcGetInfo(&sr_base, 14, CUR_PROCESS, 0);
    svcGetInfo(&sr_size, 15, CUR_PROCESS, 0);
    const uptr at = (uptr)(sr_base + sr_size - 0x100000);
    CHECK(svcMapSharedMemory(shm, at, 0x1000, 1) == 0xCA01, "MapSharedMemory with the wrong size: InvalidSize", 0, 0);
    CHECK(svcMapSharedMemory(shm, at, 0x40000, 3) == 0xD801, "MapSharedMemory read-write of read-only memory: InvalidNewMemoryPermission", 0, 0);
    CHECK(svcMapSharedMemory(shm, (uptr)heap_region, 0x40000, 1) == 0xDC01, "MapSharedMemory into the heap region: InvalidMemoryRegion", 0, 0);
    r = svcMapSharedMemory(shm, at, 0x40000, 1);
    CHECK(r == 0, "MapSharedMemory read-only", r, 0);
    MemoryInfo smi; u32 spi = 0;
    svcQueryMemory(&smi, &spi, at);
    CHECK(smi.type == 6 && smi.perm == 1 && smi.size == 0x40000, "shared memory is Shared, R--", smi.type, smi.perm);
    const volatile u32* npad_style = (const volatile u32*)(at + 0x9A00);
    CHECK(*npad_style == 0, "npad entry readable (no controller before activation)", *npad_style, 0);
    CHECK(svcUnmapSharedMemory(shm, at, 0x40000) == 0, "UnmapSharedMemory", 0, 0);
    CHECK(svcCloseHandle(shm) == 0 && svcCloseHandle(res) == 0 && svcCloseHandle(hid) == 0, "close hid handles", 0, 0);

    CHECK(svcCloseHandle(rng) == 0 && svcCloseHandle(sm) == 0, "close service sessions", 0, 0);

    // ---- memory attributes, the program's own physical memory ----
    CHECK(svcSetMemoryAttribute((uptr)heap_region, 0x1000, 8, 8) == 0, "SetMemoryAttribute: uncached", 0, 0);
    MemoryInfo ami; u32 api = 0;
    svcQueryMemory(&ami, &api, heap_region);
    CHECK(ami.attr == 8 && ami.size == 0x1000, "QueryMemory shows the attribute", ami.attr, ami.size);
    CHECK(svcSetMemoryAttribute((uptr)heap_region, 0x1000, 8, 0) == 0 && svcSetMemoryAttribute((uptr)heap_region, 0x1000, 0, 8) == 0xE801, "and it is taken back; a value outside the mask: InvalidCombination", 0, 0);
    CHECK(svcSetMemoryAttribute((uptr)heap_region, 0x1000, 0x10, 0x10) == 0xD401 && svcSetMemoryAttribute((uptr)locked_page, 0x1000, 0x10, 0) == 0xE801 &&
          svcSetMemoryPermission((uptr)locked_page, 0x1000, 1) == 0 && svcSetMemoryAttribute((uptr)locked_page, 0x1000, 0x10, 0x10) == 0 &&
          svcSetMemoryPermission((uptr)locked_page, 0x1000, 3) == 0xD401, "a permission lock (libnx's start-up locks its constants)", 0, 0);
    svcQueryMemory(&ami, &api, (uptr)locked_page);
    CHECK(ami.attr == 0x10 && ami.perm == 1, "QueryMemory shows it", ami.attr, ami.perm);
    u64 resource = 0, used0 = 0, alias_region = 0;
    svcGetInfo(&resource, 16, CUR_PROCESS, 0);
    svcGetInfo(&used0, 17, CUR_PROCESS, 0);
    svcGetInfo(&alias_region, 2, CUR_PROCESS, 0);
    const uptr pm = (uptr)alias_region + 0x200000;
    u64 alias_size = 0;
    svcGetInfo(&alias_size, 3, CUR_PROCESS, 0);
    if (resource && !alias_size) { // a 32-bit program without the alias region
        CHECK(svcMapPhysicalMemory(pm, 0x1000) == 0xDC01, "MapPhysicalMemory without the alias region: InvalidMemoryRegion", 0, 0);
        CHECK(svcUnmapPhysicalMemory(pm, 0x1000) == 0xDC01, "UnmapPhysicalMemory likewise", 0, 0);
    } else if (resource) { // (an ExeFS whose NPDM asks for one)
        r = svcMapPhysicalMemory(pm + 0x1000, 0x1000);
        volatile u32* q = (volatile u32*)(pm + 0x1000);
        if (r == 0) *q = 77;
        r |= svcMapPhysicalMemory(pm, 0x4000); // the page in the middle stays
        u64 used = 0;
        svcGetInfo(&used, 17, CUR_PROCESS, 0);
        CHECK(r == 0 && *q == 77 && *(volatile u32*)(pm + 0x3000) == 0 && used >= used0 && used <= used0 + 0x10000, "MapPhysicalMemory around a mapped page", r, used);
        r = svcUnmapPhysicalMemory(pm, 0x4000);
        svcQueryMemory(&ami, &api, pm);
        // Page by page, in no order, some given back and taken again: each is empty when it comes and keeps what is written.
        int fine = 1;
        for (u32 k = 0; k < 1536; ++k) {
            volatile u32* at = (volatile u32*)(pm + (uptr)(k * 1019 % 1536) * 0x1000);
            fine &= svcMapPhysicalMemory((uptr)at, 0x1000) == 0 && at[0] == 0 && at[1023] == 0;
            if (!fine) break;
            at[0] = at[1023] = k + 1;
        }
        for (u32 k = 0; fine && k < 1536; k += 3) fine &= svcUnmapPhysicalMemory(pm + (uptr)(k * 1019 % 1536) * 0x1000, 0x1000) == 0;
        for (u32 k = 0; fine && k < 1536; ++k) {
            volatile u32* at = (volatile u32*)(pm + (uptr)(k * 1019 % 1536) * 0x1000);
            if (k % 3 == 0) fine &= svcMapPhysicalMemory((uptr)at, 0x1000) == 0 && at[0] == 0 && at[1023] == 0;
            else fine &= at[0] == k + 1 && at[1023] == k + 1;
        }
        r |= !fine || svcUnmapPhysicalMemory(pm, 1536 * 0x1000);
        // What is mapped is the program's memory, not its system resource, which only holds the records: twice the resource, as Unreal
        // Engine's games do in small pieces. More than there is fails with the limit's error (or the region's, where that is smaller).
        u64 before = 0, after = 0, total = 0, records = 0;
        svcGetInfo(&before, 7, CUR_PROCESS, 0);
        svcGetInfo(&total, 6, CUR_PROCESS, 0);
        for (uptr at = 0; at < 2 * (uptr)resource; at += 0x100000) r |= svcMapPhysicalMemory(pm + at, 0x100000);
        if (r == 0) { *(volatile u32*)(pm + 2 * (uptr)resource - 4) = 99; r = *(volatile u32*)(pm + 2 * (uptr)resource - 4) != 99; }
        svcGetInfo(&after, 7, CUR_PROCESS, 0);
        svcGetInfo(&records, 17, CUR_PROCESS, 0);
        const Result over = svcMapPhysicalMemory(pm, (uptr)total);
        const int undone = svcUnmapPhysicalMemory(pm, 2 * (uptr)resource) == 0;
        svcGetInfo(&used, 7, CUR_PROCESS, 0);
        CHECK(r == 0 && ami.type == 0 && after == before + 2 * resource && records < resource / 16 && (over == 0x10801 || over == 0xDC01) && undone && used == before,
              "MapPhysicalMemory of more than the system resource", r, over);
    } else {
        CHECK(svcMapPhysicalMemory(pm, 0x1000) == 0xFA01, "MapPhysicalMemory without a system resource: InvalidState", 0, 0);
        CHECK(svcUnmapPhysicalMemory(pm, 0x1000) == 0xFA01, "UnmapPhysicalMemory likewise", 0, 0);
    }
    // ---- pausing a thread, its context, its run time ----
    static u32 stop;
    Work p1; memset(&p1, 0, sizeof p1);
    p1.kind = 6; p1.addr = &stop;
    Handle tp = start_worker(&p1, 1);
    let_it_get_there(&p1);
    CHECK(svcSetThreadActivity(tp, 1) == 0 && svcSetThreadActivity(tp, 1) == 0xFA01, "SetThreadActivity: paused, once", 0, 0);
    const u32 seen = *(volatile u32*)&p1.progress;
    static u64 context[0x320 / 8];
    r = svcGetThreadContext3(context, tp);
    svcSleepThread(2000000);
    CHECK(seen && *(volatile u32*)&p1.progress == seen, "a paused thread does not run", seen, p1.progress);
    CHECK(r == 0 && (uptr)context[0x100 / 8] >= (uptr)&worker && (uptr)context[0x100 / 8] < (uptr)&worker + 0x1000, "GetThreadContext3: its pc is in its function", r, context[0x100 / 8]);
    u64 ticks = 0, idle = 0;
    CHECK(svcGetInfo(&ticks, 25, tp, ~0ull) == 0 && ticks > 1000 && svcGetInfo(&idle, 10, 0, 3) == 0 && idle > ticks, "ThreadTickCount and IdleTickCount", ticks, idle);
    CHECK(svcSetThreadActivity(tp, 0) == 0 && svcSetThreadActivity(CUR_THREAD, 1) == 0xF401, "resumed; pausing oneself: Busy", 0, 0);
    int ran = 0;
    for (int i = 0; i < 2000 && !ran; ++i) { svcSleepThread(1000000); ran = *(volatile u32*)&p1.progress != seen; }
    stop = 1;
    svcWaitSynchronization(&idx, &tp, 1, -1);
    CHECK(ran, "and it runs again", p1.progress, seen);
    // ---- resource limits, other information ----
    u64 rl = 0, lim = 0, cur = 0;
    r = svcGetInfo(&rl, 9, 0, 0);
    r |= svcGetResourceLimitLimitValue(&lim, (Handle)rl, 1) | svcGetResourceLimitCurrentValue(&cur, (Handle)rl, 1);
    CHECK(r == 0 && lim == 800 && cur >= 1 && cur < 20, "the limit and number of threads", lim, cur);
    u64 excc = 0, app = 0;
    CHECK(svcGetInfo(&excc, 20, CUR_PROCESS, 0) == 0 && excc && *(volatile u32*)(uptr)excc == 0 && svcGetInfo(&app, 23, CUR_PROCESS, 0) == 0 && app == 1, "exception context, application flag", excc, app);
    // ---- transfer memory mapped by its owner ----
    u8* lent = (u8*)(((uptr)alloc(0x3000) + 0xFFF) & ~(uptr)0xFFF);
    lent[5] = 9;
    Handle tm = 0;
    const uptr tm_at = at + 0x80000;
    r = svcCreateTransferMemory(&tm, (uptr)lent, 0x1000, 0);
    CHECK(r == 0 && svcMapTransferMemory(tm, tm_at, 0x1000, 1) == 0xFA01 && svcMapTransferMemory(tm, tm_at, 0x1000, 0) == 0 && ((volatile u8*)tm_at)[5] == 9, "MapTransferMemory: the lent bytes", r, 0);
    svcQueryMemory(&ami, &api, tm_at);
    CHECK(ami.type == 0xD && svcUnmapTransferMemory(tm, tm_at, 0x1000) == 0 && svcCloseHandle(tm) == 0 && lent[5] == 9, "its state, UnmapTransferMemory", ami.type, 0);
    // ---- code made by the program: written in one view, run in another ----
    Handle cm = 0;
    r = svcCreateCodeMemory(&cm, (uptr)lent, 0x1000);
    const uptr cw = tm_at, cx = tm_at + 0x10000;
    CHECK(r == 0 && svcControlCodeMemory(cm, 0, cw, 0x1000, 3) == 0 && svcControlCodeMemory(cm, 1, cx, 0x1000, 3) == 0xD801 && svcControlCodeMemory(cm, 1, cx, 0x1000, 5) == 0, "code memory: two views", r, 0);
#ifdef __aarch64__
    ((volatile u32*)cw)[0] = 0x528000E0; ((volatile u32*)cw)[1] = 0xD65F03C0; // mov w0, #7; ret
    __asm__ volatile("dsb ish; ic ivau, %0; dsb ish; isb" :: "r"(cx));
#else
    ((volatile u32*)cw)[0] = 0xE3A00007; ((volatile u32*)cw)[1] = 0xE12FFF1E;
#endif
    const u32 seven = ((u32 (*)(void))cx)();
    svcQueryMemory(&ami, &api, cx);
    CHECK(seven == 7 && ami.type == 0x14 && ami.perm == 5 && svcControlCodeMemory(cm, 2, cw, 0x1000, 0) == 0 && svcControlCodeMemory(cm, 3, cx, 0x1000, 0) == 0 && svcCloseHandle(cm) == 0 && (lent[0] = 1) == 1, "it runs; the memory comes back", seven, ami.type);
    // ---- a request in a buffer of the program's own ----
    Handle sm2 = 0;
    u32* ub = (u32*)lent;
    memset(ub, 0, 0x1000);
    ub[0] = 5; ub[1] = 10; // QueryPointerBufferSize, a control request
    ub[4] = 0x49434653; ub[6] = 3;
    svcConnectToNamedPort(&sm2, "sm:");
    r = svcSendSyncRequestWithUserBuffer(ub, 0x1000, sm2);
    CHECK(r == 0 && ub[4] == 0x4F434653 && ub[6] == 0 && (u16)ub[8] == 0x8000, "SendSyncRequestWithUserBuffer", r, ub[8]);
    svcCloseHandle(sm2);

    {
        u64 v = 9;
        CHECK(svcGetInfo(&v, 8, 0, 0) == 0 && v == 0 && svcGetInfo(&v, 8, CUR_PROCESS, 0) == 0xE401 && svcGetInfo(&v, 11, 0, 4) == 0xE801 && svcGetInfo(&v, 65000, 0, 0) == 0xF001,
              "GetInfo: no debugger, asked for with no handle; what this kernel does not have", v, 0);
    }
    // A fault goes to the program's own handler (nx_exception below), which looks at it and steps over the instruction.
    {
        const u32 n0 = exceptions;
        u32 kept = 0x1234;
        __asm__ volatile(FAULT_STORE : "+r"(kept) : "r"((uptr)0x48) : "memory");
        CHECK(exceptions == n0 + 1 && kept == 0x1234 && exception_kind == 0x101 && exception_far == 0x48 && exception_esr == 0x92000047, "a write to nowhere: the program's exception handler, and on", exception_kind, exception_esr);
        __asm__ volatile(FAULT_UNDEFINED : : : "memory");
        CHECK(exceptions == n0 + 2 && exception_kind == 0x100 && exception_esr >> 26 == 0, "an undefined instruction likewise", exception_kind, exception_esr);
    }

    const u64 t2 = svcGetSystemTick();
    CHECK(t2 > t1, "GetSystemTick is monotonic", t1, t2);
    put("NEXUS-GUEST-TEST passed="); put_dec(passed); put(" failed="); put_dec(failed); flush();
    return 0;
}
