// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS recompiler: NEXUS IR -> AArch64 machine code (AAPCS64, for ARM64 Linux hosts).
#pragma once
#include "jit/a64_emit.h"
#include "jit/backend.h"

namespace nexus::jit {

// Generates code for `b` into `e`. Returns "" or why it could not.
std::string CompileA64(const Block& b, const BlockEnv& env, a64::Emitter& e);
// The stub that enters generated code (backend.h); `leave_at`: the offset of the way out.
void StubA64(a64::Emitter& e, size_t& leave_at);

} // namespace nexus::jit
