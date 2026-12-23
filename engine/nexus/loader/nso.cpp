// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS loader: NSO (see nso.h). Original NEXUS code.
#include "loader/nso.h"

#include <algorithm>
#include <cstring>

#include "common/sha256.h"
#include "common/zstd.h"
#include "loader/lz4.h"

namespace nexus::loader {

namespace {
u32 U32(std::span<const u8> f, size_t off) { u32 v; std::memcpy(&v, f.data() + off, 4); return v; }
}

u64 NsoImage::ImageSize() const {
    u64 end = 0;
    for (const NsoSegment* s : {&text, &ro}) end = std::max<u64>(end, u64{s->memory_offset} + s->data.size());
    end = std::max<u64>(end, u64{data.memory_offset} + data.data.size() + bss_size);
    return (end + 0xFFF) & ~u64{0xFFF};
}

std::string LoadNso(std::span<const u8> file, NsoImage& out) {
    if (file.size() < 0x100 || std::memcmp(file.data(), "NSO0", 4) != 0) return "not an NSO (no NSO0 header)";
    const u32 flags = U32(file, 0xC);
    const bool zstd = flags & 0x80;
    static const char* const names[3] = {".text", ".rodata", ".data"};
    NsoSegment* segs[3] = {&out.text, &out.ro, &out.data};
    for (int i = 0; i < 3; ++i) {
        const u32 file_off = U32(file, 0x10 + 0x10 * i), mem_off = U32(file, 0x14 + 0x10 * i), size = U32(file, 0x18 + 0x10 * i);
        const u32 file_size = U32(file, 0x60 + 4 * i);
        const bool compressed = (flags >> i) & 1, check = (flags >> (3 + i)) & 1;
        const u32 stored = compressed ? file_size : size;
        if (u64{file_off} + stored > file.size()) return std::string(names[i]) + " lies outside the file";
        if (mem_off & 0xFFF) return std::string(names[i]) + " is not page aligned in memory";
        const auto src = file.subspan(file_off, stored);
        segs[i]->memory_offset = mem_off;
        if (compressed) {
            if (size > 1u << 30) return std::string(names[i]) + " is too large";
            if (std::string e = zstd ? ZstdDecompress(src, size, segs[i]->data) : Lz4Decompress(src, size, segs[i]->data); !e.empty()) return std::string(names[i]) + ": " + e;
        } else {
            segs[i]->data.assign(src.begin(), src.end());
        }
        if (check) {
            const auto h = Sha256::Hash(segs[i]->data);
            if (std::memcmp(h.data(), file.data() + 0xA0 + 0x20 * i, 32) != 0) return std::string(names[i]) + " fails its SHA-256 check";
        }
    }
    out.bss_size = U32(file, 0x3C);
    std::memcpy(out.module_id.data(), file.data() + 0x40, 32);
    // segments must not overlap in memory and must come in order
    if (out.text.memory_offset != 0) return ".text does not start the image";
    if (out.ro.memory_offset < out.text.memory_offset + out.text.data.size() || out.data.memory_offset < out.ro.memory_offset + out.ro.data.size())
        return "segments overlap in memory";
    return "";
}

} // namespace nexus::loader
