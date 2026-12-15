# NEXUS independent engine: Maxwell shader compiler (GPU step D)

Status labels as in `docs/INDEPENDENT_ENGINE_PROGRESS.md`. The shader compiler is being built in
stages; this file describes what exists, not what is planned, except in "Next".

| Part | Status |
|---|---|
| D1 instruction decoder (`gpu/shader/maxwell_isa.h`, `maxwell_decode.cpp`) | Implemented, unit tested, differential tested against envydis, CI verified |
| Shader program header (`gpu/shader/shader_header.*`) | Implemented, unit tested |
| Control flow (`gpu/shader/cfg.*`) | Implemented, unit tested |
| IR, translation, IR interpreter (`gpu/shader/ir*`, `translate.*`) | Implemented, unit tested; first instruction set (below) |
| Data-flow optimiser (`gpu/shader/opt.*`) | Implemented, tested on random programs |
| SPIR-V generation (`gpu/shader/spirv.*`), test compute entry point | Implemented; spirv-val and a random-program differential on lavapipe in CI, passing (software rendering) |
| Vertex and fragment entry points, attributes | Designed (with ALD/AST/IPA) |
| Shader cache, command-processor integration | Designed |
| SPIR-V generation, validation, optimisation | Designed |
| Shader cache foundations, command-processor integration | Designed |

Nothing here has run a game shader yet, and nothing has run on a GPU.

## Instruction decoder (D1)

Maxwell (GM20B, the Tegra X1 GPU, shader model 5.3) code is a sequence of 64-bit words in
groups of four: the first word of each group carries scheduling information for the next three
(stall counts, barriers, yield), the other three are instructions.

`Decode(u64)` returns an `Insn`: the operation (`Op`, named as in NVIDIA's SASS), the operand
form (register, constant buffer, 20-bit immediate, 32-bit immediate, or register plus constant
buffer as the third source), the guard predicate, the register fields, constant-buffer index and
byte offset, the immediate (sign-extended where the instruction has a signed immediate) and, for
branch-like instructions, the target relative to the next instruction.

The table in `maxwell_decode.cpp` is NEXUS's own: each row is a (value, mask) pair over the
instruction's top 16 bits (or all 64 bits for IPA's register check and the constant-buffer
target bit of the stack and call instructions), tried from the narrowest mask to the widest.
The encodings themselves are facts about the hardware. A word that matches no row decodes as
`Op::Invalid`: the compiler will report it as an untranslatable instruction, never guess.

Modifiers (rounding, saturation, comparison kinds, data types, and so on) are not yet extracted:
each instruction's translation will read the bits it needs, and its tests will cover them.

### How it is checked

- `tests/test_shader_decode.cpp` (ctest `shader_decode`, 185 checks): known words, each one
  disassembled with envydis first; signed immediates, float immediates, forward and backward
  branches, unknown words, and a name for every `Op`.
- `tools/shader_decode_check.py` (ctest `shader_decode_vs_envydis` when `-DNEXUS_ENVYDIS=` is
  given; CI job `shader-reference` in `nexus-core.yml`): random words, 90 % of them aimed at
  known opcodes, decoded by NEXUS (`shader_dump`) and by envydis. It checks that both name the
  same instruction or both reject the word; for the two-source ALU forms, that the destination,
  first source and second operand (register, constant buffer or immediate) agree; and for direct
  branches, that the targets agree. envydis is run as `-m gm107 -V sm52 -F sm60op`: SM 5.2 plus
  the half-precision instructions, which GM20B has but envydis files under SM 6.0.
- Result on 15 Dec 2026, three seeds of 200,000 words each: no differences. Per run about 87,000
  instructions agree outright, 106,000 agree with envydis flagging bits it expects to be zero,
  6,000 are rejected by both, about 65,000 operand sets and about 140 branch targets match.
- Mutation check: three bugs planted one at a time (constant-buffer index one bit short, the
  immediate's sign bit dropped, FMNMX's rows decoding as FADD) were each reported by the
  differential.

Differences from envydis's printing that the check accounts for, with the reason:

- envydis prints constant-buffer offsets as signed 64-bit values; the hardware field is an
  unsigned byte offset of up to 0xFFFC, which is what NEXUS stores.
- envydis sometimes prints RZ (register 255) as `0x0` and sometimes as `0`.
- Float immediates are printed as the 32-bit (or, for doubles, 64-bit) value whose top bits the
  instruction encodes.

