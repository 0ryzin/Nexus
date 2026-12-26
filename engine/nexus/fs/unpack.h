// SPDX-License-Identifier: GPL-3.0-or-later
// Compressed files as storages. Original NEXUS code. A zstd stream can only be read from its start, so one
// is unpacked in order, in the background from the first read on, into a temporary file that disappears with the storage.
#pragma once
#include <functional>
#include <memory>
#include <string>

#include "fs/storage.h"

namespace nexus::fs {

struct Unpack {
    bool in_memory = false;                               // never into a file, however large
    std::string folder;                                   // for temporary files ("": the system's folder for them)
    std::function<bool(u64 done, u64 total)> progress;    // while a long stream is unpacked, from another thread; false: give up
    std::function<void(const std::string&)> failed;       // told why, when a read fails because of the unpacking (from the thread that reads)
};

// `src` holds one zstd frame that unpacks to `size` bytes. A failure makes reads fail; error() says why.
class ZstdStorage final : public Storage {
public:
    ZstdStorage(StoragePtr src, u64 size, Unpack unpack);
    ~ZstdStorage() override;
    u64 Size() const override { return size_; }
    bool Read(u64 off, void* dst, size_t n) const override;
    bool Ready(u64 off, size_t n) const override;
    std::string error() const;

private:
    struct Impl;
    u64 size_;
    std::unique_ptr<Impl> impl_;
};

// An NCZ (the compressed archive in NSZ and XCZ packages, by the "nsz" tool) as the NCA it was made from:
//   * the first 0x4000 bytes are the archive's own; then "NCZSECTN", the number of sections (u64) and per
//     section 0x40 bytes: offset and size in the NCA, the encryption (3 and 4: AES-CTR), padding (u64 each),
//     the key and the counter (0x10 bytes each);
//   * either the rest of the archive, decrypted, as one zstd stream, or "NCZBLOCK": version, type, unused,
//     the block size's exponent (u8 each, at 8), the number of blocks (u32), the unpacked size (u64), the
//     blocks' stored sizes (u32 each) and the blocks, each a zstd frame, or plain if that is not smaller.
// Reads encrypt the data again, so that what comes out is the archive byte for byte.
// "" or what is wrong.
std::string OpenNcz(StoragePtr file, const Unpack& unpack, StoragePtr& out);

} // namespace nexus::fs
