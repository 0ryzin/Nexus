# NEXUS independent engine: Maxwell shader compiler (GPU step D)

Status labels as in `docs/INDEPENDENT_ENGINE_PROGRESS.md`. The shader compiler is being built in
stages; this file describes what exists, not what is planned, except in "Next".

| Part | Status |
|---|---|
| D1 instruction decoder (`gpu/shader/maxwell_isa.h`, `maxwell_decode.cpp`) | Implemented, unit tested, differential tested against envydis, CI verified |
| Shader program header (`gpu/shader/shader_header.*`) | Implemented, unit tested |
| Control flow (`gpu/shader/cfg.*`) | Implemented, unit tested |
| IR, data flow | Designed |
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

1. IR and data flow over registers and predicates; the SPIR-V emitter will start from a
   dispatch loop over blocks (always valid structured control flow) before a structuriser.
2. SPIR-V generation for the ALU, memory and texture instructions in the order games need them,
   with `spirv-val` on every generated module in CI; an explicit report for anything not
   translated.
3. Optimisation passes, the shader cache keyed by code and state, and the hook from the command
   processor's draw path.

ETA for step D as a whole: about one to two weeks of session time, with differential and
mutation testing at each stage.
