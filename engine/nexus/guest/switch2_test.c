// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS guest test of a program for the Switch 2 (its metadata has a program number that begins with 04): the instructions its
// processor adds, on several cores at once, its counter and what svcGetInfo tells it. The same program with a Switch number must
// find none of it. Its lines are checked by tools/run_guest_tests.py. Original NEXUS code; built for -mcpu=cortex-a78c.
#include "nx.h"

// ---------------- tiny runtime ----------------
void* memset(void* d, int c, size_t n) { u8* p = d; while (n--) *p++ = (u8)c; return d; }
void* memcpy(void* d, const void* s, size_t n) { u8* a = d; const u8* b = s; while (n--) *a++ = *b++; return d; }
size_t nx_strlen(const char* s) { size_t n = 0; while (s[n]) ++n; return n; }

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
static void check(int ok, const char* name, u64 a, u64 b) {
    if (ok) { ++passed; put("ok "); put(name); }
    else { ++failed; put("FAIL "); put(name); put(" "); put_hex(a); put(" "); put_hex(b); }
    flush();
}
#define CHECK(c, name, a, b) check((c), (name), (u64)(a), (u64)(b))

static volatile u32 undefined;
Result nx_exception(u32 kind, u64* r) { (void)kind; undefined = undefined + 1; r[11] += 4; return 0; }

static u64 counter __attribute__((aligned(16)));
static u64 pair[2] __attribute__((aligned(16)));
static u32 lock, plain, ready;
static u8 stacks[3][0x2000] __attribute__((aligned(16)));
enum { kRounds = 20000 };
static u32 own[3];
static u32 own_handle(void) { u8* t; __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(t)); return *(volatile u32*)(t + 0x110); }
static void worker(void* arg) {
    own[(u64)arg] = own_handle();
    __asm__ volatile("ldaddal %w0, wzr, [%1]" :: "r"(1), "r"(&ready) : "memory");
    while (*(volatile u32*)&ready < 3) svcSleepThread(0);
    for (u32 n = 0; n < kRounds; ++n) {
        __asm__ volatile("ldadd %0, xzr, [%1]" :: "r"(1ull), "r"(&counter) : "memory");
        for (;;) { // both halves in one step
            register u64 a __asm__("x4") = ((volatile u64*)pair)[0];
            register u64 b __asm__("x5") = ((volatile u64*)pair)[1];
            register u64 c __asm__("x6") = a + 1;
            register u64 d __asm__("x7") = b + 3;
            const u64 a0 = a, b0 = b;
            __asm__ volatile("caspal x4, x5, x6, x7, [%4]" : "+r"(a), "+r"(b) : "r"(c), "r"(d), "r"(pair) : "memory");
            if (a == a0 && b == b0) break;
        }
        u32 held;
        do { __asm__ volatile("swpa %w1, %w0, [%2]" : "=&r"(held) : "r"(1), "r"(&lock) : "memory"); } while (held);
        plain = plain + 1;
        __asm__ volatile("stlr wzr, [%0]" :: "r"(&lock) : "memory");
    }
    (void)arg;
    svcExitThread();
}
__attribute__((noinline, target("branch-protection=pac-ret"))) static u64 twice(u64 v) { return svcGetSystemTick() ? 2 * v : 0; } // (signs its return address)

