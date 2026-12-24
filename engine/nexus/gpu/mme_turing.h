// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS GPU: the macro processor of Turing and later (the Switch 2's Ampere). Original NEXUS code.
//
// Written from Mesa's description of it (src/nouveau/mme/mme_tu104.c and mme_tu104_sim.c, MIT). An instruction is 96
// bits, its highest word first: two operations that run side by side, two outputs (each may set the method address
// and send a value to it), and a predicate that chooses which of the four happen. There are 24 registers, a queue of
// parameters (the call's, and words the macro itself has read from memory), and 3072 words of data memory that stay.
// Two things found with games by the Lichii engine: a loop of 0 rounds skips its body, and a branch backwards with bit
// 14 set, when taken, takes back the "ends after the next instruction" bit beside it.
#pragma once
#include <array>
#include <bit>
#include <deque>
#include <functional>
#include <string>
#include <vector>

#include "gpu/engines.h"

namespace nexus::gpu {

struct TuringMme {
    std::vector<u32> code = std::vector<u32>(3 * 0x2000); // instructions
    std::array<u32, 0x100> start{};                       // where each macro begins, in instructions
    bool loaded = false;                                   // something was put into `code`
    u32 code_at = 0, start_at = 0;                         // where the next words go: words, macros

    void PointCode(u32 instruction) { code_at = instruction < code.size() / 3 ? instruction * 3 : static_cast<u32>(code.size()); }
    bool PutCode(u32 word) { if (code_at >= code.size()) return false; code[code_at++] = word; loaded = true; return true; }
    bool PutStart(u32 at) { if (start_at >= start.size()) return false; start[start_at++] = at; return true; }

    struct Machine {
        std::deque<u32>& params;
        std::array<u32, 0xC00>& data;
        const std::function<Exec(u32 method, u32 value)>& send;  // byte address
        const std::function<u32(u32 method)>& read;
    };

