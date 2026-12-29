// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS guest test of code that runs on several cores at the same time (nexus_run --core-threads): exclusives,
// memory ordering, locks, events, pausing, preemption, threads that move, and mappings that change while other
// cores work. Every result is also right on the deterministic scheduler, where the same program must pass.
// Original NEXUS code. The last line is "NEXUS-GUEST-TEST passed=<n> failed=<m>".
#include "nx.h"

void* memset(void* d, int c, size_t n) { u8* p = d; while (n--) *p++ = (u8)c; return d; }
void* memcpy(void* d, const void* s, size_t n) { u8* a = d; const u8* b = s; while (n--) *a++ = *b++; return d; }
typedef struct { u64 r_offset, r_info; s64 r_addend; } Rela;
typedef struct { s64 tag; u64 val; } Dyn;
void nx_relocate(u64 base, const Dyn* dyn) {
    const Rela* rela = 0;
    u64 relasz = 0;
    for (; dyn->tag; ++dyn) {
        if (dyn->tag == 7) rela = (const Rela*)(base + dyn->val);
        if (dyn->tag == 8) relasz = dyn->val;
    }
    for (u64 i = 0; rela && i < relasz / sizeof(Rela); ++i) *(u64*)(base + rela[i].r_offset) = base + (u64)rela[i].r_addend;
}

static char line[200];
static u32 pos, passed, failed;
static void put(const char* s) { while (*s && pos < sizeof line - 2) line[pos++] = *s++; }
static void put_dec(u64 v) { char t[21]; int n = 0; do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v); while (n) { char c[2] = {t[--n], 0}; put(c); } }
static void flush(void) { line[pos++] = '\n'; svcOutputDebugString(line, pos); pos = 0; }
static void check(int ok, const char* name, u64 a, u64 b) {
    if (ok) ++passed; else ++failed;
    put(ok ? "ok " : "FAIL "); put(name);
    if (!ok) { put(" "); put_dec(a); put(" "); put_dec(b); }
    flush();
}

// ---- threads ----
#define CORES 4
typedef struct { void (*fn)(u32 id, u32* rnd); u32 id; Handle self; } Start;
static Start starts[16];
static Handle handles[16];
static u8 stacks[16][0x4000] __attribute__((aligned(0x1000)));
static void entry(void* arg) {
    Start* s = arg;
    set_self_handle(s->self);
    u32 rnd = 0x9E3779B9u * (s->id + 1);
    s->fn(s->id, &rnd);
    svcExitThread();
}
static u32 random_next(u32* r) { *r ^= *r << 13; *r ^= *r >> 17; *r ^= *r << 5; return *r; }
static Handle begin(u32 slot, void (*fn)(u32, u32*), s32 prio, s32 core) {
    starts[slot].fn = fn;
    starts[slot].id = slot;
    if (svcCreateThread(&starts[slot].self, entry, &starts[slot], stacks[slot] + sizeof stacks[slot], prio, core)) svcBreak(0, 1, slot);
    handles[slot] = starts[slot].self;
    svcStartThread(handles[slot]);
    return handles[slot];
}
static void finish(u32 slot) {
    s32 i;
    svcWaitSynchronization(&i, &handles[slot], 1, -1);
    svcCloseHandle(handles[slot]);
}
static void on_all_cores(void (*fn)(u32, u32*)) {
    for (u32 c = 0; c < CORES; ++c) begin(c, fn, 44, (s32)c);
    for (u32 c = 0; c < CORES; ++c) finish(c);
}
static volatile u32 barrier_count, barrier_turn;
static void meet(void) { // every worker waits for the others (yielding: the host may have fewer cores)
    const u32 turn = __atomic_load_n(&barrier_turn, __ATOMIC_ACQUIRE);
    if (__atomic_add_fetch(&barrier_count, 1, __ATOMIC_ACQ_REL) == CORES) {
        __atomic_store_n(&barrier_count, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&barrier_turn, turn + 1, __ATOMIC_RELEASE);
    } else while (__atomic_load_n(&barrier_turn, __ATOMIC_ACQUIRE) == turn) svcSleepThread(0);
}

