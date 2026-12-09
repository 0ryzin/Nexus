// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS loader: NPDM (see npdm.h). Original NEXUS code.
#include "loader/npdm.h"

#include <bit>
#include <cstdio>
#include <cstring>

namespace nexus::loader {

namespace {
u32 U32(std::span<const u8> f, size_t off) { u32 v; std::memcpy(&v, f.data() + off, 4); return v; }
u64 U64(std::span<const u8> f, size_t off) { u64 v; std::memcpy(&v, f.data() + off, 8); return v; }
bool In(std::span<const u8> f, u64 off, u64 size) { return off <= f.size() && size <= f.size() - off; }
} // namespace

std::string ParseNpdm(std::span<const u8> f, Npdm& out) {
    if (f.size() < 0x80 || std::memcmp(f.data(), "META", 4) != 0) return "not an NPDM (no META header)";
    const u8 flags = f[0xC];
    out.is_64bit = flags & 1;
    out.address_space = (flags >> 1) & 7;
    if (out.address_space > 4) return "unknown process address space type " + std::to_string(out.address_space);
    out.main_priority = f[0xE];
    out.main_core = f[0xF];
    out.system_resource_size = U32(f, 0x14);
    out.main_stack_size = U32(f, 0x1C);
    if (out.main_stack_size & 0xFFF) return "main thread stack size not page aligned";
    out.name.assign(reinterpret_cast<const char*>(f.data() + 0x20), strnlen(reinterpret_cast<const char*>(f.data() + 0x20), 0x10));
    const u32 aci = U32(f, 0x70), aci_size = U32(f, 0x74);
    if (!In(f, aci, aci_size) || aci_size < 0x40 || std::memcmp(f.data() + aci, "ACI0", 4) != 0) return "ACI0 missing or outside the file";
    const auto a = f.subspan(aci, aci_size);
    out.program_id = U64(a, 0x10);
    // service access control: a control byte (bits 0-2 name length - 1, bit 7 server), then the name
    const u32 sac = U32(a, 0x28), sac_size = U32(a, 0x2C);
    if (!In(a, sac, sac_size)) return "ACI0 service access control outside ACI0";
    for (u32 i = sac; i < sac + sac_size;) {
        const u8 c = a[i++];
        const u32 len = (c & 7) + 1;
        if (i + len > sac + sac_size) return "truncated service access control entry";
        std::string name(reinterpret_cast<const char*>(a.data() + i), len);
        (c & 0x80 ? out.services_hosted : out.services_allowed).push_back(name);
        i += len;
    }
    const u32 kc = U32(a, 0x30), kc_size = U32(a, 0x34);
    if (!In(a, kc, kc_size) || kc_size % 4) return "ACI0 kernel capabilities outside ACI0";
    for (u32 i = kc; i < kc + kc_size; i += 4) {
        const u32 d = U32(a, i);
        if (d == 0xFFFFFFFFu) continue; // unused entry
        const int type = std::countr_one(d); // the lowest clear bit identifies the descriptor
        switch (type) {
        case 3: // ThreadInfo
            out.has_thread_info = true;
            out.lowest_priority = (d >> 4) & 0x3F;
            out.highest_priority = (d >> 10) & 0x3F;
            out.min_core = (d >> 16) & 0xFF;
            out.max_core = (d >> 24) & 0xFF;
            break;
        case 4: { // EnableSystemCalls: 24 SVC bits per index
            const u32 mask = (d >> 5) & 0xFFFFFF, index = d >> 29;
            for (u32 b = 0; b < 24; ++b)
                if ((mask >> b) & 1 && index * 24 + b < 128) out.svcs.set(index * 24 + b);
            break;
        }
        case 6: i += 4; break; // MemoryMap: a pair of entries (not used by NEXUS yet)
        case 7: case 10: case 11: break; // IoMemoryMap, MemoryRegionMap, EnableInterrupts: no host devices
        case 13: out.program_type = (d >> 14) & 7; break;
        case 14: out.kernel_minor = (d >> 15) & 0xF; out.kernel_major = static_cast<u16>((d >> 19) & 0x1FFF); break;
        case 15: out.handle_table_size = (d >> 16) & 0x3FF; break;
        case 16: out.enable_debug = (d >> 17) & 1; break;
        default: return "unknown kernel capability descriptor 0x" + [](u32 v) { char b[12]; std::snprintf(b, sizeof b, "%08x", v); return std::string(b); }(d);
        }
    }
    return "";
}

} // namespace nexus::loader