    // "" when the macro ran to its end; else what is wrong. `stopped`: a method that was sent said so.
    std::string Run(u32 macro, Machine& x, Exec& stopped) const {
        std::array<u32, 25> r{}; // (the last: reads as zero, takes what goes nowhere)
        u32 value[2] = {}; // (an operation that does not run leaves its last result)
        u32 pc = start[macro & 0xFF], carry = 0, method = 0, step = 0, rounds = 0, loop_from = 0, loop_to = 0;
        bool last = false;
        stopped = Exec::Done;
        for (u32 n = 0; n < (1u << 22); ++n) {
            if (3 * size_t{pc} + 2 >= code.size()) return "leaves its memory";
            const u32 w[3] = {code[3 * pc + 2], code[3 * pc + 1], code[3 * pc]};
            const auto f = [&w](u32 at, u32 bits) {
                const u64 v = w[at / 32] | (at / 32 < 2 ? u64{w[at / 32 + 1]} << 32 : 0);
                return static_cast<u32>(v >> (at % 32)) & ((1u << bits) - 1);
            };
            const u32 imm[2] = {f(30, 16), f(66, 16)}, op[2] = {f(10, 5), f(46, 5)}, dst[2] = {f(15, 5), f(51, 5)};
            const u32 src[2][2] = {{f(20, 5), f(25, 5)}, {f(56, 5), f(61, 5)}}, out[2][2] = {{f(82, 3), f(85, 4)}, {f(89, 3), f(92, 4)}};
            const u32 when = f(1, 4), pred = f(5, 5);
            // the words taken from the queue
            u32 load[2] = {};
            for (u32 k = 0; k < 2; ++k) {
                const u32 reg = 28 + k, sel = 3 + k;
                bool used = when && pred == reg;
                for (u32 l = 0; l < 2; ++l) used |= src[l][0] == reg || src[l][1] == reg || out[l][0] == sel || out[l][1] == sel;
                if (!used) continue;
                if (x.params.empty()) return "wants more parameters than it was given";
                load[k] = x.params.front();
                x.params.pop_front();
            }
            const auto get = [&](u32 reg, u32 lane) -> u32 {
                switch (reg) {
                case 25: return static_cast<u32>(static_cast<i32>(static_cast<i16>(imm[lane])));
                case 26: return static_cast<u32>(static_cast<i32>(static_cast<i16>(imm[1 - lane])));
                case 27: return imm[0] << 16 | imm[1];
                case 28: case 29: return load[reg - 28];
                default: return reg < 24 ? r[reg] : 0;
                }
            };
            for (const auto& s : src) if (s[0] > 29 || s[1] > 29) return "names a register there is none of";
            // which of the four run: two letters for the operations, two for the outputs; U always, T not when the predicate holds, F only then
            static constexpr const char* kWhen[16] = {"UUUU", "TTTT", "FFFF", "TTUU", "FFUU", "TFUU", "TUUU", "FUUU", "UUTT", "UUTF", "UUTU", "UUFT", "UUFF", "UUFU", "UUUT", "UUUF"};
            const bool holds = when && get(pred, 0) != 0;
            const auto runs = [&](u32 k) { return kWhen[when][k] == 'U' || (kWhen[when][k] == 'T') != holds; };
            u32 next = pc + 1;
            bool stop = false, keep = false;
            const u32 in[2][2] = {{get(src[0][0], 0), get(src[0][1], 0)}, {get(src[1][0], 1), get(src[1][1], 1)}}; // (both read before either writes)
            for (u32 l = 0; l < 2; ++l) {
                if (!runs(l)) continue;
                const u32 a = in[l][0], b = in[l][1], k = imm[l];
                const auto compare = [&](u32 c) { return c == 0 ? static_cast<i32>(a) < static_cast<i32>(b) : c == 1 ? a < b : c == 2 ? static_cast<i32>(a) <= static_cast<i32>(b) : c == 3 ? a <= b : a == b; };
                u32 v = 0;
                switch (op[l]) {
                case 0: v = a + b; carry = v < a; break;
                case 1: v = a + b + carry; break;
                case 2: v = a - b; carry = v > a; break;
                case 3: v = a - b - carry; break;
                case 4: { const u64 p = static_cast<u64>(i64{static_cast<i32>(a)} * static_cast<i32>(b)); v = static_cast<u32>(p); carry = static_cast<u32>(p >> 32); break; }
                case 5: v = carry; break;                          // MULH
                case 6: { const u64 p = u64{a} * b; v = static_cast<u32>(p); carry = static_cast<u32>(p >> 32); break; }
                case 7: if (a != 0x1000) return "extended operation " + std::to_string(a); break; // (0x1000: waits for the words read from memory)
                case 8: v = static_cast<u32>(std::countl_zero(a)); break;
                case 9: v = a << (b & 31); break;
                case 10: v = a >> (b & 31); break;
                case 11: v = static_cast<u32>(static_cast<i32>(a) >> (b & 31)); break;
                case 12: v = a & b; break;
                case 13: v = ~(a & b); break;
                case 14: v = a | b; break;
                case 15: v = a ^ b; break;
                case 16: { // MERGE: bits of b put into a
                    const u32 to = k >> 10 & 63, bits = k >> 5 & 31, from = k & 31, mask = (1u << bits) - 1;
                    v = to >= 32 ? a : (a & ~(mask << to)) | ((b >> from & mask) << to);
                    break;
                }
                case 17: case 18: case 19: case 20: case 21: v = compare(op[l] - 17) ? ~0u : 0; break;
                case 22: v = x.read((a + b) * 4 & 0x3FFC); break;  // STATE
                case 23:                                            // LOOP
                    if (rounds || k < 2) return "a loop inside a loop, or of no length";
                    if (!a) { next = pc + k; break; }
                    rounds = a - 1; loop_from = pc + 1; loop_to = pc + k - 1;
                    break;
                case 24: next = pc + (k & 0x7FFF); break;           // JAL
                case 25: case 26: case 27: case 28: case 29:        // branches; bit 15: taken when the comparison holds, else when not
                    if (compare(op[l] - 25) != ((k >> 15 & 1) != 0)) break;
                    if (const i32 by = static_cast<i32>(k << 19) >> 19; by == -4096) stop = true;
                    else { next = pc + static_cast<u32>(by); keep = k >> 14 & 1; }
                    break;
                case 30: if (a >= x.data.size()) return "reads outside its data memory"; v = x.data[a]; break;
                case 31: if (a >= x.data.size()) return "writes outside its data memory"; x.data[a] = b; break;
                }
                value[l] = v;
                if (dst[l] < 24) r[dst[l]] = v;
            }
            const auto output = [&](u32 sel) -> u32 {
                switch (sel) {
                case 1: case 2: return value[sel - 1];
                case 3: case 4: return load[sel - 3];
                case 5: case 6: return imm[sel - 5];
                case 8: case 9: return imm[sel - 8] >> 12;
                default: return imm[0] << 16 | imm[1]; // 10
                }
            };
            for (u32 l = 0; l < 2; ++l) {
                if (!runs(2 + l)) continue;
                if (out[l][0]) { const u32 v = output(out[l][0]); method = v & 0xFFF; step = v >> 12 & 0xF; }
                if (out[l][1]) {
                    if (out[l][1] == 7 || out[l][1] > 10) return "output of kind " + std::to_string(out[l][1]);
                    if (stopped = x.send(method * 4, output(out[l][1])); stopped != Exec::Done) return "";
                    method = (method + step) & 0xFFF;
                }
            }
            if (last || stop) return "";
            last = f(0, 1) && !keep;
            if (rounds && pc == loop_to) { --rounds; next = loop_from; }
            pc = next;
        }
        return "ran more than 4M instructions";
    }
};

// What the 3D and the compute class of a channel share.
struct AmpereShared {
    TuringMme graphics, compute;            // the compute class uses the graphics macros until it loads its own
    bool compute_started = false;           // ... and their starts
    std::array<u32, 0xC00> data{};          // data memory
};

// MME_DMA_*: between memory and the macros' data memory or parameters. regs: the class's (the methods are the same).
// False: not one of them. `params`: the running macro's queue.
bool TuringMmeDma(u32 method, u32 value, const std::array<u32, 0x1000>& regs, AmpereShared& s, std::deque<u32>& params, Ctx& c, Exec& result);

} // namespace nexus::gpu
