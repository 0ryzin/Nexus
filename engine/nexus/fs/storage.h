// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS file-system storage layers: random-access byte sources (a host file, memory, a window of
// another storage, an AES-CTR-decrypting view) that the content formats (NCA, PFS0, HFS0, RomFS)
// are read through. Original NEXUS code. Nothing is read or decrypted ahead of a request.
#pragma once
#include <array>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "common/aes.h"
#include "common/types.h"

namespace nexus::fs {

class Storage {
public:
    virtual ~Storage() = default;
    virtual u64 Size() const = 0;
    // Reads n bytes at off; false if the range is outside the storage or the read failed.
    virtual bool Read(u64 off, void* dst, size_t n) const = 0;
    // Whether a read here takes no longer than the disk: nothing has to be unpacked first.
    virtual bool Ready(u64 off, size_t n) const { (void)off; (void)n; return true; }
    bool ReadAll(std::vector<u8>& out) const { out.resize(static_cast<size_t>(Size())); return out.empty() || Read(0, out.data(), out.size()); }
};
using StoragePtr = std::shared_ptr<const Storage>;

class MemoryStorage final : public Storage {
public:
    explicit MemoryStorage(std::vector<u8> d) : d_(std::move(d)) {}
    u64 Size() const override { return d_.size(); }
    bool Read(u64 off, void* dst, size_t n) const override;
private:
    std::vector<u8> d_;
};

class FileStorage final : public Storage {
public:
    static std::shared_ptr<FileStorage> Open(const std::string& path); // null if it cannot be opened
    ~FileStorage() override;
    u64 Size() const override { return size_; }
    bool Read(u64 off, void* dst, size_t n) const override;
private:
    std::FILE* f_ = nullptr;
    u64 size_ = 0;
    mutable std::mutex m_;
};

class SubStorage final : public Storage {
public:
    SubStorage(StoragePtr base, u64 off, u64 size) : base_(std::move(base)), off_(off), size_(size) {}
    u64 Size() const override { return size_; }
    bool Read(u64 off, void* dst, size_t n) const override {
        return off <= size_ && n <= size_ - off && base_->Read(off_ + off, dst, n);
    }
    bool Ready(u64 off, size_t n) const override { return base_->Ready(off_ + off, n); }
private:
    StoragePtr base_;
    u64 off_, size_;
};
// A window [off, off + size) of base, or null if it does not fit.
StoragePtr Sub(StoragePtr base, u64 off, u64 size);

// AES-128-CTR view of an encrypted NCA section: the counter for the byte at section offset o is
// upper_iv (8 bytes) || big-endian((base_offset + o) / 16), base_offset being the section's offset
// in the NCA.
class AesCtrStorage final : public Storage {
public:
    AesCtrStorage(StoragePtr base, const AesKey& key, const std::array<u8, 8>& upper_iv, u64 base_offset)
        : base_(std::move(base)), aes_(key), upper_(upper_iv), base_offset_(base_offset) {}
    u64 Size() const override { return base_->Size(); }
    bool Read(u64 off, void* dst, size_t n) const override;
    bool Ready(u64 off, size_t n) const override { return base_->Ready(off, n); }
private:
    StoragePtr base_;
    Aes128 aes_;
    std::array<u8, 8> upper_;
    u64 base_offset_;
};

} // namespace nexus::fs