## Shader program header

Every graphics program starts with an 80-byte header (NVIDIA's "Shader Program Header
Specification", open-gpu-doc, MIT; the parser is NEXUS's own): the stage, local memory and
call-stack sizes, geometry shader output topology and vertex count, and which attributes the
program reads and writes. Vertex, tessellation and geometry programs (header type 1) have a
component mask for each input and output attribute vector; pixel programs (type 2) have an
interpolation mode per input component (constant, perspective, screen-linear) and a component
mask per render target, plus sample-mask and depth outputs. A header whose type does not match
its stage, or with an unknown type or geometry topology, is refused with the reason.

`tests/test_shader_header.cpp` (ctest `shader_header`, 2,607 checks) builds random headers
from the specification's tables written as data (field names and widths in table order), so
each position comes from summing widths and not from the parser's constants. Four planted bugs
(two attribute-map offsets, a word-4 field width, a word-0 flag position) were each caught.

## Control flow

`BuildCfg` walks a program from its entry and splits it into basic blocks. Maxwell programs
branch with BRA and also through a per-warp stack: SSY pushes the address where divergent
threads reconverge (SYNC jumps there), PBK pushes a loop exit (BRK jumps there, dropping any
SSY entries above it). For one thread these are ordinary jumps whose targets depend on what
was pushed on the way, so the walk carries the stack and records each block's entry stack and
the stack on each outgoing edge. SPIR-V invocations are single threads, so the resolved jumps
give exactly the per-thread behaviour; reconvergence itself only matters for performance and
for cross-thread operations, which will be handled with those instructions.

A block ends in a fall-through, a jump, a conditional jump (on the guard predicate of its last
instruction), or an exit or kill (each possibly conditional). Instructions guarded by `!PT`
never execute and are skipped.

Refused with the reason and the offset, never approximated: unknown words; indirect jumps
(BRX, JMX); calls, returns and the other stack instructions (CAL, JCAL, RET, PRET, PCNT, CONT,
the long jumps, PEXIT); BRA, SYNC, BRK, EXIT or KIL with a condition-code test other than
"always"; constant-buffer branch targets; SYNC or BRK with no matching entry; targets that are
not instructions (scheduling words, outside the program); and an instruction reached with two
different stacks. Which of these real game shaders need will decide what is added next.

`tests/test_shader_cfg.cpp` (ctest `shader_cfg`, 23 checks) assembles programs with
`tests/shader_asm.h`, a small test assembler whose encodings were checked against envydis:
straight-line code across scheduling words, if/else through SSY/SYNC, a PBK/BRK loop with a
back edge, BRK through an SSY, never-executed and conditional ends, and each refusal. Four
planted bugs (SYNC not popping, BRK requiring PBK on top, no stack-conflict check, no
scheduling-word skip) were each caught.

## IR and translation

The IR (`gpu/shader/ir.h`) keeps the control-flow blocks and holds typed instructions (u1, u32,
f32) in SSA form within each block. Guest registers and predicates are read and written through
GetReg/SetReg and GetPred/SetPred; RZ reads as zero and PT as true, and writes to them are
dropped. An instruction under a guard predicate writes `select(guard, new, old)`, which is
exact because nothing a translated instruction reads can fault. SSY and PBK disappear (the
control-flow analysis resolved them); a block's conditional end carries its predicate value.

`Translate` turns each instruction into IR or adds it to `Program::unsupported` with the
offset, the word and the reason; a program with any unsupported instruction is not run.
Bounded differences are listed in `Program::notes` (today only flush-to-zero, which is not
applied: denormals are kept).

`ir::Run` (`ir_interp.*`) executes a program for one thread on the host. It defines the IR's
semantics in one place and is the reference the generated SPIR-V will be compared against on
lavapipe. Float comparisons follow Maxwell's encoding (less/equal/greater bits plus an
"unordered" bit); FMNMX ignores a NaN operand (IEEE minNum/maxNum); saturation clamps to [0, 1]
with NaN giving 0; MUFU functions are computed exactly (the hardware's are approximations, so
comparisons with them need a tolerance).

### Instruction coverage

Translated now, with the modifiers listed:

