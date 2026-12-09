// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS kernel (Stage 2): guest processes (interface). Original NEXUS code.
//
// A process owns one guest address space (mem::AddressSpace, the same object the CPU reads and
// writes through GuestMemory), one handle table, its threads, and the limits its NPDM grants it.
// Nothing about a process is invented: layout and capabilities come from the loader reading the
// game's own NPDM/NSO metadata, which is not implemented yet.
//
// Status: interface and data layout only.
#pragma once
#include <bitset>
#include <memory>
#include <vector>

#include "kernel/handle_table.h"
#include "kernel/thread.h"
#include "memory/address_space.h"

namespace nexus::kernel {

enum class ProcessState : u8 { Created, Running, Exiting, Exited };

// What the process's NPDM kernel capabilities allow (filled by the loader).
struct Capabilities {
    u64 core_mask = 0;
    i32 highest_priority = 0;  // numerically lowest allowed
    i32 lowest_priority = 63;
    std::bitset<128> allowed_svcs; // an SVC outside this set is refused before dispatch
    u32 handle_table_size = HandleTable::kMaxCapacity;
};

// Address-space regions. Their sizes and bases depend on the address-space width (32, 36 or 39 bit)
// and ASLR flags in the NPDM; the loader computes them. Stored per process so svcGetInfo and
// svcQueryMemory answer from the same numbers the mapping code uses.
struct Region {
    u64 base = 0, size = 0;
};
struct Layout {
    unsigned address_bits = 39;
    Region code, alias, heap, stack, tls_io;
};

// Horizon memory states for svcQueryMemory are kept in AddressSpace's per-page tag, so one map
// carries both the host backing and the guest-visible state. The numeric values follow the
// MemoryState documentation on switchbrew and are added together with the memory SVCs.

class Process final : public SyncObject {
public:
    static constexpr ObjectType kType = ObjectType::Process;
    ObjectType type() const override { return kType; }
    // Waiters are woken when the process changes state (documented for svcWaitSynchronization).
    bool IsSignaled() const override { return state_changed; }

    u64 process_id = 0;
    u64 program_id = 0;
    ProcessState state = ProcessState::Created;
    bool state_changed = false;
    Capabilities caps;
    Layout layout;
    std::shared_ptr<mem::AddressSpace> memory;
    HandleTable handles;
    std::vector<std::shared_ptr<Thread>> threads;
};

} // namespace nexus::kernel
