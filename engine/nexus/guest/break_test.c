// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS guest test of the report about a program that gives up: a condition that does not hold, told by nothing but svcBreak. The report
// must name the text of the condition and the calls before it (tools/run_break_test.py). Original NEXUS code.
#include "switch/sf/service.h"

Result svcOutputDebugString(const char* s, u64 n);
Result svcSetHeapSize(u64* out, u64 size);
void svcBreak(u32 reason, u64 address, u64 size);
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
int nx_main(Handle main_thread) {
    (void)main_thread;
    static const char condition[] = "index.valid && magic == expected";
    static const unsigned short wide[] = u"Failed to create the pool";
    const void* volatile kept[2] = { condition, wide };
    (void)kept;
    u64 heap = 0;
    svcSetHeapSize(&heap, 0x123000); // refused: not a multiple of 2 MiB
    u32 result = 0x1002; // 2002-0008
    svcBreak(0, (u64)&result, 4);
    return 0;
}
