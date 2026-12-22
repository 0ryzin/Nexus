// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS recompiler: NEXUS IR -> AArch64 machine code (AAPCS64, for ARM64 Linux hosts).
#pragma once
#include "jit/a64_emit.h"
#include "jit/backend.h"

namespace nexus::jit {

// Generates code for `b` into `e`. Returns "" or why it could not.
std::string CompileA64(const Block& b, const Helpers& h, a64::Emitter& e);

} // namespace nexus::jit
