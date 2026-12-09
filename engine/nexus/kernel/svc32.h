// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS kernel: the 32-bit (AArch32) SVC register convention. Horizon's 32-bit SVCs take the same
// arguments as the 64-bit ones; where a value is 64 bits wide it is split across two registers, and
// some arguments move to other registers ("Argument32" on https://switchbrew.org/wiki/SVC). Rather
// than duplicating every SVC, the kernel rebuilds the 64-bit register view before dispatch
// (Svc32Enter) and maps the results back afterwards (Svc32Leave), restoring every register that is
// not an output of that SVC in the 32-bit convention. Unlisted SVCs use Rn in place of Xn.
#pragma once
#include "cpu/a64_interp.h"

namespace nexus::kernel {

struct Svc32Saved { u32 r[15]; };

void Svc32Enter(u32 id, cpu::State& regs, Svc32Saved& saved);
// For an SVC that blocks, the results (R0, R1, the same registers in both conventions) are written
// later by the waker; Leave restores everything else.
void Svc32Leave(u32 id, cpu::State& regs, const Svc32Saved& saved);

} // namespace nexus::kernel
