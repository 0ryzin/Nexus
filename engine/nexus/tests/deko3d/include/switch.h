// SPDX-License-Identifier: GPL-3.0-or-later
// What deko3d needs of libnx, for a host build of deko3d on NEXUS's GPU (tests/deko3d): libnx's own
// type headers (from a libnx checkout, ISC licence), and declarations of the few functions, which
// host_nv.cpp implements. Original NEXUS code.
#pragma once
#include <sys/lock.h> // newlib's lock types (this directory's)
#include <switch/types.h>
#include <switch/result.h>
#include <switch/nvidia/types.h>
#include <switch/nvidia/ioctl.h>

typedef _LOCK_T Mutex;
typedef struct { Handle revent, wevent; bool autoclear; } Event;
#ifdef __cplusplus
extern "C" {
#endif
void mutexLock(Mutex* m);
void mutexUnlock(Mutex* m);
u64 armGetSystemTick(void);
u64 armTicksToNs(u64 t);
void armDCacheFlush(void* p, size_t n);
void NX_NORETURN diagAbortWithResult(Result r);
typedef struct { int unused; } ErrorApplicationConfig;
static inline void errorApplicationCreate(ErrorApplicationConfig* c, const char* a, const char* b) { (void)c; (void)a; (void)b; }
static inline void errorApplicationSetNumber(ErrorApplicationConfig* c, u32 n) { (void)c; (void)n; }
static inline void errorApplicationShow(ErrorApplicationConfig* c) { (void)c; }
#ifdef __cplusplus
}
extern "C" {
#endif
// (these pull in only types.h and ioctl.h)
#include <switch/nvidia/fence.h>
#include <switch/nvidia/map.h>
#include <switch/nvidia/address_space.h>
#include <switch/nvidia/channel.h>
#include <switch/nvidia/gpu.h>
Result nvInitialize(void);
void nvExit(void);
typedef struct NWindow NWindow;
#ifdef __cplusplus
}
#endif

// switch/nvidia/gpu_channel.h includes the kernel event header, which needs the whole kernel API;
// the same structure with the Event above:
#define GPFIFO_QUEUE_SIZE 0x800
#define GPFIFO_ENTRY_NOT_MAIN BIT(9)
#define GPFIFO_ENTRY_NO_PREFETCH BIT(31)
typedef struct NvGpuChannel {
    void* host; // the NEXUS channel
    NvFence fence;
    u32 fence_incr;
    nvioctl_gpfifo_entry entries[GPFIFO_QUEUE_SIZE];
    u32 num_entries;
} NvGpuChannel;
#ifdef __cplusplus
extern "C" {
#endif
Result nvGpuChannelCreate(NvGpuChannel* c, NvAddressSpace* as, NvChannelPriority prio);
void nvGpuChannelClose(NvGpuChannel* c);
Result nvGpuChannelZcullBind(NvGpuChannel* c, iova_t iova);
Result nvGpuChannelAppendEntry(NvGpuChannel* c, iova_t start, size_t num_cmds, u32 flags, u32 flush_threshold);
Result nvGpuChannelKickoff(NvGpuChannel* c);
Result nvGpuChannelGetErrorNotification(NvGpuChannel* c, NvNotification* notif);
Result nvGpuChannelGetErrorInfo(NvGpuChannel* c, NvError* error);
static inline u32 nvGpuChannelGetSyncpointId(NvGpuChannel* c) { return c->fence.id; }
static inline void nvGpuChannelGetFence(NvGpuChannel* c, NvFence* out) { out->id = c->fence.id; out->value = c->fence.value + c->fence_incr; }
static inline void nvGpuChannelIncrFence(NvGpuChannel* c) { ++c->fence_incr; }
#ifdef __cplusplus
}
#endif
