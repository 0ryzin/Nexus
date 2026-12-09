// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS kernel: AArch32 SVC register convention (see svc32.h). The table below is transcribed from
// the "Argument32" columns of https://switchbrew.org/wiki/SVC.
#include "kernel/svc32.h"

namespace nexus::kernel {

namespace {
// An input moves R lo (and R hi as the upper half, or -1) into X dst. An output moves X src into
// R lo (and its upper half into R hi, or -1).
struct Move { i8 x, lo, hi; };
struct Conv {
    u32 id;
    Move in[7];
    Move out[3];
};
constexpr Move N{-1, -1, -1};
// clang-format off
constexpr Conv kTable[] = {
    {0x08, {{1, 1, -1}, {2, 2, -1}, {3, 3, -1}, {4, 0, -1}, {5, 4, -1}, N, N}, {{0, 0, -1}, {1, 1, -1}, N}},  // CreateThread
    {0x0B, {{0, 0, 1}, N, N, N, N, N, N}, {N, N, N}},                                                       // SleepThread
    {0x0E, {{2, 2, -1}, N, N, N, N, N, N}, {{0, 0, -1}, {1, 1, -1}, {2, 2, 3}}},                            // GetThreadCoreMask
    {0x0F, {{0, 0, -1}, {1, 1, -1}, {2, 2, 3}, N, N, N, N}, {{0, 0, -1}, N, N}},                            // SetThreadCoreMask
    {0x18, {{1, 1, -1}, {2, 2, -1}, {3, 0, 3}, N, N, N, N}, {{0, 0, -1}, {1, 1, -1}, N}},                   // WaitSynchronization
    {0x1C, {{0, 0, -1}, {1, 1, -1}, {2, 2, -1}, {3, 3, 4}, N, N, N}, {{0, 0, -1}, N, N}},                   // WaitProcessWideKeyAtomic
    {0x1E, {N, N, N, N, N, N, N}, {{0, 0, 1}, N, N}},                                                       // GetSystemTick
    {0x24, {{1, 1, -1}, N, N, N, N, N, N}, {{0, 0, -1}, {1, 1, 2}, N}},                                     // GetProcessId
    {0x25, {{1, 1, -1}, N, N, N, N, N, N}, {{0, 0, -1}, {1, 1, 2}, N}},                                     // GetThreadId
    {0x29, {{1, 1, -1}, {2, 2, -1}, {3, 0, 3}, N, N, N, N}, {{0, 0, -1}, {1, 1, 2}, N}},                    // GetInfo
    {0x30, {{1, 1, -1}, {2, 2, -1}, N, N, N, N, N}, {{0, 0, -1}, {1, 1, 2}, N}},                            // GetResourceLimitLimitValue
    {0x31, {{1, 1, -1}, {2, 2, -1}, N, N, N, N, N}, {{0, 0, -1}, {1, 1, 2}, N}},                            // GetResourceLimitCurrentValue
    {0x34, {{0, 0, -1}, {1, 1, -1}, {2, 2, -1}, {3, 3, 4}, N, N, N}, {{0, 0, -1}, N, N}},                   // WaitForAddress
    {0x37, {{1, 1, -1}, {2, 2, -1}, N, N, N, N, N}, {{0, 0, -1}, {1, 1, 2}, N}},                            // GetResourceLimitPeakValue
    {0x43, {{1, 1, -1}, {2, 2, -1}, {3, 3, -1}, {4, 0, 4}, N, N, N}, {{0, 0, -1}, {1, 1, -1}, N}},          // ReplyAndReceive
    {0x44, {{1, 1, -1}, {2, 2, -1}, {3, 3, -1}, {4, 0, -1}, {5, 4, -1}, {6, 5, 6}, N}, {{0, 0, -1}, {1, 1, -1}, N}}, // ReplyAndReceiveWithUserBuffer
    {0x4C, {{0, 0, -1}, {1, 1, -1}, {2, 2, 3}, {3, 4, 5}, {4, 6, -1}, N, N}, {{0, 0, -1}, N, N}},           // ControlCodeMemory
};
// clang-format on
const Conv* Find(u32 id) {
    for (const Conv& c : kTable) if (c.id == id) return &c;
    return nullptr;
}
} // namespace

void Svc32Enter(u32 id, cpu::State& regs, Svc32Saved& saved) {
    for (int i = 0; i < 15; ++i) {
        saved.r[i] = static_cast<u32>(regs.x[i]);
        regs.x[i] = saved.r[i]; // R registers are 32 bits: the 64-bit view starts zero-extended
    }
    const Conv* c = Find(id);
    if (!c) return;
    for (const Move& m : c->in) {
        if (m.x < 0) continue;
        regs.x[m.x] = saved.r[m.lo] | (m.hi >= 0 ? u64{saved.r[m.hi]} << 32 : 0);
    }
}

void Svc32Leave(u32 id, cpu::State& regs, const Svc32Saved& saved) {
    const Conv* c = Find(id);
    if (!c) { // same registers as the 64-bit convention: outputs are where the SVC wrote them
        for (int i = 0; i < 15; ++i) regs.x[i] = static_cast<u32>(regs.x[i]);
        return;
    }
    u64 view[15];
    for (int i = 0; i < 15; ++i) view[i] = regs.x[i];
    for (int i = 0; i < 15; ++i) regs.x[i] = saved.r[i];
    for (const Move& m : c->out) {
        if (m.x < 0) continue;
        regs.x[m.lo] = static_cast<u32>(view[m.x]);
        if (m.hi >= 0) regs.x[m.hi] = static_cast<u32>(view[m.x] >> 32);
    }
}

} // namespace nexus::kernel
