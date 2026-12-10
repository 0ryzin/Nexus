// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS file-system storage layers (see storage.h). Original NEXUS code.
#include "fs/storage.h"

#include <cstring>
#include <filesystem>

namespace nexus::fs {

bool MemoryStorage::Read(u64 off, void* dst, size_t n) const {
    if (off > d_.size() || n > d_.size() - off) return false;
    if (n) std::memcpy(dst, d_.data() + off, n);
    return true;
}

std::shared_ptr<FileStorage> FileStorage::Open(const std::string& path) {
#if defined(_WIN32)
    std::FILE* f = _wfopen(std::filesystem::path(path).c_str(), L"rb");
#else
    std::FILE* f = std::fopen(path.c_str(), "rb");
#endif
    if (!f) return nullptr;
    auto s = std::shared_ptr<FileStorage>(new FileStorage());
    s->f_ = f;
#if defined(_WIN32)
    _fseeki64(f, 0, SEEK_END);
    s->size_ = static_cast<u64>(_ftelli64(f));
#else
    fseeko(f, 0, SEEK_END);
    s->size_ = static_cast<u64>(ftello(f));
#endif
    return s;
}

FileStorage::~FileStorage() { if (f_) std::fclose(f_); }

bool FileStorage::Read(u64 off, void* dst, size_t n) const {
    if (off > size_ || n > size_ - off) return false;
    std::lock_guard<std::mutex> l(m_);
#if defined(_WIN32)
    if (_fseeki64(f_, static_cast<long long>(off), SEEK_SET) != 0) return false;
#else
    if (fseeko(f_, static_cast<off_t>(off), SEEK_SET) != 0) return false;
#endif
    return std::fread(dst, 1, n, f_) == n;
}

StoragePtr Sub(StoragePtr base, u64 off, u64 size) {
    if (!base || off > base->Size() || size > base->Size() - off) return nullptr;
    return std::make_shared<SubStorage>(std::move(base), off, size);
}

bool AesCtrStorage::Read(u64 off, void* dst, size_t n) const {
    if (!base_->Read(off, dst, n)) return false;
    if (!n) return true;
    std::array<u8, 16> iv{};
    std::memcpy(iv.data(), upper_.data(), 8);
    const u64 block = (base_offset_ + off) / 16;
    for (int i = 0; i < 8; ++i) iv[15 - i] = static_cast<u8>(block >> (8 * i));
    AesCtrXor(aes_, iv, static_cast<u8*>(dst), n, static_cast<size_t>((base_offset_ + off) % 16));
    return true;
}

} // namespace nexus::fs
