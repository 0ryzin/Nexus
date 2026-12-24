// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS shader IR interpreter: runs a translated program for one thread on the host. It is the
// reference the SPIR-V the compiler generates is compared against (on lavapipe in CI), and it
// lets translation be tested without a GPU. Original NEXUS code.
//
// Arithmetic is IEEE single precision as the host computes it (no flush-to-zero; the host must
// not be built with fast-math). MUFU-style functions (reciprocal, square root, logarithm) are
// computed exactly; the hardware's are approximate, so comparisons against them need a tolerance.
#pragma once

#include <array>
#include <functional>
#include <map>
#include <vector>
#include <string>

#include "gpu/shader/ir.h"

namespace nexus::gpu::shader::ir {

// How much of a value's bits the IR defines. A float operation that produces a NaN defines that
// the result is a NaN but not its sign or payload (as in SPIR-V; Maxwell's own NaN bits are not
// reproduced). Once an integer operation uses such bits, nothing about the result is defined.
enum Unspec : u8 { Exact = 0, AnyNaN = 1, Arbitrary = 2 };

struct ThreadState {
    u32 r[kRegisters] = {};
    bool p[kPredicates] = {};
    std::function<u32(u32 index, u32 offset)> cbuf; // 32-bit read; unset reads as 0
    // Stage inputs (address, InputMode) -> bits; unset reads as 0. Outputs written (address -> bits).
    std::function<u32(u32 address, u32 mode)> input;
    std::map<u32, u32> outputs;
    // Geometry: per-vertex inputs (vertex of the primitive, address) -> bits; the vertices emitted
    // (the outputs at each EmitVertex) and, for each EndPrimitive, how many had been emitted.
    std::function<u32(u32 vertex, u32 address)> vertex_input;
    // Tessellation control: per-vertex outputs ((vertex << 32) | address). Patch attributes are
    // read and written under address | kPatchKey (input callback and outputs).
    std::map<u64, u32> vertex_outputs;
    std::vector<std::map<u32, u32>> emitted;
    std::vector<size_t> cuts;
    // Texture operations: the operation and its argument bits (TexInfo gives their meaning) ->
    // the four result components. Unset returns zeros. Results count as exact unless an argument
    // is not (a test's texture model decides what the hardware would return).
    std::function<std::array<u32, 4>(const TexInfo& op, const u32* args)> texture;
    // Special registers (S2R numbering); unset reads as 0. Local memory: sized and zeroed by Run.
    std::function<u32(u32 sr)> special;
    std::function<u32(u32 use, u32 word)> image; // storage image records (ImageWord); unset reads as 0
    std::vector<u32> local;
    std::vector<u32> shared; // compute: the thread block's shared memory, sized and zeroed by Run (one thread runs)
    // Global memory, 32-bit words at 4-byte aligned guest addresses: unset reads 0 (and results
    // are then not defined), writes go nowhere.
    std::function<bool(u64 addr, u32& value)> global_read;
    std::function<bool(u64 addr, u32 value)> global_write;
    // After a run: global words whose value the IR does not define (written with undefined bits),
    // or all of them (a store to an undefined address).
    std::map<u64, u8> global_unspec;
    bool global_all_unspec = false;
    // Denormal inputs and results of float arithmetic and comparisons become zero (sign kept),
    // as on a device running modules emitted with DenormMode::Flush. Bit operations (negate,
    // absolute value), moves and selects are not affected.
    bool flush_denormals = false;
    // FFma results not defined bit for bit: for devices whose GLSL.std.450 Fma is sometimes fused
    // and sometimes not (Vulkan allows either; lavapipe does both). Maxwell's FFMA is fused.
    bool fma_unspecified = false;
    // Denormal handling not defined (modules with DenormMode::Unspecified on a device that, like
    // lavapipe, flushes at run time but not in compile-time folding): a float operation reading
    // or producing a denormal gives an undefined result.
    bool denormals_unspecified = false;
    // The sign of a zero that min/max returns is not defined (lavapipe returned +0 for
    // max(-inf, -0) and max(NaN, -0) although SPIR-V gives -0; observed 15 Dec 2026).
    bool minmax_zero_sign_unspecified = false;
    // Results of the approximate functions (reciprocal, square root, logarithm, sine, cosine,
    // exponential: MUFU on Maxwell, implementation-precision operations in Vulkan) not defined bit
    // for bit; for comparing the interpreter with a GPU.
    bool approx_unspecified = false;
    std::function<void(u32 value, u32 bits)> trace; // debugging: called for every value defined
    u8 r_unspec[kRegisters] = {}; // per register and predicate: Unspec of its current value
    u8 p_unspec[kPredicates] = {};
    std::map<u32, u8> out_unspec; // per output address
    std::map<u32, u8> in_unspec;  // per input address (e.g. from the previous stage's out_unspec)
};

// Undecidable: a branch or exit depended on a predicate whose value the IR does not define (it
// came from the bits of a NaN); the outcome cannot be compared.
enum class RunResult { Exit, Kill, NotTranslated, StepLimit, BadProgram, Undecidable };

RunResult Run(const Program& p, ThreadState& s, u32 max_blocks = 100000, std::string* error = nullptr);

// Evaluations shared with the tests (they define the IR's semantics in one place).
bool EvalFcmp(u32 cond, float a, float b);
bool EvalIcmp(u32 cond, u32 a, u32 b);
float EvalSaturate(float x);
float HalfToFloat(u16 h);
u32 FloatToHalf(float x); // ties to even

} // namespace nexus::gpu::shader::ir
