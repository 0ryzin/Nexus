// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS loader (Stage 2): NRO executables. Original NEXUS code.
#include "loader/nro.h"

#include <cstring>

namespace nexus::loader {

namespace {
u32 Le32(std::span<const u8> f, size_t off) {
    u32 v;
    std::memcpy(&v, f.data() + off, 4);
    return v;
}
} // namespace

std::string ParseNro(std::span<const u8> f, NroInfo& o) {
    if (f.size() < 0x80) return "file too small for an NRO header";
    if (std::memcmp(f.data() + 0x10, "NRO0", 4) != 0) return "no NRO0 signature at 0x10";
    o.file_size = Le32(f, 0x18);
    o.text_offset = Le32(f, 0x20);
    o.text_size = Le32(f, 0x24);
    o.ro_offset = Le32(f, 0x28);
    o.ro_size = Le32(f, 0x2C);
    o.data_offset = Le32(f, 0x30);
    o.data_size = Le32(f, 0x34);
    o.bss_size = Le32(f, 0x38);
    std::memcpy(o.module_id.data(), f.data() + 0x40, 32);
    if (o.file_size > f.size()) return "header size larger than the file";
    if (Le32(f, 0x1C) & 2) return "compressed NRO (23.0.0+ Compress flag) is not supported yet";
    const u32 segs[3][2] = {{o.text_offset, o.text_size}, {o.ro_offset, o.ro_size}, {o.data_offset, o.data_size}};
    u32 expect = 0;
    for (auto& s : segs) {
        if (s[0] != expect) return "segments are not contiguous from offset 0";
        if ((s[0] | s[1]) & 0xFFF) return "segment offset or size not page aligned";
        if (static_cast<u64>(s[0]) + s[1] > o.file_size) return "segment beyond the end of the file";
        expect = s[0] + s[1];
    }
    if (o.text_size == 0) return "empty text segment";
    if (o.bss_size & 0xFFF) return "BSS size not page aligned";
    return "";
}

} // namespace nexus::loader