// ---- a lock that is held for a moment, as nn::os has them ----
// Who takes it counts up a number in its thread's memory: while that is not 0 the kernel lets no other thread have the core, and
// notes there that one wants it. Without that, a more urgent thread of the same core waits for ever for one that cannot go on.
static volatile u32 short_lock, short_done;
static u32 stuck, short_errors, short_taken;
static int short_enter(void) {
    volatile u16* const state = (volatile u16*)((u8*)tls() + 0x100);
    ++state[0];
    for (u32 n = 0; __atomic_exchange_n(&short_lock, 1, __ATOMIC_ACQUIRE); ++n) if (n > 30000000) return 0;
    return 1;
}
static void short_leave(void) {
    volatile u16* const state = (volatile u16*)((u8*)tls() + 0x100);
    __atomic_store_n(&short_lock, 0, __ATOMIC_RELEASE);
    if (!--state[0] && state[1]) { svcSynchronizePreemptionState(); if (state[1]) ++short_errors; }
}
static void holder(u32 id, u32* rnd) {
    (void)id;
    for (u32 i = 0; i < 150 || (!*(volatile u32*)&short_taken && i < 100000); ++i) {
        if (!short_enter()) { ++stuck; break; }
        for (u32 k = 0; k < 3000; ++k) random_next(rnd);
        short_leave();
        for (u32 k = 0; k < 100; ++k) random_next(rnd);
    }
    short_done = 1;
}
static void impatient(u32 id, u32* rnd) {
    (void)id; (void)rnd;
    while (!short_done && !stuck) {
        svcSleepThread(50000);
        if (!short_enter()) { ++stuck; __atomic_store_n(&short_lock, 0, __ATOMIC_RELEASE); break; }
        ++short_taken;
        short_leave();
    }
}

// ---- 1. exclusives of every size ----
#define ADDS 20000
static u64 a64_ __attribute__((aligned(64)));
static u32 a32_;
static u16 a16_;
static u8 a8_;
static u64 pair_[2] __attribute__((aligned(16)));
static void atomics(u32 id, u32* rnd) {
    (void)id; (void)rnd;
    for (u32 i = 0; i < ADDS; ++i) {
        __atomic_fetch_add(&a64_, 0x100000001ull, __ATOMIC_RELAXED);
        __atomic_fetch_add(&a32_, 3, __ATOMIC_SEQ_CST);
        __atomic_fetch_add(&a16_, 1, __ATOMIC_ACQ_REL);
        __atomic_fetch_add(&a8_, 1, __ATOMIC_RELAXED);
        u64 lo, hi;
        u32 failed_store;
        do { // both halves change together
            __asm__ volatile("ldaxp %0, %1, %3\n\tadd %0, %0, #1\n\tadd %1, %1, #2\n\tstlxp %w2, %0, %1, %3" : "=&r"(lo), "=&r"(hi), "=&r"(failed_store), "+Q"(pair_) : : "memory");
        } while (failed_store);
    }
}

// ---- 2. ordering ----
static volatile u64 x_ __attribute__((aligned(64))), y_ __attribute__((aligned(64)));
static volatile u64 r_[CORES] __attribute__((aligned(64)));
static u64 bad_sb, bad_sb_ordered, bad_mp;
#define ROUNDS 500
static void ordering(u32 id, u32* rnd) {
    for (u32 round = 0; round < ROUNDS; ++round) {
        // store buffering with DMB ISH: not both may miss the other's store
        meet();
        if (id == 0) { x_ = y_ = 0; }
        meet();
        for (u32 n = random_next(rnd) & 63; n; --n) __asm__ volatile("nop");
        if (id == 0) { x_ = 1; __asm__ volatile("dmb ish"); r_[0] = y_; }
        if (id == 1) { y_ = 1; __asm__ volatile("dmb ish"); r_[1] = x_; }
        meet();
        if (id == 0) { if (!r_[0] && !r_[1]) ++bad_sb; x_ = y_ = 0; }
        meet();
        for (u32 n = random_next(rnd) & 63; n; --n) __asm__ volatile("nop");
        // the same with STLR and LDAR alone
        if (id == 2) { __atomic_store_n(&x_, 1, __ATOMIC_SEQ_CST); r_[2] = __atomic_load_n(&y_, __ATOMIC_SEQ_CST); }
        if (id == 3) { __atomic_store_n(&y_, 1, __ATOMIC_SEQ_CST); r_[3] = __atomic_load_n(&x_, __ATOMIC_SEQ_CST); }
        meet();
        if (id == 0) { if (!r_[2] && !r_[3]) ++bad_sb_ordered; x_ = y_ = 0; }
        meet();
        // message passing: whoever sees the flag sees the message
        if (id == 1) { x_ = round + 1; __atomic_store_n(&y_, 1, __ATOMIC_RELEASE); }
        else { while (!__atomic_load_n(&y_, __ATOMIC_ACQUIRE)) svcSleepThread(0); if (x_ != round + 1) __atomic_fetch_add(&bad_mp, 1, __ATOMIC_RELAXED); }
    }
}

