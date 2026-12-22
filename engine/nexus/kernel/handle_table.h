// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS kernel (Stage 2): per-process handle table. Original NEXUS code.
//
// A handle is an opaque u32 the guest gets from the kernel and passes back. Guest code depends on
// three properties only: 0 is never a valid handle, the pseudo-handles 0xFFFF8000 (current thread) and
// 0xFFFF8001 (current process) are never returned, and a closed handle stops working. The bit layout
// below is NEXUS's own choice:
//   bits 14-0  slot index
//   bits 29-15 generation (1..0x7FFF, never 0, so no handle is 0)
//   bits 31-30 zero (so no handle collides with a pseudo-handle)
// The generation changes every time a slot is reused, so a stale handle is rejected instead of
// reaching the new object.
//
// Pseudo-handles are not resolved here: the SVC layer resolves them against the calling thread.
#pragma once
#include <mutex>
#include <vector>

#include "kernel/object.h"
#include "kernel/result.h"

namespace nexus::kernel {

using Handle = u32;
constexpr Handle kInvalidHandle = 0;
constexpr Handle kCurrentThreadPseudoHandle = 0xFFFF8000;
constexpr Handle kCurrentProcessPseudoHandle = 0xFFFF8001;

class HandleTable {
public:
    // Horizon processes declare their handle table size in their capabilities (at most 1024, per the
    // public documentation of the NPDM kernel capabilities; to be confirmed when NPDM parsing lands).
    static constexpr u32 kMaxCapacity = 1024;
    explicit HandleTable(u32 capacity = kMaxCapacity);

    // Adds a reference to obj and returns its new handle. OutOfHandles when full (see result.h for the
    // verification status of that code), InvalidHandle if obj is null.
    Result Add(ObjectPtr obj, Handle* out);
    // svcCloseHandle: drops the table's reference. InvalidHandle if h is not open.
    Result Close(Handle h);
    // The object behind h, or null if h is not open. Pseudo-handles return null.
    ObjectPtr Get(Handle h) const;
    // The object behind h if it has type T, otherwise null (callers return InvalidHandle).
    template <typename T>
    std::shared_ptr<T> GetAs(Handle h) const {
        ObjectPtr o = Get(h);
        if (!o || o->type() != T::kType) return nullptr;
        return std::static_pointer_cast<T>(o);
    }

    u32 capacity() const { return capacity_; }
    u32 count() const;
    u32 CountOf(ObjectType t) const; // open handles to objects of a type
    // Drops every handle (process exit).
    void Clear();

private:
    struct Slot {
        ObjectPtr obj;
        u16 generation = 0; // generation of the handle currently or last issued for this slot
    };
    bool Decode(Handle h, u32& index) const; // checks layout, range, generation and that the slot is open

    mutable std::mutex lock_;
    u32 capacity_;
    u32 count_ = 0;
    std::vector<Slot> slots_;
    std::vector<u32> free_; // free slot indices (stack: most recently freed first)
};

} // namespace nexus::kernel
