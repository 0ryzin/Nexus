// SPDX-License-Identifier: GPL-3.0-or-later
// LZ4 block decompression. Original NEXUS code. A block is a series of sequences: a token (high
// nibble literal length, low nibble match length - 4; 15 means "more length bytes follow, each
// added, until one below 255"), the literals, then a 2-byte little-endian offset and the match.
// The last sequence has literals only.
#include "loader/lz4.h"

namespace nexus::loader {

std::string Lz4Decompress(std::span<const u8> in, size_t out_size, std::vector<u8>& out) {
    out.clear();
    out.reserve(out_size);
    size_t i = 0;
    auto length = [&](size_t base, size_t& len) -> bool {
        len = base;
        if (base != 15) return true;
        for (;;) {
            if (i >= in.size()) return false;
            const u8 b = in[i++];
            len += b;
            if (b != 255) return true;
        }
    };
    while (i < in.size()) {
        const u8 token = in[i++];
        size_t lit = 0;
        if (!length(token >> 4, lit)) return "LZ4: truncated literal length";
        if (lit > in.size() - i) return "LZ4: literals past the end of the input";
        if (lit > out_size - out.size()) return "LZ4: output larger than expected";
        out.insert(out.end(), in.begin() + static_cast<std::ptrdiff_t>(i), in.begin() + static_cast<std::ptrdiff_t>(i + lit));
        i += lit;
        if (i == in.size()) break; // last sequence: literals only
        if (in.size() - i < 2) return "LZ4: truncated match offset";
        const size_t offset = in[i] | (size_t{in[i + 1]} << 8);
        i += 2;
        if (offset == 0 || offset > out.size()) return "LZ4: match offset outside the output";
        size_t mlen = 0;
        if (!length(token & 15, mlen)) return "LZ4: truncated match length";
        mlen += 4;
        if (mlen > out_size - out.size()) return "LZ4: output larger than expected";
        const size_t from = out.size() - offset;
        for (size_t k = 0; k < mlen; ++k) out.push_back(out[from + k]); // may overlap (repeats)
    }
    if (out.size() != out_size) return "LZ4: output smaller than expected";
    return "";
}

} // namespace nexus::loader
