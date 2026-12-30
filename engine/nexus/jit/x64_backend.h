// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS recompiler: NEXUS IR -> x86-64 machine code (Windows x64 and System V calling conventions).
#pragma once
#include "jit/backend.h"
#include "jit/x64_emit.h"

namespace nexus::jit {

// Generates code for `b` into `e`. Returns "" or why it could not.
std::string CompileX64(const Block& b, const BlockEnv& env, x64::Emitter& e);
// The stub that enters generated code (backend.h); `leave_at`: the offset of the way out, `thunks`: of each of JitContext::thunks.
void StubX64(x64::Emitter& e, size_t& leave_at, const Helpers& h, size_t (&thunks)[kThunks]);

} // namespace nexus::jit