int nx_main(Handle main_thread) {
    u64 v = 0, granule = 0;
    const Result kind = svcGetInfo(&granule, 33, CUR_PROCESS, 0);
    u64 hz;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    if (kind) { // as a program of the first Switch
        CHECK(kind == 0xF001 && svcGetInfo(&v, 29, CUR_PROCESS, 0) == 0xF001, "GetInfo has nothing of the Switch 2", kind, v);
        CHECK(hz == 19200000, "a counter of 19.2 MHz", hz, 0);
        __asm__ volatile("ldadd %0, xzr, [%1]\n udot v0.4s, v1.16b, v2.16b\n fadd v0.8h, v1.8h, v2.8h\n fadd h0, h1, h2" :: "r"(1ull), "r"(&counter) : "memory", "v0");
        CHECK(undefined == 4 && counter == 0, "the newer processor's instructions are undefined", undefined, counter);
        put("NEXUS-GUEST-TEST passed="); put_dec(passed); put(" failed="); put_dec(failed); flush();
        return 0;
    }
    u64 alias = 0, alias_size = 0, at = 0, size = 0, lent = 1, used = 1, total = 0;
    svcGetInfo(&alias, 2, CUR_PROCESS, 0);
    svcGetInfo(&alias_size, 3, CUR_PROCESS, 0);
    svcGetInfo(&total, 6, CUR_PROCESS, 0);
    CHECK(granule == 0x1000 && svcGetInfo(&at, 29, CUR_PROCESS, 0) == 0 && svcGetInfo(&size, 30, CUR_PROCESS, 0) == 0 && at >= alias && size && at + size <= alias + alias_size, "a region for the memory manager", at, size);
    CHECK(svcGetInfo(&lent, 31, CUR_PROCESS, 0) == 0 && svcGetInfo(&used, 32, CUR_PROCESS, 0) == 0 && !lent && !used, "no memory from elsewhere", lent, used);
    CHECK(total == 9809ull << 20, "the memory of a Switch 2", total, 0);
    const Result m = svcMapPhysicalMemory(at, 0x200000);
    if (!m) *(volatile u64*)(at + 0x1FFFF8) = 5;
    CHECK(m == 0 && *(volatile u64*)(at + 0x1FFFF8) == 5, "memory in that region", m, at);
    { // memory for the graphics chip (0x20), part of it uncached (8) as well
        MemoryInfo i, i2;
        u32 page;
        Result r = svcSetMemoryAttribute(at + 0x1000, 0x1000, 8, 8);
        r |= svcSetGpuMemoryAttribute(at, 0x4000, 0x20, 0x20);
        svcQueryMemory(&i, &page, at);
        svcQueryMemory(&i2, &page, at + 0x1000);
        CHECK(!r && i.attr == 0x20 && i2.attr == 0x28 && svcSetGpuMemoryAttribute(at, 0x4000, 0x21, 1) == 0xE801, "memory that the graphics chip may use", i.attr, i2.attr);
        r = svcSetGpuMemoryAttribute(at, 0x4000, 0x20, 0);
        svcQueryMemory(&i2, &page, at + 0x1000);
        CHECK(!r && i2.attr == 8 && svcSetMemoryAttribute(at + 0x1000, 0x1000, 8, 0) == 0, "and no longer", r, i2.attr);
    }

    u64 t0, t1;
    const u64 s0 = svcGetSystemTick();
    __asm__ volatile("isb\n mrs %0, cntpct_el0" : "=r"(t0));
    svcSleepThread(20000000);
    __asm__ volatile("isb\n mrs %0, cntpct_el0" : "=r"(t1));
    const u64 s1 = svcGetSystemTick();
    CHECK(hz == 31250000 && t1 - t0 >= 625000 && t1 - t0 < 62500000 && t0 >= s0 && s1 >= t1, "a counter of 31.25 MHz: 20 ms", t1 - t0, hz);

    Handle h[3] = {0, 0, 0};
    for (s32 k = 0; k < 3; ++k) if (svcCreateThread(&h[k], worker, (void*)(u64)k, stacks[k] + sizeof stacks[k], 44, k + 3) || svcStartThread(h[k])) svcBreak(0, 1, (u64)k);
    for (u32 k = 0; k < 3; ++k) { s32 index; svcWaitSynchronization(&index, &h[k], 1, -1); }
    CHECK(main_thread && own_handle() == main_thread && own[0] == h[0] && own[1] == h[1] && own[2] == h[2], "each thread's handle in its local region: the owner of the SDK's mutexes", own_handle(), own[0]);
    CHECK(counter == 3 * kRounds, "LDADD on three cores", counter, 3 * kRounds);
    CHECK(pair[0] == 3 * kRounds && pair[1] == 9 * kRounds, "CASP on three cores", pair[0], pair[1]);
    CHECK(plain == 3 * kRounds, "a lock made of SWPA and STLR", plain, 3 * kRounds);

    CHECK(twice(21) == 42, "a signed return address", 0, 0);
    u64 (*volatile call)(u64) = twice;
    u64 p = (u64)call, r = 0;
    __asm__ volatile("mov x9, #77\n pacia %0, x9\n mov x0, #4\n blraa %0, x9\n mov %1, x0" : "+r"(p), "=r"(r) :: "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "x30", "memory", "cc");
    CHECK(r == 8, "a call through a signed pointer", r, 0);

    static const u8 a8[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    u32 dot = 0;
    __asm__ volatile("ld1 {v1.16b}, [%1]\n movi v0.4s, #0\n udot v0.4s, v1.16b, v1.16b\n addv s0, v0.4s\n fmov %w0, s0" : "=r"(dot) : "r"(a8) : "v0", "v1");
    CHECK(dot == 1496, "UDOT: a sum of squares", dot, 0);
    u32 half = 0;
    __asm__ volatile("fmov v1.8h, #1.5\n fmov v2.8h, #2.0\n fmul v1.8h, v1.8h, v2.8h\n fcvtzs v1.8h, v1.8h\n addv h1, v1.8h\n fmov %w0, s1" : "=r"(half) :: "v1", "v2");
    CHECK(half == 24 && !undefined, "half precision, eight at a time", half, undefined);
    u64 heap = 0; // more than the first console's 4 GiB: what Ocarina of Time asks for
    const Result big = svcSetHeapSize(&heap, 0x1ACC00000ull);
    if (!big) { *(volatile u32*)heap = 1; *(volatile u32*)(heap + 0x1ACBFFFFCull) = 2; }
    CHECK(!big && *(volatile u32*)(heap + 0x1ACBFFFFCull) == 2, "a heap of 6.7 GiB", big, heap);
    svcSetHeapSize(&heap, 0);
    put("NEXUS-GUEST-TEST passed="); put_dec(passed); put(" failed="); put_dec(failed); flush();
    return 0;
}