| Instruction | Forms | Modifiers translated | Refused for now |
|---|---|---|---|
| FADD, FADD32I | R, C, I, I32 | neg, abs, sat; ftz noted | .CC, rounding modes |
| FMUL, FMUL32I | R, C, I, I32 | neg, sat; ftz noted | .CC, rounding, FMZ, result scale |
| FFMA, FFMA32I | R, C, I, RC, I32 | neg (product and addend), sat, fused rounding | .CC, rounding, FMZ |
| FMNMX | R, C, I | neg, abs, min/max predicate; ftz noted | .CC |
| MUFU | | RCP, RSQ, LG2, SQRT with neg, abs, sat | SIN, COS, EX2 (need RRO), RCP64H, RSQ64H |
| FSETP | R, C, I | all 16 comparisons, neg, abs, AND/OR/XOR with a predicate, both outputs | |
| ISETP | R, C, I | 8 comparisons, signed/unsigned, AND/OR/XOR, both outputs | .X |
| IADD, IADD32I | R, C, I, I32 | neg of either operand | .CC, .X, .SAT, .PO |
| MOV, MOV32I, SEL, LOP32I | all | LOP32I AND/OR/XOR/PASS_B with inverts | lane masks, .CC, .X |
| NOP, BRA, SSY, SYNC, PBK, BRK, EXIT, KIL | | through the control-flow analysis | see "Control flow" |

Everything else is refused with "not translated yet". Next in order: attribute and constant
buffer loads and stores (ALD, AST, IPA, LDC), the remaining integer and logic instructions
(LOP, LOP3, SHL, SHR, BFE, BFI, XMAD, IMNMX, I2F, F2I, F2F, I2I), RRO with SIN/COS/EX2, then
textures (TEX, TEXS, TLD, TLDS, TLD4) and the rest.

`tests/test_shader_translate.cpp` (ctest `shader_translate`, 55 checks) runs one- and
multi-instruction programs through the interpreter against values computed independently in
the test, including a fused multiply-add case that differs from multiply-then-add, NaN cases,
signed and unsigned compares, guard predicates, a PBK/BRK loop and each refusal. Every test word
was disassembled with envydis to confirm the modifier bits mean what the test intends
(`NEXUS_DUMP_WORDS=1` prints them). Seven planted translator bugs (operand modifiers swapped,
RC operand order, predicate outputs swapped, guard ignored, signedness inverted, FFMA split into
two roundings, FMZ accepted) were each caught.

## Optimisation and data flow

