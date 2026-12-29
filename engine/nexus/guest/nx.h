// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS guest test runtime: SVC prototypes and a tiny freestanding support library.
#pragma once
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;
typedef int s32;
typedef long long s64;
typedef u32 Handle;
typedef u32 Result;
typedef __SIZE_TYPE__ size_t;
typedef __UINTPTR_TYPE__ uptr;
#define U64(p) ((u64)(uptr)(p)) // pointer -> u64 on both 32- and 64-bit guests

typedef struct {
    u64 addr, size;
    u32 type, attr, perm, ipc_refcount, device_refcount, padding;
} MemoryInfo;

Result svcSetHeapSize(u64* out_addr, u64 size);
Result svcSetMemoryPermission(u64 addr, u64 size, u32 perm);
Result svcMapMemory(u64 dst, u64 src, u64 size);
Result svcUnmapMemory(u64 dst, u64 src, u64 size);
Result svcQueryMemory(MemoryInfo* info, u32* page_info, u64 addr);
void svcExitProcess(void);
Result svcCreateThread(Handle* out, void (*entry)(void*), void* arg, void* stack_top, s32 prio, s32 core);
Result svcStartThread(Handle h);
void svcExitThread(void);
void svcSleepThread(s64 ns);
Result svcGetThreadPriority(s32* out, Handle h);
Result svcSetThreadPriority(Handle h, s32 prio);
s32 svcGetCurrentProcessorNumber(void);
Result svcSignalEvent(Handle h);
Result svcMapSharedMemory(Handle h, uptr addr, uptr size, u32 perm);
Result svcUnmapSharedMemory(Handle h, uptr addr, uptr size);
Result svcCreateTransferMemory(Handle* out, uptr addr, uptr size, u32 perm);
Result svcClearEvent(Handle h);
Result svcCloseHandle(Handle h);
Result svcResetSignal(Handle h);
Result svcWaitSynchronization(s32* index, const Handle* handles, s32 count, s64 timeout);
Result svcCancelSynchronization(Handle h);
Result svcArbitrateLock(Handle owner, u32* addr, u32 tag);
Result svcArbitrateUnlock(u32* addr);
Result svcWaitProcessWideKeyAtomic(u32* mutex, u32* key, u32 tag, s64 timeout);
void svcSignalProcessWideKey(u32* key, s32 count);
u64 svcGetSystemTick(void);
Result svcConnectToNamedPort(Handle* out, const char* name);
Result svcSendSyncRequest(Handle h);
Result svcGetThreadId(u64* out, Handle h);
Result svcBreak(u32 reason, u64 a, u64 b);
Result svcOutputDebugString(const char* s, u64 n);
Result svcGetInfo(u64* out, u32 type, Handle h, u64 sub);
Result svcWaitForAddress(u32* addr, u32 type, s32 value, s64 timeout);
Result svcSignalToAddress(u32* addr, u32 type, s32 value, s32 count);
Result svcCreateEvent(Handle* writable, Handle* readable);
Result svcSetMemoryAttribute(uptr addr, uptr size, u32 mask, u32 value);
Result svcSetGpuMemoryAttribute(u64 addr, u64 size, u32 mask, u32 value); // (Switch 2)
Result svcMapPhysicalMemory(uptr addr, uptr size);
Result svcUnmapPhysicalMemory(uptr addr, uptr size);
Result svcGetResourceLimitLimitValue(u64* out, Handle limit, u32 which);
Result svcGetResourceLimitCurrentValue(u64* out, Handle limit, u32 which);
Result svcSetThreadCoreMask(Handle h, s32 core, u64 mask); // (AArch64 programs only)
Result svcGetThreadCoreMask(s32* core, u64* mask, Handle h); // (the same)
Result svcSetThreadActivity(Handle h, u32 paused);
Result svcGetThreadContext3(void* context, Handle h); // 0x320 bytes
Result svcCreateCodeMemory(Handle* out, uptr addr, uptr size);
Result svcControlCodeMemory(Handle h, u32 op, uptr addr, uptr size, u32 perm);
Result svcMapTransferMemory(Handle h, uptr addr, uptr size, u32 perm);
Result svcSynchronizePreemptionState(void);
Result svcUnmapTransferMemory(Handle h, uptr addr, uptr size);
Result svcSendSyncRequestWithUserBuffer(void* buffer, uptr size, Handle session);

#define CUR_PROCESS 0xFFFF8001u
#define CUR_THREAD 0xFFFF8000u

#if defined(__aarch64__)
static inline void* tls(void) { void* p; __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(p)); return p; }
static inline Handle self_handle(void) { u64 v; __asm__ volatile("mrs %0, tpidr_el0" : "=r"(v)); return (Handle)v; }
static inline void set_self_handle(Handle h) { __asm__ volatile("msr tpidr_el0, %0" ::"r"((u64)h)); }
#else // AArch32: TPIDRURO / TPIDRURW (CP15 c13)
static inline void* tls(void) { void* p; __asm__ volatile("mrc p15, 0, %0, c13, c0, 3" : "=r"(p)); return p; }
static inline Handle self_handle(void) { u32 v; __asm__ volatile("mrc p15, 0, %0, c13, c0, 2" : "=r"(v)); return v; }
static inline void set_self_handle(Handle h) { __asm__ volatile("mcr p15, 0, %0, c13, c0, 2" ::"r"(h)); }
#endif

void* memset(void* d, int c, size_t n);
void* memcpy(void* d, const void* s, size_t n);
size_t nx_strlen(const char* s);
