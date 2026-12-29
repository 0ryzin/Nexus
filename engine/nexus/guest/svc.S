// SPDX-License-Identifier: GPL-3.0-or-later
// SVC wrappers for the NEXUS guest test runtime (Horizon 64-bit SVC register convention, as listed
// on https://switchbrew.org/wiki/SVC). Output pointers are saved on the stack around the SVC.
    .text
.macro SVC_PLAIN name, id
    .global \name
    .type \name, %function
\name:
    svc     \id
    ret
.endm
// one output in W1/X1 through the pointer passed in X0
.macro SVC_OUT1 name, id, store
    .global \name
    .type \name, %function
\name:
    str     x0, [sp, #-16]!
    svc     \id
    ldr     x2, [sp], #16
    \store  [x2]
    ret
.endm

SVC_OUT1  svcSetHeapSize, 0x01, "str x1,"
SVC_PLAIN svcSetMemoryPermission, 0x02
SVC_PLAIN svcMapMemory, 0x04
SVC_PLAIN svcUnmapMemory, 0x05
    .global svcQueryMemory          // (MemoryInfo*, u32* page_info, u64 addr)
svcQueryMemory:
    str     x1, [sp, #-16]!
    svc     0x06
    ldr     x2, [sp], #16
    str     w1, [x2]
    ret
SVC_PLAIN svcExitProcess, 0x07
SVC_PLAIN svcSetGpuMemoryAttribute, 0x80
SVC_OUT1  svcCreateThread, 0x08, "str w1,"
SVC_PLAIN svcStartThread, 0x09
SVC_PLAIN svcExitThread, 0x0A
SVC_PLAIN svcSleepThread, 0x0B
SVC_OUT1  svcGetThreadPriority, 0x0C, "str w1,"
SVC_PLAIN svcSetThreadPriority, 0x0D
SVC_PLAIN svcGetCurrentProcessorNumber, 0x10
SVC_PLAIN svcSignalEvent, 0x11
SVC_PLAIN svcClearEvent, 0x12
SVC_PLAIN svcMapSharedMemory, 0x13
SVC_PLAIN svcUnmapSharedMemory, 0x14
SVC_OUT1  svcCreateTransferMemory, 0x15, "str w1,"
SVC_PLAIN svcCloseHandle, 0x16
SVC_PLAIN svcResetSignal, 0x17
SVC_OUT1  svcWaitSynchronization, 0x18, "str w1,"
SVC_PLAIN svcCancelSynchronization, 0x19
SVC_PLAIN svcArbitrateLock, 0x1A
SVC_PLAIN svcArbitrateUnlock, 0x1B
SVC_PLAIN svcWaitProcessWideKeyAtomic, 0x1C
SVC_PLAIN svcSignalProcessWideKey, 0x1D
SVC_PLAIN svcGetSystemTick, 0x1E
SVC_OUT1  svcConnectToNamedPort, 0x1F, "str w1,"
SVC_PLAIN svcSendSyncRequest, 0x21
SVC_OUT1  svcGetThreadId, 0x25, "str x1,"
SVC_PLAIN svcBreak, 0x26
SVC_PLAIN svcOutputDebugString, 0x27
SVC_OUT1  svcGetInfo, 0x29, "str x1,"
SVC_PLAIN svcWaitForAddress, 0x34
SVC_PLAIN svcSignalToAddress, 0x35
SVC_PLAIN svcSetMemoryAttribute, 0x03
SVC_PLAIN svcSendSyncRequestWithUserBuffer, 0x22
SVC_PLAIN svcMapPhysicalMemory, 0x2C
SVC_PLAIN svcUnmapPhysicalMemory, 0x2D
SVC_PLAIN svcSetThreadActivity, 0x32
SVC_PLAIN svcSetThreadCoreMask, 0x0F
SVC_PLAIN svcGetThreadContext3, 0x33
SVC_PLAIN svcMapTransferMemory, 0x51
SVC_OUT1  svcCreateCodeMemory, 0x4B, "str w1,"
SVC_PLAIN svcControlCodeMemory, 0x4C
SVC_PLAIN svcUnmapTransferMemory, 0x52
SVC_PLAIN svcSynchronizePreemptionState, 0x36
SVC_OUT1  svcGetResourceLimitLimitValue, 0x30, "str x1,"
SVC_OUT1  svcGetResourceLimitCurrentValue, 0x31, "str x1,"
    .global svcGetThreadCoreMask    // (s32* core, u64* mask, Handle)
svcGetThreadCoreMask:
    stp     x0, x1, [sp, #-16]!
    svc     #0x0E
    ldp     x3, x4, [sp], #16
    str     w1, [x3]
    str     x2, [x4]
    ret
    .global svcCreateEvent          // (u32* writable, u32* readable)
svcCreateEvent:
    stp     x0, x1, [sp, #-16]!
    svc     0x45
    ldp     x3, x4, [sp], #16
    str     w1, [x3]
    str     w2, [x4]
    ret
