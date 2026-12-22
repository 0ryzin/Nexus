// SPDX-License-Identifier: GPL-3.0-or-later
// A small Maxwell assembler for NEXUS's shader tests: it places scheduling words, resolves labels,
// and encodes the handful of instructions the tests use. The encodings were checked against
// envydis (tools/shader_decode_check.py covers them through the decoder as well).
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace shader_asm {

using u64 = std::uint64_t;
using u32 = std::uint32_t;
constexpr u32 PT = 7;

struct Asm {
    std::vector<u64> words;
    std::map<std::string, u32> labels;
    std::vector<std::pair<u32, std::string>> fixups; // instruction offset, label

    u32 Here() { if (words.size() % 4 == 0) words.push_back(0x001ffc00fd4007efull); return static_cast<u32>(words.size() * 8); }
    u32 Emit(u64 w) { const u32 o = Here(); words.push_back(w); return o; }
    void Label(const std::string& l) { labels[l] = Here(); }
    static u64 Guard(u32 pred, bool neg) { return (u64{pred & 7} << 16) | (u64{neg} << 19); }
    u32 Branch(u64 base, const std::string& l, u32 pred = PT, bool neg = false, bool guarded = true) {
        const u32 o = Emit(base | (guarded ? Guard(pred, neg) : 0));
        fixups.push_back({o, l});
        return o;
    }
    // control flow
    u32 Bra(const std::string& l, u32 pred = PT, bool neg = false) { return Branch(0xe24000000000000full, l, pred, neg); }
    u32 BraCc(const std::string& l, u32 cc) { return Branch(0xe240000000000000ull | cc, l); }
    u32 Cal(const std::string& l) { return Branch(0xe260000000000040ull, l, PT, false, false); }
    u32 Ret(u32 pred = PT, bool neg = false) { return Emit(0xe32000000000000full | Guard(pred, neg)); }
    u32 Ssy(const std::string& l) { return Branch(0xe290000000000000ull, l, PT, false, false); } // no guard predicate
    u32 Pbk(const std::string& l) { return Branch(0xe2a0000000000000ull, l, PT, false, false); }
    u32 Sync(u32 pred = PT, bool neg = false) { return Emit(0xf0f800000000000full | Guard(pred, neg)); }
    u32 Pcnt(const std::string& l) { return Branch(0xe2b0000000000000ull, l, PT, false, false); }
    u32 Cont(u32 pred = PT, bool neg = false) { return Emit(0xe35000000000000full | Guard(pred, neg)); }
    u32 Brk(u32 pred = PT, bool neg = false) { return Emit(0xe34000000000000full | Guard(pred, neg)); }
    u32 Exit(u32 pred = PT, bool neg = false) { return Emit(0xe30000000000000full | Guard(pred, neg)); }
    u32 Kil(u32 pred = PT, bool neg = false) { return Emit(0xe33000000000000full | Guard(pred, neg)); }
    u32 Brx(u32 ra) { return Emit(0xe25000000007000full | (u64{ra} << 8)); }
    // ALU
    u32 Nop() { return Emit(0x50b0000000070f00ull); }
    u32 Mov32i(u32 rd, u32 imm, u32 pred = PT, bool neg = false) { return Emit(0x010000000000f000ull | (u64{imm} << 20) | rd | Guard(pred, neg)); }
    u32 FaddR(u32 rd, u32 ra, u32 rb) { return Emit(0x5c58000000070000ull | (u64{rb} << 20) | (u64{ra} << 8) | rd); }

    std::vector<u64> Finish() {
        while (words.size() % 4) words.push_back(0x50b0000000070f00ull); // NOP padding to a whole group
        for (auto& [o, l] : fixups) {
            const long rel = static_cast<long>(labels.at(l)) - static_cast<long>(o + 8);
            u64& w = words[o / 8];
            w = (w & ~(0xFFFFFFull << 20)) | ((static_cast<u64>(rel) & 0xFFFFFF) << 20);
        }
        return words;
    }
};

// Storage images. target: 0 1D, 1 buffer, 2 1D array, 3 2D, 4 2D array, 5 3D; the handle an immediate
// or (HandleReg) a register. Fields from envydis gm107.c.
constexpr u64 HandleImm(u32 h) { return u64{h} << 36 | 1ull << 51; }
constexpr u64 HandleReg(u32 r) { return u64{r} << 39; }
constexpr u64 kImgPT = 7ull << 16;
constexpr u64 SuldP(u32 rd, u32 ra, u32 target, u64 handle) { return 0xeb00ull << 48 | kImgPT | rd | u64{ra} << 8 | 0xFull << 20 | u64{target} << 33 | handle; }
constexpr u64 SuldD(u32 rd, u32 ra, u32 target, u64 handle, u32 size, bool ba = false) { return 0xeb10ull << 48 | kImgPT | rd | u64{ra} << 8 | u64{size} << 20 | u64{ba} << 23 | u64{target} << 33 | handle; }
constexpr u64 SustP(u32 rs, u32 ra, u32 target, u64 handle) { return SuldP(rs, ra, target, handle) | 0x20ull << 48; }
constexpr u64 SustD(u32 rs, u32 ra, u32 target, u64 handle, u32 size, bool ba = false) { return SuldD(rs, ra, target, handle, size, ba) | 0x20ull << 48; }
// SUATOM with the handle in a register: operation (0 add .. 8 exchange), type (0 u32, 1 s32)
constexpr u64 Suatom(u32 rd, u32 ra, u32 rb, u32 target, u32 handle_reg, u32 op, u32 type = 0) {
    return 0xea70ull << 48 | kImgPT | rd | u64{ra} << 8 | u64{rb} << 20 | u64{op} << 29 | u64{target} << 33 | u64{type} << 36 | u64{handle_reg} << 39;
}
constexpr u64 SuatomCas(u32 rd, u32 ra, u32 rb, u32 target, u32 handle_reg) { return 0xead0ull << 48 | kImgPT | rd | u64{ra} << 8 | u64{rb} << 20 | u64{target} << 33 | u64{handle_reg} << 39; }

} // namespace shader_asm