`ir::Optimize` (`opt.*`) runs three passes: forwarding of register and predicate values within
a block; liveness of every register and predicate over the control-flow graph (a backward
fixed point, with the stage's outputs live where the program exits) followed by removal of
writes no path reads; and removal of unused values. Exit and kill both keep the outputs live,
which is always correct.

It is checked on random programs (`shader_fuzz -`, ctest `shader_opt_vs_unoptimised`, 20,000
programs): the optimised program must give the interpreter the same registers, predicates and
exit kind as the unoptimised one, with every output live and again with a random subset live
(comparing only those). Four planted bugs (forwarded values not replaced on a write, successors
ignored in liveness, outputs ignored at exit, a conditional branch's target ignored) were each
caught; two further mutants change only how much is optimised, not the results.

## SPIR-V

`EmitSpirv` (`spirv.*`) writes SPIR-V 1.3 directly (opcode numbers from the specification).
Control flow is a dispatch loop: one loop around a `switch` on the block index, which is valid
structured control flow for every graph the analysis accepts; turning it into ordinary
`if`/loop constructs is a later optimisation. The values the IR defines more tightly than
SPIR-V are made exact in the module: negate and absolute value change only the sign bit, shift
counts of 32 or more give 0 (or the sign bit for arithmetic shifts), saturation maps NaN and -0
to +0, and minimum/maximum ignore a NaN operand. The modules ask for denormals, signed zeros,
infinities and NaNs to be preserved (`SPV_KHR_float_controls`), as Maxwell does: a device must
report `shaderDenormPreserveFloat32` and `shaderSignedZeroInfNanPreserveFloat32`.

One looseness remains: `GLSL.std.450 Fma` need not round once. GPUs implement it as a fused
operation, as Maxwell's FFMA is; lavapipe fuses it only in some programs. Emulating a fused
operation on such devices is an open item for the renderer.

Every float add, multiply, fma, divide and min/max carries `NoContraction`, so drivers neither
fuse a Maxwell FMUL with a following FADD nor reassociate. `EmitSpirv` takes a `DenormMode`:
`Preserve` (the default, Maxwell's behaviour), `Flush` (for devices that can only flush), or
`Unspecified` (devices supporting neither request; then denormal behaviour is the driver's, a
difference the renderer must report).

The only entry point so far is a test compute shader: binding 0 is a storage buffer holding
the 256 registers, 8 predicates and an exit word, which the module loads, runs and writes back;
constant buffer *i* is a uniform buffer at binding 1 + *i*. Vertex and fragment entry points
come with the attribute instructions.

### Validation on Vulkan (CI job `shader-vulkan`; software rendering, not GPU hardware)

1. `spirv-val --target-env vulkan1.1` on every module the unit test writes and on 3 × 3,000
   random-program modules from `tools/shader_fuzz` (preserve, flush and lavapipe modes).
2. `tools/vk_shader_run` runs the random programs on Mesa lavapipe (llvmpipe) and compares
   registers, predicates and exit kind with the IR interpreter, bit for bit (a NaN matches a
   NaN). Values the IR leaves undefined are not compared and are counted: NaN bits used by
   integer operations, and the sign of min/max of +0 and -0. A case whose control flow depends
   on such a value is skipped and counted.

Result for `18786d1` (CI run of 15 Dec 2026): 2,941 programs over three seeds, no differences;
about 1,100 register/predicate values per seed not compared; 8,933 modules valid.

lavapipe is not a model GPU, and three of its behaviours are left out of the comparison in
its mode (`shader_fuzz ... lavapipe`), all within what Vulkan allows or observed deviations:

- It supports neither denormal request for 32-bit floats; it flushes at run time but its
  constant folding keeps denormals. Its modules request nothing, and float operations that read
  or produce denormals are not compared there.
- Its `GLSL.std.450 Fma` is fused in some programs and not in others (Vulkan allows either), so
  FFMA results are not compared there.
- It returned +0 for max(-inf, -0) and max(NaN, -0), where SPIR-V gives -0, even with the
  operations marked exact; zero results of min/max are not compared there (to investigate).

What these runs found in NEXUS's compiler, in order: a repeated ArrayStride decoration; no
denormal request (Maxwell keeps denormals, drivers may flush: modules now request
preservation, or flushing on devices that only support that); missing `NoContraction` (drivers
may fuse or reassociate float operations: every float operation now carries it); and the
interpreter's own `fmin`/`fmax` leaving the sign of zero to the C library. The random-program
generator was also made reproducible across C++ libraries and compilers (cases seen in CI can
be rebuilt locally; `NEXUS_FUZZ_DUMP=<case>` prints one in detail).

Not yet validated, and needing real GPUs: that GPU drivers fuse `Fma` as Maxwell's FFMA does;
denormal preservation where the driver reports it; the approximate MUFU functions compared with
the hardware's.

## envydis: reference only

[envytools](https://github.com/envytools/envytools) is a set of reverse-engineered tools and
documentation for NVIDIA GPUs. Its disassembler, envydis, is used here only as an independent
reference to test NEXUS's decoder against.

- Licence: MIT (checked in `COPYING` at the pinned commit: copyright 2013 Marcelina Kościelnicka,
  Ben Skeggs, Martin Peres and other contributors, under the MIT terms).
- Commit: `f102b82381f3f11cee113d16374c87091db039d9` (26 Oct 2023), the repository's head when
  checked on 15 Dec 2026.
- How it is built: in CI, from that commit with its own CMake (`cmake --build build --target
  envydis`; it needs flex and bison). In the development workspace it was built with gcc from
  envydis's, easm's and util's sources, leaving out the flex-generated lexer (envydis never
  parses assembly) and replacing its one entry point with a stub that fails.
- What NEXUS takes from it: test results only. NEXUS does not include, link, wrap or ship any
  envytools code. The decoder's table was written for NEXUS; envydis's output is what it is
  checked against.
- Earlier use (GPU step c): envytools' documentation of the macro processor and surface layouts
  was read as reference (recorded in `THIRD_PARTY_NOTICES.md`).

## Next

1. Attribute and constant-buffer instructions (ALD, AST, IPA, LDC) with vertex and fragment
   entry points.
2. The remaining integer, logic and conversion instructions; RRO with SIN/COS/EX2; textures.
3. The shader cache keyed by code and state, and the hook from the command processor's draw
   path; a structuriser in place of the dispatch loop.

ETA for step D as a whole: about one to two weeks of session time, with differential and
mutation testing at each stage.
