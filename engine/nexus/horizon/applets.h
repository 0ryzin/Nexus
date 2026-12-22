// SPDX-License-Identifier: GPL-3.0-or-later
// The storages am hands around (IStorage) and the library applets a game can open: the console's own
// screens (software keyboard, error message, player select, controller support, web pages, ...), which
// NEXUS answers itself. Original NEXUS code.
#pragma once
#include <memory>
#include <vector>

#include "horizon/services.h"
#include "horizon/table_service.h"
#include "kernel/event.h"

namespace nexus::horizon {

// A storage's bytes: its own, or a game's transfer memory.
class StorageData {
public:
    explicit StorageData(std::vector<u8> bytes) : bytes_(std::move(bytes)) {}
    StorageData(std::shared_ptr<kernel::TransferMemory> tm, u64 size) : memory_(std::move(tm)), size_(size) {}
    u64 size() const { return memory_ ? size_ : bytes_.size(); }
    bool Read(u64 off, void* dst, u64 n) const { return Copy(off, dst, n, false); }
    bool Write(u64 off, const void* src, u64 n) { return Copy(off, const_cast<void*>(src), n, true); }
    std::vector<u8> All() const { std::vector<u8> v(size()); if (!Read(0, v.data(), v.size())) v.clear(); return v; }
    const std::shared_ptr<kernel::TransferMemory>& memory() const { return memory_; }

private:
    bool Copy(u64 off, void* host, u64 n, bool write) const;
    mutable std::vector<u8> bytes_;
    std::shared_ptr<kernel::TransferMemory> memory_;
    u64 size_ = 0;
};

class StorageObject final : public TableService {
public:
    explicit StorageObject(std::shared_ptr<StorageData> d);
    const std::shared_ptr<StorageData> data;
};
inline std::shared_ptr<kernel::ServiceObject> MakeStorage(std::vector<u8> bytes) { return std::make_shared<StorageObject>(std::make_shared<StorageData>(std::move(bytes))); }
// The storage object a command was given (as a domain object or a session handle), or null.
std::shared_ptr<StorageObject> TakeStorage(CmifContext& c);

// CreateLibraryApplet: the applet's accessor (ILibraryAppletAccessor).
std::shared_ptr<kernel::ServiceObject> MakeLibraryApplet(u32 id, u32 mode, kernel::Kernel& k, std::shared_ptr<HostConfig> cfg);

} // namespace nexus::horizon
