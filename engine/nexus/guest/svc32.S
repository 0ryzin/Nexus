// SPDX-License-Identifier: GPL-3.0-or-later
// SVC wrappers for the NEXUS guest test runtime, AArch32: the C prototypes of nx.h (AAPCS32: 64-bit
// arguments in an even register pair or 8-byte aligned on the stack) mapped onto Horizon's 32-bit
// SVC register convention ("Argument32" on https://switchbrew.org/wiki/SVC), which splits 64-bit
// values across two registers and moves some arguments. r4/r5 are saved where an SVC needs them.
    .syntax unified
    .arm
    .text
.macro FN name
    .global \name
    .type \name, %function
\name:
.endm
.macro SVC_PLAIN name, id
FN \name
    svc     \id
    bx      lr
.endm
// (T* out, x in r1) -> SVC with the input in R1, one 32-bit output in R1 stored through out
.macro SVC_OUT_R1 name, id
FN \name
    push    {r0, lr}
    svc     \id
    pop     {r2, lr}
    str     r1, [r2]
    bx      lr
.endm

FN svcSetHeapSize                   @ (u64* out, u64 size: r2:r3) -> R1 size; out R1 address
    push    {r4, lr}
    mov     r4, r0
    mov     r1, r2
    svc     0x01
    str     r1, [r4]
    mov     r2, #0
    str     r2, [r4, #4]
    pop     {r4, pc}
FN svcSetMemoryPermission           @ (u64 addr: r0:r1, u64 size: r2:r3, u32 perm: [sp])
    mov     r1, r2
    ldr     r2, [sp]
    svc     0x02
    bx      lr
FN svcMapMemory                     @ (u64 dst: r0:r1, u64 src: r2:r3, u64 size: [sp])
    mov     r1, r2
    ldr     r2, [sp]
    svc     0x04
    bx      lr
FN svcUnmapMemory
    mov     r1, r2
    ldr     r2, [sp]
    svc     0x05
    bx      lr
FN svcQueryMemory                   @ (MemoryInfo*, u32* page_info, u64 addr: r2:r3) -> R0 info, R2 addr; out R1
    push    {r1, lr}
    svc     0x06
    pop     {r2, lr}
    str     r1, [r2]
    bx      lr
SVC_PLAIN svcExitProcess, 0x07
FN svcCreateThread                  @ (Handle* out, entry, arg, stack_top, prio: [sp], core: [sp+4])
    push    {r4, r5, lr}            @ -> R1 entry, R2 arg, R3 stack, R0 priority, R4 core; out R1 handle
    mov     r5, r0
    ldr     r0, [sp, #12]
    ldr     r4, [sp, #16]
    svc     0x08
    str     r1, [r5]
    pop     {r4, r5, pc}
SVC_PLAIN svcStartThread, 0x09
SVC_PLAIN svcExitThread, 0x0A
SVC_PLAIN svcSleepThread, 0x0B      @ (s64 ns: r0:r1) -> R0, R1
SVC_OUT_R1 svcGetThreadPriority, 0x0C
SVC_PLAIN svcSetThreadPriority, 0x0D
SVC_PLAIN svcGetCurrentProcessorNumber, 0x10
SVC_PLAIN svcSignalEvent, 0x11
SVC_PLAIN svcClearEvent, 0x12
SVC_PLAIN svcMapSharedMemory, 0x13       @ (handle, addr, size, perm): R0-R3 as in AArch64
SVC_PLAIN svcUnmapSharedMemory, 0x14
SVC_OUT_R1 svcCreateTransferMemory, 0x15   @ (Handle*, addr, size, perm): R1-R3 as in AArch64, out R1
SVC_PLAIN svcCloseHandle, 0x16
SVC_PLAIN svcResetSignal, 0x17
FN svcWaitSynchronization           @ (s32* index, handles, count, s64 timeout: [sp]) -> R1, R2, R0+R3 timeout; out R1
    push    {r4, lr}
    mov     r4, r0
    ldr     r0, [sp, #8]
    ldr     r3, [sp, #12]
    svc     0x18
    str     r1, [r4]
    pop     {r4, pc}
SVC_PLAIN svcCancelSynchronization, 0x19
SVC_PLAIN svcArbitrateLock, 0x1A
SVC_PLAIN svcArbitrateUnlock, 0x1B
FN svcWaitProcessWideKeyAtomic      @ (mutex, key, tag, s64 timeout: [sp]) -> R0, R1, R2, R3+R4 timeout
    push    {r4, lr}
    ldr     r3, [sp, #8]
    ldr     r4, [sp, #12]
    svc     0x1C
    pop     {r4, pc}
SVC_PLAIN svcSignalProcessWideKey, 0x1D
SVC_PLAIN svcGetSystemTick, 0x1E    @ -> R0+R1 = the u64 return value
SVC_OUT_R1 svcConnectToNamedPort, 0x1F
SVC_PLAIN svcSendSyncRequest, 0x21
FN svcGetThreadId                   @ (u64* out, Handle h) -> R1 handle; out R1+R2
    push    {r0, lr}
    svc     0x25
    pop     {r3, lr}
    str     r1, [r3]
    str     r2, [r3, #4]
    bx      lr
FN svcBreak                         @ (u32 reason, u64 a: r2:r3, u64 b: [sp]) -> R0, R1, R2
    mov     r1, r2
    ldr     r2, [sp]
    svc     0x26
    bx      lr
FN svcOutputDebugString             @ (const char*, u64 n: r2:r3) -> R0, R1
    mov     r1, r2
    svc     0x27
    bx      lr
FN svcGetInfo                       @ (u64* out, type, handle, u64 sub: [sp]) -> R1, R2, R0+R3 sub; out R1+R2
    push    {r4, lr}
    mov     r4, r0
    ldr     r0, [sp, #8]
    ldr     r3, [sp, #12]
    svc     0x29
    str     r1, [r4]
    str     r2, [r4, #4]
    pop     {r4, pc}
FN svcWaitForAddress                @ (addr, type, value, s64 timeout: [sp]) -> R0, R1, R2, R3+R4 timeout
    push    {r4, lr}
    ldr     r3, [sp, #8]
    ldr     r4, [sp, #12]
    svc     0x34
    pop     {r4, pc}
SVC_PLAIN svcSignalToAddress, 0x35
FN svcCreateEvent                   @ (Handle* writable, Handle* readable) -> out R1, R2
    push    {r0, r1}
    svc     0x45
    pop     {r3, r12}
    str     r1, [r3]
    str     r2, [r12]
    bx      lr
SVC_PLAIN svcSetMemoryAttribute, 0x03
SVC_PLAIN svcSendSyncRequestWithUserBuffer, 0x22
SVC_PLAIN svcMapPhysicalMemory, 0x2C
SVC_PLAIN svcUnmapPhysicalMemory, 0x2D
SVC_PLAIN svcSetThreadActivity, 0x32
SVC_PLAIN svcGetThreadContext3, 0x33
SVC_PLAIN svcMapTransferMemory, 0x51
SVC_OUT_R1 svcCreateCodeMemory, 0x4B
FN svcControlCodeMemory              @ (handle, operation, addr, size, perm: [sp]) -> R2+R3 addr, R4+R5 size, R6 perm
    push    {r4, r5, r6, lr}
    mov     r4, r3
    mov     r3, #0
    mov     r5, #0
    ldr     r6, [sp, #16]
    svc     0x4C
    pop     {r4, r5, r6, pc}
SVC_PLAIN svcUnmapTransferMemory, 0x52
.macro SVC_OUT64 name, id               @ (u64* out, R1, R2) -> out R1+R2
FN \name
    push    {r0, lr}
    svc     \id
    pop     {r3, lr}
    str     r1, [r3]
    str     r2, [r3, #4]
    bx      lr
.endm
SVC_OUT64 svcGetResourceLimitLimitValue, 0x30
SVC_OUT64 svcGetResourceLimitCurrentValue, 0x31
