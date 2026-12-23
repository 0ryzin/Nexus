// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS kernel (Stage 2): events. Original NEXUS code.
//
// svcCreateEvent returns two handles to one event: the writable side (SignalEvent, ClearEvent) and
// the readable side (waited on; ClearEvent, ResetSignal). Signaling stays set until cleared.
#pragma once
#include <memory>

#include "kernel/object.h"
#include "memory/address_space.h"

namespace nexus::kernel {

class ReadableEvent final : public SyncObject {
public:
    static constexpr ObjectType kType = ObjectType::ReadableEvent;
    ObjectType type() const override { return kType; }
    bool IsSignaled() const override { return signaled; }
    bool signaled = false;
};

class WritableEvent final : public KObject {
public:
    static constexpr ObjectType kType = ObjectType::WritableEvent;
    ObjectType type() const override { return kType; }
    std::shared_ptr<ReadableEvent> readable;
};

// Memory a host service shares with processes (svcMapSharedMemory). The service writes into
// `block`; every process mapping it sees the same bytes.
class SharedMemory final : public KObject {
public:
    static constexpr ObjectType kType = ObjectType::SharedMemory;
    ObjectType type() const override { return kType; }
    mem::BlockPtr block;
    u8 user_perm = mem::PermR; // the most a process may map it with
};

// svcCreateTransferMemory: a range of the creating process's heap lent to another party (here a
// host service; libnx's nvdrv Initialize sends one). While the object exists the source pages carry
// the Locked attribute and the permission given at creation (none or R); destroying the object (the
// last handle closed, including the copy a service holds) restores them to RW.
class Process;
class TransferMemory final : public KObject {
public:
    static constexpr ObjectType kType = ObjectType::TransferMemory;
    ObjectType type() const override { return kType; }
    ~TransferMemory() override;
    std::weak_ptr<Process> owner;
    u64 address = 0, size = 0;
    u8 perm = 0;  // owner's access while lent
    u32 state = 0; // the source's MemoryState, restored with the attribute cleared
};

// svcCreateCodeMemory: a range of the creating process's memory (locked meanwhile) that it can map twice, once
// to write and once to execute; for programs that make code themselves.
class CodeMemory final : public KObject {
public:
    static constexpr ObjectType kType = ObjectType::CodeMemory;
    ObjectType type() const override { return kType; }
    ~CodeMemory() override;
    std::weak_ptr<Process> owner;
    u64 address = 0, size = 0;
    bool mapped[2] = {}; // the owner's view, the other one's
};

// What svcGetInfo's ResourceLimit handle names: the limits are the kernel's own (svc_impl.cpp).
class ResourceLimit final : public KObject {
public:
    static constexpr ObjectType kType = ObjectType::ResourceLimit;
    ObjectType type() const override { return kType; }
    std::weak_ptr<Process> process;
};

} // namespace nexus::kernel
