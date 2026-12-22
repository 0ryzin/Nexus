// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS kernel (Stage 2): per-process handle table. Original NEXUS code.
#include "kernel/handle_table.h"

namespace nexus::kernel {

namespace {
constexpr u32 kIndexBits = 15;
constexpr u32 kIndexMask = (1u << kIndexBits) - 1;
constexpr u32 kGenMask = 0x7FFF;
} // namespace

const char* ObjectTypeName(ObjectType t) {
    switch (t) {
    case ObjectType::Process: return "Process";
    case ObjectType::Thread: return "Thread";
    case ObjectType::ReadableEvent: return "ReadableEvent";
    case ObjectType::WritableEvent: return "WritableEvent";
    case ObjectType::ServerPort: return "ServerPort";
    case ObjectType::ClientPort: return "ClientPort";
    case ObjectType::ServerSession: return "ServerSession";
    case ObjectType::ClientSession: return "ClientSession";
    case ObjectType::LightServerSession: return "LightServerSession";
    case ObjectType::LightClientSession: return "LightClientSession";
    case ObjectType::SharedMemory: return "SharedMemory";
    case ObjectType::TransferMemory: return "TransferMemory";
    case ObjectType::CodeMemory: return "CodeMemory";
    case ObjectType::DeviceAddressSpace: return "DeviceAddressSpace";
    case ObjectType::ResourceLimit: return "ResourceLimit";
    case ObjectType::InterruptEvent: return "InterruptEvent";
    case ObjectType::Debug: return "Debug";
    case ObjectType::IoPool: return "IoPool";
    case ObjectType::IoRegion: return "IoRegion";
    }
    return "?";
}

HandleTable::HandleTable(u32 capacity) : capacity_(capacity > kMaxCapacity ? kMaxCapacity : capacity) {
    slots_.resize(capacity_);
    free_.reserve(capacity_);
    for (u32 i = capacity_; i-- > 0;) free_.push_back(i); // slot 0 is handed out first
}

Result HandleTable::Add(ObjectPtr obj, Handle* out) {
    if (!obj) return result::InvalidHandle;
    std::lock_guard g(lock_);
    if (free_.empty()) return result::OutOfHandles;
    const u32 index = free_.back();
    free_.pop_back();
    Slot& s = slots_[index];
    s.generation = static_cast<u16>(s.generation % kGenMask + 1); // 1..0x7FFF, wraps without hitting 0
    s.obj = std::move(obj);
    ++count_;
    *out = (static_cast<u32>(s.generation) << kIndexBits) | index;
    return result::Success;
}

bool HandleTable::Decode(Handle h, u32& index) const {
    if (h >> 30) return false; // pseudo-handles and anything with the top bits set
    const u32 gen = (h >> kIndexBits) & kGenMask;
    index = h & kIndexMask;
    if (gen == 0 || index >= capacity_) return false;
    const Slot& s = slots_[index];
    return s.obj && s.generation == gen;
}

Result HandleTable::Close(Handle h) {
    ObjectPtr drop; // released outside the lock: a destructor may close further handles
    {
        std::lock_guard g(lock_);
        u32 index;
        if (!Decode(h, index)) return result::InvalidHandle;
        drop = std::move(slots_[index].obj);
        free_.push_back(index);
        --count_;
    }
    return result::Success;
}

ObjectPtr HandleTable::Get(Handle h) const {
    std::lock_guard g(lock_);
    u32 index;
    if (!Decode(h, index)) return nullptr;
    return slots_[index].obj;
}

u32 HandleTable::CountOf(ObjectType t) const {
    std::lock_guard<std::mutex> g(lock_);
    u32 n = 0;
    for (const Slot& s : slots_) n += s.obj && s.obj->type() == t;
    return n;
}

u32 HandleTable::count() const {
    std::lock_guard g(lock_);
    return count_;
}

void HandleTable::Clear() {
    std::vector<ObjectPtr> drop;
    {
        std::lock_guard g(lock_);
        free_.clear();
        for (u32 i = capacity_; i-- > 0;) {
            if (slots_[i].obj) drop.push_back(std::move(slots_[i].obj));
            free_.push_back(i);
        }
        count_ = 0;
    }
}

} // namespace nexus::kernel
