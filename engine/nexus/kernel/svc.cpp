// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS kernel (Stage 2): SVC dispatch. Original NEXUS code.
#include "kernel/svc.h"

#include <utility>

namespace nexus::kernel {

namespace {
// SVC numbers and names from the SVC table at https://switchbrew.org/wiki/SVC (read 2026-12-09).
// Several numbers were renamed across firmware versions; the newest name is used. Unassigned: "".
const char* const kNames[SvcTable::kCount] = {
    "", "SetHeapSize", "SetMemoryPermission", "SetMemoryAttribute", "MapMemory", "UnmapMemory",
    "QueryMemory", "ExitProcess", "CreateThread", "StartThread", "ExitThread", "SleepThread",
    "GetThreadPriority", "SetThreadPriority", "GetThreadCoreMask", "SetThreadCoreMask",
    "GetCurrentProcessorNumber", "SignalEvent", "ClearEvent", "MapSharedMemory", "UnmapSharedMemory",
    "CreateTransferMemory", "CloseHandle", "ResetSignal", "WaitSynchronization", "CancelSynchronization",
    "ArbitrateLock", "ArbitrateUnlock", "WaitProcessWideKeyAtomic", "SignalProcessWideKey",
    "GetSystemTick", "ConnectToNamedPort",
    // 0x20
    "SendSyncRequestLight", "SendSyncRequest", "SendSyncRequestWithUserBuffer",
    "SendAsyncRequestWithUserBuffer", "GetProcessId", "GetThreadId", "Break", "OutputDebugString",
    "ReturnFromException", "GetInfo", "FlushEntireDataCache", "FlushDataCache", "MapPhysicalMemory",
    "UnmapPhysicalMemory", "GetDebugFutureThreadInfo", "GetLastThreadInfo",
    "GetResourceLimitLimitValue", "GetResourceLimitCurrentValue", "SetThreadActivity",
    "GetThreadContext3", "WaitForAddress", "SignalToAddress", "SynchronizePreemptionState",
    "GetResourceLimitPeakValue", "", "CreateIoPool", "CreateIoRegion", "", "KernelDebug",
    "ChangeKernelTraceState", "", "",
    // 0x40
    "CreateSession", "AcceptSession", "ReplyAndReceiveLight", "ReplyAndReceive",
    "ReplyAndReceiveWithUserBuffer", "CreateEvent", "MapIoRegion", "UnmapIoRegion",
    "MapPhysicalMemoryUnsafe", "UnmapPhysicalMemoryUnsafe", "SetUnsafeLimit", "CreateCodeMemory",
    "ControlCodeMemory", "SleepSystem", "ReadWriteRegister", "SetProcessActivity",
    "CreateSharedMemory", "MapTransferMemory", "UnmapTransferMemory", "CreateInterruptEvent",
    "QueryPhysicalAddress", "QueryMemoryMapping", "CreateDeviceAddressSpace",
    "AttachDeviceAddressSpace", "DetachDeviceAddressSpace", "MapDeviceAddressSpaceByForce",
    "MapDeviceAddressSpaceAligned", "MapDeviceAddressSpace", "UnmapDeviceAddressSpace",
    "InvalidateProcessDataCache", "StoreProcessDataCache", "FlushProcessDataCache",
    // 0x60
    "DebugActiveProcess", "BreakDebugProcess", "TerminateDebugProcess", "GetDebugEvent",
    "ContinueDebugEvent", "GetProcessList", "GetThreadList", "GetDebugThreadContext",
    "SetDebugThreadContext", "QueryDebugProcessMemory", "ReadDebugProcessMemory",
    "WriteDebugProcessMemory", "SetHardwareBreakPoint", "GetDebugThreadParam", "", "GetSystemInfo",
    "CreatePort", "ManageNamedPort", "ConnectToPort", "SetProcessMemoryPermission", "MapProcessMemory",
    "UnmapProcessMemory", "QueryProcessMemory", "MapProcessCodeMemory", "UnmapProcessCodeMemory",
    "CreateProcess", "StartProcess", "TerminateProcess", "GetProcessInfo", "CreateResourceLimit",
    "SetResourceLimitLimitValue", "CallSecureMonitor",
};
} // namespace

const char* SvcName(u32 id) { return id == 0x80 ? "SetGpuMemoryAttribute" : id < SvcTable::kCount && kNames[id] ? kNames[id] : ""; }

void SvcTable::Register(u32 id, SvcHandler h) {
    if (id < kCount) handlers_[id] = std::move(h);
}

SvcStatus SvcTable::Dispatch(SvcCall& call) const {
    if (!IsRegistered(call.id())) return SvcStatus::NotImplemented;
    return handlers_[call.id()](call);
}

} // namespace nexus::kernel