// ---- 3. mutex and condition variable, as Horizon software uses the kernel ----
#define WAIT_MASK 0x40000000u
static void mutex_lock(u32* m) {
    const u32 self = self_handle();
    for (;;) {
        u32 v = 0;
        if (__atomic_compare_exchange_n(m, &v, self, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
        if (!(v & WAIT_MASK) && !__atomic_compare_exchange_n(m, &v, v | WAIT_MASK, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) continue;
        svcArbitrateLock(v & ~WAIT_MASK, m, self);
        if ((__atomic_load_n(m, __ATOMIC_ACQUIRE) & ~WAIT_MASK) == self) return;
    }
}
static void mutex_unlock(u32* m) {
    u32 v = self_handle();
    if (__atomic_compare_exchange_n(m, &v, 0, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) return;
    svcArbitrateUnlock(m);
}
static u32 mutex_, not_empty, not_full;
static u64 plain_counter;
static void locked(u32 id, u32* rnd) {
    (void)id;
    for (u32 i = 0; i < 3000; ++i) {
        mutex_lock(&mutex_);
        const u64 v = plain_counter;
        for (u32 n = random_next(rnd) & 15; n; --n) __asm__ volatile("nop");
        plain_counter = v + 1;
        mutex_unlock(&mutex_);
    }
}
#define QUEUE 4
#define ITEMS 3000
static u32 queue_[QUEUE], q_head, q_count;
static u64 taken_sum[CORES], taken_n[CORES];
static void queue_worker(u32 id, u32* rnd) { // two producers, two consumers
    (void)rnd;
    for (u32 i = 0; i < ITEMS; ++i) {
        mutex_lock(&mutex_);
        if (id < 2) {
            while (q_count == QUEUE) svcWaitProcessWideKeyAtomic(&mutex_, &not_full, self_handle(), -1);
            queue_[(q_head + q_count++) % QUEUE] = i + 1;
            mutex_unlock(&mutex_);
            if (__atomic_load_n(&not_empty, __ATOMIC_SEQ_CST)) svcSignalProcessWideKey(&not_empty, 1); // (no waiters: no call)
        } else {
            while (!q_count) svcWaitProcessWideKeyAtomic(&mutex_, &not_empty, self_handle(), -1);
            taken_sum[id] += queue_[q_head];
            ++taken_n[id];
            q_head = (q_head + 1) % QUEUE;
            --q_count;
            mutex_unlock(&mutex_);
            if (__atomic_load_n(&not_full, __ATOMIC_SEQ_CST)) svcSignalProcessWideKey(&not_full, 1);
        }
    }
}

// ---- 4. address arbiter: a semaphore passed round ----
static u32 sem_;
static u64 sem_taken;
static void semaphore(u32 id, u32* rnd) {
    (void)rnd;
    for (u32 i = 0; i < 2000; ++i) {
        if (id < 2) { __atomic_fetch_add(&sem_, 1, __ATOMIC_SEQ_CST); svcSignalToAddress(&sem_, 0, 0, 1); }
        else for (;;) {
            u32 v = __atomic_load_n(&sem_, __ATOMIC_SEQ_CST);
            if (!v) { svcWaitForAddress(&sem_, 2 /* WaitIfEqual */, 0, -1); continue; }
            if (__atomic_compare_exchange_n(&sem_, &v, v - 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) { __atomic_fetch_add(&sem_taken, 1, __ATOMIC_RELAXED); break; }
        }
    }
}

// ---- 5. events between cores ----
static Handle ping_w, ping_r, pong_w, pong_r;
static u32 ball;
static u32 ball_errors;
static void ping_pong(u32 id, u32* rnd) {
    (void)rnd;
    if (id > 1) return;
    s32 i;
    for (u32 n = 0; n < 2000; ++n) {
        if (id == 0) {
            ball = n * 2 + 1;
            svcSignalEvent(ping_w);
            svcWaitSynchronization(&i, &pong_r, 1, -1);
            svcResetSignal(pong_r);
            if (ball != n * 2 + 2) ++ball_errors;
        } else {
            svcWaitSynchronization(&i, &ping_r, 1, -1);
            svcResetSignal(ping_r);
            if (ball != n * 2 + 1) ++ball_errors;
            ball = n * 2 + 2;
            svcSignalEvent(pong_w);
        }
    }
}

// ---- 6. pausing, preemption, sharing a core, moving ----
static volatile u64 spins[16];
static volatile u32 stop_spinning, seen_cores;
static volatile u32 urgent_ran;
static void spin(u32 id, u32* rnd) { (void)rnd; while (!stop_spinning) { ++spins[id]; __atomic_fetch_or(&seen_cores, 1u << svcGetCurrentProcessorNumber(), __ATOMIC_RELAXED); } }
static void count_only(u32 id, u32* rnd) { (void)rnd; while (!stop_spinning) ++spins[id]; } // (never enters the kernel)
static void urgent(u32 id, u32* rnd) { (void)id; (void)rnd; s32 i; svcWaitSynchronization(&i, &ping_r, 1, -1); urgent_ran = 1; }

// ---- 7. mappings that change under other cores' feet ----
static u64 heap;
static u32 map_errors;
static volatile u32 mapping_done;
static void mappings(u32 id, u32* rnd) {
    if (id == 0) { // the main thread's core changes mappings, with a value that must come through each of them
        u64 stack_region = 0;
        svcGetInfo(&stack_region, 14, 0xFFFF8001, 0);
        const u64 at = stack_region + 0x10000000;
        for (u32 i = 0; i < 300; ++i) {
            volatile u32* src = (volatile u32*)(heap + 0x100000);
            volatile u32* dst = (volatile u32*)at;
            *src = i;
            if (svcMapMemory(at, heap + 0x100000, 0x2000)) { ++map_errors; break; }
            if (*dst != i) ++map_errors;
            *dst = i + 1000;
            dst[0x400] = i;
            if (svcUnmapMemory(at, heap + 0x100000, 0x2000)) { ++map_errors; break; }
            if (*src != i + 1000 || src[0x400] != i) ++map_errors;
        }
        mapping_done = 1;
        return;
    }
    volatile u32* mine = (volatile u32*)(heap + 0x10000 * id); // the others write and check their own pages all the time
    for (u32 round = 1; !mapping_done || round < 50; ++round) {
        const u32 salt = random_next(rnd);
        for (u32 k = 0; k < 0x2000; k += 0x101) mine[k] = salt + k;
        for (u32 k = 0; k < 0x2000; k += 0x101) if (mine[k] != salt + k) __atomic_fetch_add(&map_errors, 1, __ATOMIC_RELAXED);
    }
}

void nx_main(Handle self) {
    set_self_handle(self);
    on_all_cores(atomics);
    check(a64_ == 0x100000001ull * ADDS * CORES, "64-bit exclusives lose nothing", a64_, ADDS * CORES);
    check(a32_ == 3 * ADDS * CORES, "32-bit exclusives lose nothing", a32_, 3 * ADDS * CORES);
    check(a16_ == (u16)(ADDS * CORES) && a8_ == (u8)(ADDS * CORES), "16-bit and 8-bit exclusives lose nothing", a16_, a8_);
    check(pair_[0] == ADDS * CORES && pair_[1] == 2 * ADDS * CORES, "exclusive pairs change as one", pair_[0], pair_[1]);

    on_all_cores(ordering);
    check(bad_sb == 0, "a store before DMB ISH is seen by loads after the other core's", bad_sb, ROUNDS);
    check(bad_sb_ordered == 0, "LDAR is not done before an earlier STLR", bad_sb_ordered, ROUNDS);
    check(bad_mp == 0, "what was stored before STLR is there for who sees it with LDAR", bad_mp, ROUNDS);

    on_all_cores(locked);
    check(plain_counter == 3000 * CORES && mutex_ == 0, "a mutex keeps the other cores out", plain_counter, mutex_);
    on_all_cores(queue_worker);
    check(taken_n[2] == ITEMS && taken_n[3] == ITEMS && taken_sum[2] + taken_sum[3] == (u64)ITEMS * (ITEMS + 1), "condition variables: every item arrives once", taken_sum[2] + taken_sum[3], (u64)ITEMS * (ITEMS + 1));
    on_all_cores(semaphore);
    check(sem_ == 0 && sem_taken == 4000, "address arbiter: every permit is taken once", sem_, sem_taken);

    svcCreateEvent(&ping_w, &ping_r);
    svcCreateEvent(&pong_w, &pong_r);
    on_all_cores(ping_pong);
    check(ball_errors == 0, "events hand over between cores 4,000 times", ball_errors, 0);

    // a thread that never enters the kernel is stopped where it is
    const Handle p = begin(5, count_only, 44, 1);
    while (!spins[5]) svcSleepThread(1000000);
    u32 pause_errors = 0;
    static u64 context[0x320 / 8];
    for (u32 i = 0; i < 50; ++i) {
        if (svcSetThreadActivity(p, 1)) ++pause_errors;
        const u64 a = spins[5];
        if (svcGetThreadContext3(context, p)) ++pause_errors;
        svcSleepThread(200000);
        if (spins[5] != a) ++pause_errors;
        const u64 pc = context[32];
        if (svcGetThreadContext3(context, p) || context[32] != pc) ++pause_errors;
        if (svcSetThreadActivity(p, 0)) ++pause_errors;
        while (spins[5] == a) svcSleepThread(100000);
    }
    check(pause_errors == 0, "a running thread is paused and goes on, 50 times", pause_errors, 0);
    // a more urgent thread gets the core of one that never lets go
    begin(6, urgent, 40, 1);
    svcSleepThread(2000000);
    check(!urgent_ran, "it waits for its event", urgent_ran, 0);
    svcSignalEvent(ping_w);
    finish(6);
    check(urgent_ran == 1, "a more urgent thread interrupts one that computes", 0, 0);
    // two equal ones share a core
    begin(7, count_only, 44, 1);
    for (u32 i = 0; i < 2000 && !spins[7]; ++i) svcSleepThread(1000000);
    const u64 before = spins[5];
    for (u32 i = 0; i < 2000 && spins[5] == before; ++i) svcSleepThread(1000000);
    check(spins[7] && spins[5] != before, "threads of one priority share a core", spins[7], spins[5]);
    stop_spinning = 1;
    finish(5);
    finish(7);
    // SetThreadCoreMask moves a running thread
    stop_spinning = 0;
    const Handle m = begin(8, spin, 44, 1);
    while (!spins[8]) svcSleepThread(1000000);
    u32 refused = 0;
    for (u32 i = 0; i < 500; ++i) { const u32 to = i & 1; if (svcSetThreadCoreMask(m, (s32)to, 1u << to)) ++refused; }
    check(svcSetThreadCoreMask(m, 2, 1u << 2) == 0 && refused == 0, "SetThreadCoreMask", refused, 0);
    const u64 moved = spins[8]; // (what it read before the move may still be stored after it)
    while (spins[8] < moved + 10) svcSleepThread(1000000);
    __atomic_store_n(&seen_cores, 0, __ATOMIC_SEQ_CST);
    const u64 since = spins[8];
    while (spins[8] < since + 100) svcSleepThread(1000000);
    check(seen_cores == 1u << 2, "the thread runs on its new core only", seen_cores, 4);
    { // no ideal core (-1), as it is (-3), the process's (-2)
        s32 ideal = 9; u64 mask = 0;
        u32 wrong = svcSetThreadCoreMask(m, -1, 3) != 0 || svcGetThreadCoreMask(&ideal, &mask, m) != 0 || ideal != -1 || mask != 3;
        wrong |= (svcSetThreadCoreMask(m, -3, 1) != 0 || svcGetThreadCoreMask(&ideal, &mask, m) != 0 || ideal != -1 || mask != 1) << 1;
        wrong |= (svcSetThreadCoreMask(m, 1, 6) != 0 || svcSetThreadCoreMask(m, -3, 2) != 0 || svcGetThreadCoreMask(&ideal, &mask, m) != 0 || ideal != 1 || mask != 2) << 2;
        wrong |= (svcSetThreadCoreMask(m, -3, 4) == 0 || svcSetThreadCoreMask(m, -1, 0) == 0 || svcSetThreadCoreMask(m, -4, 1) == 0) << 3;
        wrong |= (svcSetThreadCoreMask(m, -2, 0) != 0 || svcGetThreadCoreMask(&ideal, &mask, m) != 0 || ideal < 0 || mask != 1u << ideal) << 4;
        check(wrong == 0, "SetThreadCoreMask without an ideal core, as it is, and the process's", wrong, 0);
        const u64 at = spins[8];
        while (spins[8] < at + 10) svcSleepThread(1000000);
    }
    stop_spinning = 1;
    finish(8);

    // a short lock that is waited for without a call of the kernel, on one core
    begin(9, holder, 50, 1);
    begin(10, impatient, 40, 1);
    finish(9);
    finish(10);
    check(!stuck && short_errors == 0 && short_taken > 0, "a thread that asks for it is not switched out inside its short lock", stuck, short_taken);

    if (svcSetHeapSize(&heap, 0x200000)) svcBreak(0, 2, 0);
    on_all_cores(mappings);
    check(map_errors == 0, "300 mappings come and go while three cores write", map_errors, 0);

    u64 last = 0, back = 0;
    for (u32 i = 0; i < 1000; ++i) { u64 t; __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(t)); if (t < last) ++back; last = t; __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(t)); if (t < last) ++back; last = t; const u64 s = svcGetSystemTick(); if (s < last) ++back; last = s; }
    check(back == 0, "time does not go back", back, 0);

    put("NEXUS-GUEST-TEST passed="); put_dec(passed); put(" failed="); put_dec(failed);
    flush();
    svcExitProcess();
}
