// SPDX-License-Identifier: GPL-3.0-or-later
// Zstandard decompression. Original NEXUS code written from RFC 8878 ("Zstandard Compression and the
// 'application/zstd' Media Type"). Dictionaries are not supported (nothing on the console uses them).
// Also reads ZBIC, the console's variant since system version 22.0.0 (magic "ZBIC"): the same format,
// except that the probability tables are stored as one number in mixed radix with binary interpolative
// coding. That difference was learnt from the zstd fork in Atmosphere-NX (github.com/kinnay/zbic carries
// it); no code was taken from it.
#pragma once
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "common/types.h"

namespace nexus {

// Decompresses the frames in `in` into exactly `out_size` bytes. "" or what is wrong. (`out` needs no
// room behind it.)
std::string ZstdDecompress(std::span<const u8> in, u8* out, size_t out_size);
std::string ZstdDecompress(std::span<const u8> in, size_t out_size, std::vector<u8>& out);

// Decompresses a stream of any length with memory for its window only.
class ZstdStream {
public:
    using Source = std::function<bool(void* dst, size_t n)>; // the next n bytes; false: there are not so many
    explicit ZstdStream(Source source);
    ~ZstdStream();
    // The next bytes, valid until the next call; empty at the end of the first frame. "" or what is wrong.
    std::string Next(std::span<const u8>& out);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nexus
