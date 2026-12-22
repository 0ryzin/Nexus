// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS recompiler: NEXUS IR -> x86-64 machine code (Windows x64 and System V calling conventions).
#pragma once
#include "jit/backend.h"
#include "jit/x64_emit.h"

namespace nexus::jit {

// Generates code for `b` into `e`. Returns "" or why it could not.
std::string CompileX64(const Block& b, const Helpers& h, x64::Emitter& e);

} // namespace nexus::jit
