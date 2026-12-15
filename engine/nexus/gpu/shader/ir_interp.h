// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS shader IR interpreter: runs a translated program for one thread on the host. It is the
// reference the SPIR-V the compiler generates is compared against (on lavapipe in CI), and it
// lets translation be tested without a GPU. Original NEXUS code.
//
// Arithmetic is IEEE single precision as the host computes it (no flush-to-zero; the host must
// not be built with fast-math). MUFU-style functions (reciprocal, square root, logarithm) are
// computed exactly; the hardware's are approximate, so comparisons against them need a tolerance.
#pragma once

#include <functional>
#include <string>

#include "gpu/shader/ir.h"

namespace nexus::gpu::shader::ir {

struct ThreadState {
    u32 r[256] = {};
    bool p[8] = {};
    std::function<u32(u32 index, u32 offset)> cbuf; // 32-bit read; unset reads as 0
    // Denormal inputs and results of float arithmetic and comparisons become zero (sign kept),
    // as on a device running modules emitted with DenormMode::Flush. Bit operations (negate,
    // absolute value), moves and selects are not affected.
    bool flush_denormals = false;
};

enum class RunResult { Exit, Kill, NotTranslated, StepLimit, BadProgram };

RunResult Run(const Program& p, ThreadState& s, u32 max_blocks = 100000, std::string* error = nullptr);

// Evaluations shared with the tests (they define the IR's semantics in one place).
bool EvalFcmp(u32 cond, float a, float b);
bool EvalIcmp(u32 cond, u32 a, u32 b);
float EvalSaturate(float x);

} // namespace nexus::gpu::shader::ir
