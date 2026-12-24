// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS kernel (Stage 2): Horizon memory states, attributes and svcQueryMemory's MemoryInfo.
// Original NEXUS code. Values from https://switchbrew.org/wiki/SVC (MemoryInfo, MemoryType,
// MemoryState, MemoryAttribute, MemoryPermission tables; read 2026-12-09). The 4.0.0+ values are used.
//
// The kernel keeps each page's state and attributes in the AddressSpace page tag, so svcQueryMemory
// answers from the same map the CPU uses:
//   tag bits 26-0  MemoryState (bits 7-0 are the MemoryType; bits 26-8 the documented flags)
//   tag bit  27    MemoryAttribute bit 4 (PermissionLocked)
//   tag bits 31-28 MemoryAttribute bits 3-0 (Locked, IpcLocked, DeviceShared, Uncached)
#pragma once
#include "common/types.h"

namespace nexus::kernel::memstate {

constexpr u32 Free = 0x00000000;
constexpr u32 Io = 0x00002001;
constexpr u32 Static = 0x00042002;
constexpr u32 Code = 0x00DC7E03;
constexpr u32 CodeData = 0x03FEBD04;
constexpr u32 Normal = 0x037EBD05;
constexpr u32 Shared = 0x00402006;
constexpr u32 Alias = 0x00482907;
constexpr u32 AliasCode = 0x00DD7E08;
constexpr u32 AliasCodeData = 0x03FFBD09;
constexpr u32 Ipc = 0x005C3C0A;
constexpr u32 Stack = 0x005C3C0B;
constexpr u32 ThreadLocal = 0x0040200C;
constexpr u32 Transfered = 0x015C3C0D;
constexpr u32 SharedTransfered = 0x005C380E;
constexpr u32 SharedCode = 0x0040380F;
constexpr u32 Inaccessible = 0x00000010;
constexpr u32 GeneratedCode = 0x04402214;
constexpr u32 CodeOut = 0x04402015;

// MemoryState flag bits
constexpr u32 FlagCanReprotect = 1u << 8;
constexpr u32 FlagCanAlias = 1u << 15;
constexpr u32 FlagCanTransfer = 1u << 17;
constexpr u32 FlagCanChangeAttribute = 1u << 24;
constexpr u32 FlagCanCodeMemory = 1u << 25;

// MemoryAttribute bits
constexpr u32 AttrLocked = 1u << 0;
constexpr u32 AttrIpcLocked = 1u << 1; // (never set here: its place in the tag has the next one)
constexpr u32 AttrGpuAccessible = 1u << 5; // (Switch 2, svc 0x80)
constexpr u32 AttrDeviceShared = 1u << 2;
constexpr u32 AttrUncached = 1u << 3;
constexpr u32 AttrPermissionLocked = 1u << 4;

// MemoryPermission bits (guest encoding: R 1, W 2, X 4; the same as mem::Perm)
constexpr u32 PermDontCare = 1u << 28;

constexpr u32 TagOf(u32 state, u32 attr) { return (state & 0x07FFFFFF) | ((attr & 0x10) << 23) | ((attr & 0xD) << 28) | ((attr & 0x20) << 24); }
constexpr u32 StateOf(u32 tag) { return tag & 0x07FFFFFF; }
constexpr u32 AttrOf(u32 tag) { return (tag >> 28 & 0xD) | ((tag >> 23) & 0x10) | ((tag >> 24) & 0x20); }

// arch::MemoryInfo as svcQueryMemory writes it (0x28 bytes).
struct MemoryInfo {
    u64 base_address;
    u64 size;
    u32 type;       // MemoryState bits 7-0
    u32 attribute;
    u32 permission;
    u32 ipc_ref_count;
    u32 device_ref_count;
    u32 padding;
};
static_assert(sizeof(MemoryInfo) == 0x28);

} // namespace nexus::kernel::memstate
