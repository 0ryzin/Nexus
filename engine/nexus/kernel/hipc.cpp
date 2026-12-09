// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS kernel (Stage 2): HIPC message layout. Original NEXUS code.
#include "kernel/hipc.h"

namespace nexus::kernel::hipc {

namespace {
constexpr u32 B(u32 v, unsigned hi, unsigned lo) { return (v >> lo) & ((1u << (hi - lo + 1)) - 1); }
constexpr u64 kAddr39 = (u64{1} << 39) - 1;
constexpr u64 kAddr48 = (u64{1} << 48) - 1;
constexpr u64 kSize36 = (u64{1} << 36) - 1;
} // namespace

u32 ReceiveDescriptorCount(u32 c_mode) { return c_mode < 2 ? 0 : (c_mode == 2 ? 1 : c_mode - 2); }

Error Parse(std::span<const u32> words, Message& m) {
    m = Message{};
    size_t p = 0;
    auto need = [&](size_t n) { return p + n <= words.size(); };
    if (!need(2)) return Error::Truncated;
    const u32 h0 = words[0], h1 = words[1];
    p = 2;
    m.type = static_cast<MessageType>(B(h0, 15, 0));
    const u32 nx = B(h0, 19, 16), na = B(h0, 23, 20), nb = B(h0, 27, 24), nw = B(h0, 31, 28);
    const u32 nraw = B(h1, 9, 0);
    m.c_mode = B(h1, 13, 10);
    m.has_handle_desc = B(h1, 31, 31);
    if (m.has_handle_desc) {
        if (!need(1)) return Error::Truncated;
        const u32 hd = words[p++];
        m.send_pid = B(hd, 0, 0);
        const u32 ncopy = B(hd, 4, 1), nmove = B(hd, 8, 5);
        if (!need((m.send_pid ? 2 : 0) + ncopy + nmove)) return Error::Truncated;
        if (m.send_pid) {
            m.pid = words[p] | (u64{words[p + 1]} << 32);
            p += 2;
        }
        for (u32 i = 0; i < ncopy; ++i) m.copy_handles.push_back(words[p++]);
        for (u32 i = 0; i < nmove; ++i) m.move_handles.push_back(words[p++]);
    }
    if (!need(2 * nx)) return Error::Truncated;
    for (u32 i = 0; i < nx; ++i, p += 2) {
        const u32 w0 = words[p], w1 = words[p + 1];
        PointerDesc d;
        d.index = static_cast<u16>(B(w0, 5, 0) | (B(w0, 11, 9) << 6));
        d.address = w1 | (u64{B(w0, 15, 12)} << 32) | (u64{B(w0, 8, 6)} << 36);
        d.size = static_cast<u16>(B(w0, 31, 16));
        m.x.push_back(d);
    }
    for (auto [n, list] : {std::pair{na, &m.a}, std::pair{nb, &m.b}, std::pair{nw, &m.w}}) {
        if (!need(3 * size_t{n})) return Error::Truncated;
        for (u32 i = 0; i < n; ++i, p += 3) {
            const u32 w0 = words[p], w1 = words[p + 1], w2 = words[p + 2];
            MapDesc d;
            d.size = w0 | (u64{B(w2, 27, 24)} << 32);
            d.address = w1 | (u64{B(w2, 31, 28)} << 32) | (u64{B(w2, 4, 2)} << 36);
            d.mode = static_cast<u8>(B(w2, 1, 0));
            list->push_back(d);
        }
    }
    if (!need(nraw)) return Error::Truncated;
    m.raw_offset = static_cast<u32>(p);
    m.raw.assign(words.begin() + p, words.begin() + p + nraw);
    p += nraw;
    const u32 nc = ReceiveDescriptorCount(m.c_mode);
    if (!need(2 * size_t{nc})) return Error::Truncated;
    for (u32 i = 0; i < nc; ++i, p += 2) {
        ReceiveEntry e;
        e.address = words[p] | (u64{B(words[p + 1], 15, 0)} << 32);
        e.size = static_cast<u16>(B(words[p + 1], 31, 16));
        m.c.push_back(e);
    }
    return Error::None;
}

Error Build(Message& m, std::span<u32> out, u32* used) {
    const size_t nx = m.x.size(), na = m.a.size(), nb = m.b.size(), nw = m.w.size();
    if (nx > 15 || na > 15 || nb > 15 || nw > 15 || m.copy_handles.size() > 15 || m.move_handles.size() > 15 ||
        m.raw.size() > 0x3FF || m.c_mode > 15)
        return Error::FieldTooLarge;
    if (m.c.size() != ReceiveDescriptorCount(m.c_mode)) return Error::CountMismatch;
    const bool hd = m.has_handle_desc || m.send_pid || !m.copy_handles.empty() || !m.move_handles.empty();
    const size_t total = 2 + (hd ? 1 + (m.send_pid ? 2 : 0) + m.copy_handles.size() + m.move_handles.size() : 0) +
                         2 * nx + 3 * (na + nb + nw) + m.raw.size() + 2 * m.c.size();
    if (total > out.size()) return Error::Truncated;
    for (const auto& d : m.x)
        if (d.address > kAddr39 || d.index > 0x1FF) return Error::FieldTooLarge;
    for (const auto* list : {&m.a, &m.b, &m.w})
        for (const auto& d : *list)
            if (d.address > kAddr39 || d.size > kSize36 || d.mode > 3) return Error::FieldTooLarge;
    for (const auto& e : m.c)
        if (e.address > kAddr48) return Error::FieldTooLarge;

    size_t p = 0;
    out[p++] = static_cast<u32>(m.type) | u32(nx) << 16 | u32(na) << 20 | u32(nb) << 24 | u32(nw) << 28;
    out[p++] = static_cast<u32>(m.raw.size()) | m.c_mode << 10 | (hd ? 1u << 31 : 0);
    m.has_handle_desc = hd;
    if (hd) {
        out[p++] = (m.send_pid ? 1u : 0u) | static_cast<u32>(m.copy_handles.size()) << 1 |
                   static_cast<u32>(m.move_handles.size()) << 5;
        if (m.send_pid) {
            out[p++] = static_cast<u32>(m.pid);
            out[p++] = static_cast<u32>(m.pid >> 32);
        }
        for (u32 h : m.copy_handles) out[p++] = h;
        for (u32 h : m.move_handles) out[p++] = h;
    }
    for (const auto& d : m.x) {
        out[p++] = (d.index & 0x3F) | static_cast<u32>((d.address >> 36) & 7) << 6 | static_cast<u32>((d.index >> 6) & 7) << 9 |
                   static_cast<u32>((d.address >> 32) & 0xF) << 12 | u32{d.size} << 16;
        out[p++] = static_cast<u32>(d.address);
    }
    for (const auto* list : {&m.a, &m.b, &m.w})
        for (const auto& d : *list) {
            out[p++] = static_cast<u32>(d.size);
            out[p++] = static_cast<u32>(d.address);
            out[p++] = u32{d.mode} | static_cast<u32>((d.address >> 36) & 7) << 2 |
                       static_cast<u32>((d.size >> 32) & 0xF) << 24 | static_cast<u32>((d.address >> 32) & 0xF) << 28;
        }
    m.raw_offset = static_cast<u32>(p);
    for (u32 v : m.raw) out[p++] = v;
    for (const auto& e : m.c) {
        out[p++] = static_cast<u32>(e.address);
        out[p++] = static_cast<u32>((e.address >> 32) & 0xFFFF) | u32{e.size} << 16;
    }
    *used = static_cast<u32>(p);
    return Error::None;
}

} // namespace nexus::kernel::hipc
