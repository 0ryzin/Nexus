// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS kernel (Stage 2): kernel objects. Original NEXUS code.
//
// Every guest-visible kernel resource (process, thread, event, session, shared memory...) is a
// KObject owned by shared_ptr: handle tables, wait lists and other objects hold references, and the
// object is destroyed when the last one goes. Objects never hold host pointers into guest memory.
// See docs/stage2/KERNEL.md.
#pragma once
#include <memory>
#include <vector>

#include "common/types.h"

namespace nexus::kernel {

enum class ObjectType : u8 {
    Process,
    Thread,
    ReadableEvent,
    WritableEvent,
    ServerPort,
    ClientPort,
    ServerSession,
    ClientSession,
    LightServerSession,
    LightClientSession,
    SharedMemory,
    TransferMemory,
    CodeMemory,
    DeviceAddressSpace,
    ResourceLimit,
    InterruptEvent,
    Debug,
    IoPool,
    IoRegion,
};

const char* ObjectTypeName(ObjectType t);

class KObject : public std::enable_shared_from_this<KObject> {
public:
    virtual ~KObject() = default;
    virtual ObjectType type() const = 0;
};
using ObjectPtr = std::shared_ptr<KObject>;

class Thread;

// An object a thread can wait on with svcWaitSynchronization / svcReplyAndReceive (process, thread,
// readable event, ports, sessions, interrupt event, debug). Signal state and the waiter list are
// changed only with the scheduler lock held (see scheduler.h); the object only answers whether it is
// signaled and tells the scheduler when that may have changed.
class SyncObject : public KObject {
public:
    // Whether a wait on this object would complete now.
    virtual bool IsSignaled() const = 0;

    // Waiters, maintained by the scheduler. Weak: a waiting thread is kept alive by its process.
    std::vector<std::weak_ptr<Thread>> waiters;
};

} // namespace nexus::kernel
