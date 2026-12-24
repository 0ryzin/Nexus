// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS kernel (Stage 2): guest processes. Original NEXUS code.
//
// A process owns one guest address space (mem::AddressSpace, the same object the CPU reads and
// writes through GuestMemory), one handle table, its threads, and the limits its metadata grants
// it. Layout and capabilities come from the loader (NPDM for titles; documented defaults for NRO).
#pragma once
#include <bitset>
#include <memory>
#include <string>
#include <vector>

#include "kernel/handle_table.h"
#include "kernel/thread.h"
#include "memory/address_space.h"

namespace nexus::kernel {

enum class ProcessState : u8 { Created, Running, Exited };

struct Capabilities {
    u64 core_mask = 0xF;
    i32 highest_priority = 0;  // numerically lowest allowed
    i32 lowest_priority = 63;
    std::bitset<128> allowed_svcs; // an SVC outside this set is refused before dispatch
    u32 handle_table_size = HandleTable::kMaxCapacity;
    i32 default_core = 0;          // svcCreateThread core -2
};

struct Region {
    u64 base = 0, size = 0;
    bool Contains(u64 addr, u64 len) const { return addr >= base && len <= size && addr - base <= size - len; }
};
struct Layout {
    unsigned address_bits = 39;
    Region code, alias, heap, stack, tls;
};

class Process final : public SyncObject {
public:
    static constexpr ObjectType kType = ObjectType::Process;
    explicit Process(u32 handle_capacity = HandleTable::kMaxCapacity) : handles(handle_capacity) {}
    ObjectType type() const override { return kType; }
    // Waiters are woken when the process changes state (documented for svcWaitSynchronization).
    bool IsSignaled() const override { return state_changed; }

    std::string name;
    u64 process_id = 0;
    u64 program_id = 0;
    ProcessState state = ProcessState::Created;
    bool state_changed = false;
    // A program for the Switch 2: its threads have the newer processor's instructions and see a counter of 31.25 MHz, and
    // svcGetInfo has the types that console added.
    bool switch2 = false;
    u64 CounterHz() const { return switch2 ? 31'250'000 : 19'200'000; }
    // The kernel counts in the Switch's 19.2 MHz ticks; what the program is shown (31.25 / 19.2 = 625 / 384)
    u64 GuestTicks(u64 t) const { return switch2 ? t / 384 * 625 + t % 384 * 625 / 384 : t; }
    bool homebrew = false; // started without a game's metadata (NRO, single NSO)
    bool exit_requested = false; // set by a service (am's Exit): the process ends when the command returns
    Capabilities caps;
    Layout layout;
    std::shared_ptr<mem::AddressSpace> memory;
    HandleTable handles;
    std::vector<std::shared_ptr<Thread>> threads;

    u64 heap_size = 0;
    u64 used_memory = 0;    // bytes mapped for the process by the kernel (aliases not counted)
    u64 system_resource = 0; // bytes the program may map with svcMapPhysicalMemory (its NPDM), and has mapped
    u64 system_resource_used = 0;
    u64 total_memory = 0;   // svcGetInfo TotalMemorySize
    u64 tls_next = 0;       // next free TLS slot address in the tls region
    std::vector<u64> tls_free;
    u64 exception_context = 0; // GetInfo UserExceptionContextAddress (made when it is asked for)
    u64 entry = 0;             // where the main thread began; bit 0: Thumb
    std::weak_ptr<Thread> exception_thread; // in the program's exception handler until svcReturnFromException
    std::string exception;     // the fault that it was entered for, for the report if the program ends then
};

} // namespace nexus::kernel
