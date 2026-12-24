# NEXUS independent engine: Maxwell shader compiler (GPU step D)

**Step D complete (16 Dec 2026)** for the scope below: integrated with the draw path for all five
stages, documented here, validated on lavapipe (software rendering) and with real compiler output.
What it refuses and what is not yet validated on GPU hardware is listed under "Step D".

Status labels as in `docs/INDEPENDENT_ENGINE_PROGRESS.md`. The shader compiler is being built in
stages; this file describes what exists, not what is planned, except in "Next".

| Part | Status |
|---|---|
| D1 instruction decoder (`gpu/shader/maxwell_isa.h`, `maxwell_decode.cpp`) | Implemented, unit tested, differential tested against envydis, CI verified |
| Shader program header (`gpu/shader/shader_header.*`) | Implemented, unit tested |
| Control flow (`gpu/shader/cfg.*`) | Implemented, unit tested (SSY/SYNC, PBK/BRK, PCNT/CONT, branches to scheduling words) |
| IR, translation, IR interpreter (`gpu/shader/ir*`, `translate.*`) | Implemented, unit tested; instruction coverage below |
| Data-flow optimiser (`gpu/shader/opt.*`) | Implemented; optimised vs unoptimised on random programs (compute, vertex+pixel, with geometry and tessellation) |
| SPIR-V generation (`gpu/shader/spirv.*`): vertex, tessellation control and evaluation, geometry, fragment, test compute | Implemented; spirv-val and random-program differentials on lavapipe in CI (software rendering) |
| Textures (sample, fetch, gather, size, gradients, offsets, depth compare) | Implemented; routing unit tested; differential against a model of Vulkan's sampling rules on lavapipe |
| Local and global memory, atomics; special registers; half precision; XMAD | Implemented (see coverage); differential on lavapipe (global memory through buffer device addresses) |
| Shader cache (`gpu/shader/cache.*`) | Implemented, unit tested (hits, misses, invalidation, persistence, corrupt/stale files, every interface field) |
| Command-processor integration (`gpu/engines.cpp` draw path, `gpu/renderer.h`) | Implemented for all five stages, integration tested with a recording renderer and, since 16 Dec, drawn by the Vulkan renderer on lavapipe (`docs/stage2/RENDERER.md`) |
| Real shader samples (`tests/shader_samples`, CI `shader-samples`) | 13 of 13 UAM-compiled programs translate, SPIR-V valid; locked by a ratchet |

Nothing here has run a game shader yet, and nothing has run on a GPU: every Vulkan result below
is lavapipe (Mesa's CPU rasteriser), which is a check of NEXUS's SPIR-V and of Vulkan semantics,
not of any GPU hardware or driver.

### Step D: what is complete, and what is not

The pipeline from guest program to SPIR-V is integrated with the draw path for every stage, and
checked by unit tests (known cases written against envydis's decoding), random-program
differentials on lavapipe (compute, vertex+pixel, vertex+geometry+pixel,
vertex+tessellation+pixel, textures, global memory), spirv-val, and real compiler output (UAM).
Refused by name, with the reason, so that a game needing them shows a gap and not wrong output:

- Instructions: LOP3 immediate and constant-buffer forms (layout unconfirmed), HSET2/HSETP2 and
  half-precision immediates, CAS/INC/DEC/SAFEADD and 64-bit or float atomics, shared memory
  (LDS/STS) and compute-only instructions, surfaces (SULD/SUST/SUATOM), bindless textures (TEX.B and
  friends), multisample fetch, four-offset gathers, texture level clamps, TXD on 3D/cube,
  8/16-bit global stores, indexed attributes (ALD/AST with a register address), VOTE.
  (Most of these have been added since: the table below is current.)
- Pipeline: vertex program A (VERTEX_CULL_BEFORE_FETCH), geometry output
  streams other than 0, transform feedback, compute dispatch (KeplerCompute).
- Chosen semantics not confirmed on hardware (documented where they are used): FMZ's +0, half
  results above bit 15 of F2F, half-precision operand selections, vertex handles as indices and
  the invocation info as 0, local memory starting at zero.
- Not validated without GPUs: fused FFMA in drivers, denormal preservation, MUFU accuracy against
  the hardware, derivatives, implicit-level sampling, formats other than RGBA32F/D32, filtering.

Formats, samplers (TIC/TSC), addressing modes, the global memory table and vertex/render-target
types are the renderer's (step E); the compiled shader lists what it needs.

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

Translated now, with the modifiers listed (everything else is refused with the reason):

| Instruction | Forms | Modifiers translated | Refused for now |
|---|---|---|---|
| FADD, FADD32I | R, C, I, I32 | neg, abs, sat; ftz noted; other rounding modes done as nearest (noted) | .CC |
| FMUL, FMUL32I | R, C, I, I32 | neg, sat, .FMZ (a zero operand gives +0); ftz noted | .CC, rounding; the result scale (D2, D4, D8, M8, M4, M2) is carried out |
| FFMA, FFMA32I | R, C, I, RC, I32 | neg (product and addend), sat, fused rounding, .FMZ | .CC, rounding |
| DADD, DMUL, DFMA, DMNMX, DSET, DSETP | R, C, I (DFMA: RC) | neg, abs, all comparisons, .BF; other rounding modes done as nearest; needs the device's 64-bit floats | .CC |
| FMNMX | R, C, I | neg, abs, min/max predicate; ftz noted | .CC |
| MUFU | | RCP, RSQ, LG2, SQRT with neg, abs, sat; SIN, COS, EX2 fed by RRO (below) | RCP64H, RSQ64H. SIN/COS/EX2 without an RRO in the same block take the value as RRO leaves it |
| RRO | R, C, I | .SINCOS, .EX2, neg, abs: only as the input of a MUFU SIN/COS/EX2; also under a predicate (24 Dec 2026) | any other reader of its result |
| XMAD | R, I16, C, RC | signed/unsigned halves, .H1 (a, b), .PSL, .MRG, addend .CLO/.CHI/.CBCC | .CSFU, .X, .CC |
| FSETP | R, C, I | all 16 comparisons, neg, abs, AND/OR/XOR with a predicate, both outputs | |
| ISETP | R, C, I | 8 comparisons, signed/unsigned, AND/OR/XOR, both outputs, .X (with the condition codes of the low half) | |
| IADD, IADD32I | R, C, I, I32 | neg of either operand, .PO, .SAT, .CC and .X (condition codes are state: they live across blocks) | both operands negated |
| MOV, MOV32I, SEL, LOP32I | all | LOP32I AND/OR/XOR/PASS_B with inverts | lane masks but 1, .CC, .X |
| NOP, BRA, SSY, SYNC, PBK, BRK, PCNT, CONT, EXIT, KIL | | through the control-flow analysis | see "Control flow" |
| SHL, SHR | R, C, I | .W, signed/unsigned (32 or more: 0 or the sign) | .CC, .X, .BREV |
| LOP | R, C, I | AND/OR/XOR/PASS_B, inverts, .T/.Z/.NZ predicate | .CC, .X |
| LOP3 | R, C, I | any table, .T/.Z/.NZ predicate | .X |
| ISCADD, IMNMX | R, C, I | shift, negates; signed/unsigned min/max | .PO, .XLO/.XMED/.XHI |
| BFE, BFI | R, C, I (BFI: R, RC) | PTX bfe/bfi semantics, signed BFE | .BREV |
| POPC, FLO | R, C, I | invert, signed, .SH | |
| I2F | R, C, I | 8/16/32-bit sources, byte select, signed abs/neg; to f16, f32, f64; 64-bit sources | |
| F2I | R, C, I | f16, f32, f64 to 8/16/32/64-bit, round/floor/ceil/trunc, saturating; NaN to 0, or the lowest integer when one side is 64 bits | |
| I2I | R, C, I | to 32 bits; narrower with .SAT, or keeping the low bits (extended by the result's sign; not confirmed on hardware) | 64-bit |
| F2F | R, C, I | f32: round/floor/ceil/trunc, .SAT; f16 to f32 (low or .H1 half); f32 to f16 nearest even; to and from f64 | |
| IMAD | R, C, I, RC | low product, .HI with equal signedness | .SAT, .X, .CC, .HI mixed |
| SHFL | | every mode, over the device's subgroup (at most 32 lanes); across a quad with quad swaps | |
| FSWZADD | | the second half of a derivative (pixel shaders): fine d/dx, d/dy; any other use by the lane's place in its quad | |
| HADD2, HMUL2, HFMA2, HSET2, HSETP2 | R, C, I (HFMA2: C as b or c), and the _32I forms | per-lane operand selection (both, F32, H0_H0, H1_H1), neg, abs, .SAT, result modes, .BF, .H_AND | FMZ |
| LDG, STG | | 8/16/32/64/128 bits, 32-bit or register-pair (.E) addresses with signed offsets, under a predicate; 8- and 16-bit stores by two atomics, so neighbours are kept | the LDG form with a predicate output |
| ATOM, ATOM.CAS, RED | | 32-bit add, signed/unsigned min and max, and, or, xor, exchange, INC, DEC, F32 add, compare-and-swap | SAFEADD, 64-bit |
| LDL, STL | | 8/16 (signed or not)/32/64/128 bits, register + 24-bit offset; size from the header (or the compute launch); under a predicate | |
| S2R | | thread and block indices (compute), Y direction (graphics, from the viewport state) ; packed thread id; lane id and lane masks (the device's subgroup); helper pixels; all others read 0 (noted) | |
| FSET, ISET, PSETP | R, C, I | all comparisons, .BF, AND/OR/XOR | .CC, .X |
| ALD, AST, AL2P | | vertex shaders: generic attributes, vertex/instance id, position, point size, clip distances, layer, viewport; geometry shaders: per-vertex inputs (vertex register), primitive id, outputs incl. layer and viewport; indexed access to the attributes the header declares; under a predicate | indexed patch attributes |
| ALD/AST (tessellation) | | control: per-vertex inputs (ISBERD handle), per-vertex outputs by output vertex index, patch outputs (levels at 0x000/0x010, attributes from 0x020), outputs read back (.O, .P.O); evaluation: per-vertex and patch inputs, the tessellation coordinate (.O a[0x2F0/0x2F4] with the lane id as vertex) | indexed attributes, patch inputs in control shaders |
| BAR | | SYNC with barrier 0 and all threads (tessellation control) | other barriers, compute |
| ISBERD, OUT | | geometry shaders: vertex handles (modelled as the vertex index), emit, cut, emit-then-cut on stream 0 | other streams, register or constant-buffer streams |
| IPA | | pixel shaders: FragCoord, primitive id, generic inputs per header interpolation, pass/multiply/constant, centroid, at an offset, indexed, .SAT | .SC, indexed at an offset |
| LDC | | 8/16/32/64-bit, index register, .IL/.IS/.ISL (a register chooses the buffer), out of range reads 0 | |
| DEPBAR | | (no effect for one thread) | |
| TXD, TXD.B | | 1D/2D and 2D arrays, explicit gradients, offsets (in the layer register's upper half) | 3D and cube (nouveau emulates those with TEX) |
| TEXS | | 14 modes (1D/2D/3D/cube/2D array, implicit/zero/explicit level, depth compare), component selections, two destinations, half results | |
| TLDS | | 1D/2D/3D, 2D array, level zero or explicit, offsets, multisample | |
| TLD4S | | 2D gather, component, depth compare, offset, half results | |
| TEX, TEX.B | | 1D/2D/3D/cube, arrays, implicit/zero/bias/explicit level, depth compare, mask, offsets (not cube); .B: a handle in a register (below) ; LBA and LLA as bias and level | offsets on a cube |
| TLD, TLD.B | | 1D/2D/3D, arrays, level zero or explicit, mask, offsets, multisample, texture buffers | .CL, cube |
| TLD4, TLD4.B | | 2D/cube gather, arrays, component, depth compare, mask, one offset or four (PTP: four gathers) | |
| TXQ, TXQ.B | | dimensions (width, height, depth/layers, levels), also of a texture the program does not sample | other queries, components the texture does not have |
| TMML, TMML.B | | the computed and the used level of detail, 8.8 fixed point | outside pixel shaders |
| SULD, SUST | | formatted (16 formats) and raw (8 to 128 bits, .BA), 1D/2D/3D, arrays, buffers | compressed and depth formats |
| SUATOM, SURED | | 32-bit add, min, max, inc, dec, and, or, xor, exchange, compare-and-swap | 64-bit; SURED types other than U32 (their field is not documented) |
| BRX | | a jump table in a constant buffer whose index is limited by IMNMX or ISETP | other indirect jumps |
| IADD3, IMUL, IMUL32I, IMAD32I, IMADSP, ISCADD32I, LEA, LEA.HI, SHF, PRMT, ICMP, FCMP, FCHK, P2R, R2P, PSET, CSET, CSETP | as the hardware has them | the fields envydis names | listed in translate.cpp |
| VOTE, MEMBAR, CCTL | | VOTE.ALL/ANY/EQ to a predicate, over the device's subgroup ; the mask of the threads (devices whose subgroups have at most 32); VOTE.VTG left out | |

| VADD, VABSDIFF, VMNMX, VSET, VSETP, VMAD | | byte, half and word operands, the second operation (merge, add, min, max), VMAD's scaling | negated operands, .SAT of 32-bit operands and of VMAD, mixed signs with an unsigned word |

Still refused: VSHL, VSHR, VABSDIFF4 and the modifiers in the last
column. (IDP is not an instruction of this GPU: envydis lists it for SM60.)

**What the Lichii shader compiler takes and NEXUS refused** (24 Dec 2026). That compiler has run most games, so its list of refusals
(`src/shader_recompiler/frontend/maxwell`, GPL-3.0; read for the facts, no code taken) was compared with this one. Since then:

- a comparing sample read as a vector gives the result three times, then 1 (TEX, TEXS);
- `IADD3.RS` shifts the 33-bit sum; a MOV with lane mask 1 moves the register; SAM and RAM do nothing;
- a formatted store of some components takes them from one register after the other and writes the others as zero;
- a pixel program can read the primitive id (0x60), and an attribute its header does not declare (as its vector's others, or with perspective);
- local memory in a program that declares none reads as 0, and stores to it are dropped.

None of these is confirmed on hardware. XMAD's .X, .CC and .CSFU, RCP64H, RSQ64H, VSHL, VSHR and VABSDIFF4 are refused by both, so games do not seem to need them.

**Vertex programs A and B** (23 Dec 2026): when pipeline slot 0 is on, its program is put in front of
the vertex program (`ir::Join`): where A exits, B begins, with A's registers and outputs. That the two
share registers is what other emulators' authors found with games; it is not confirmed here on
hardware. Both must use the same constant buffer group.

**Effects under a predicate** (22 Dec 2026): stores, atomics, attribute writes and OUT under a
guard are instructions with a condition (`Inst::guarded`): a branch in SPIR-V, no effect and a
result of 0 when it fails.

**Functions and jump tables** (22 Dec 2026): code reached with several reconvergence stacks (a
function called from several places) gets a copy of its blocks for each stack, at most 128. A
`BRX` is resolved when the program is analysed: the control-flow analysis finds the table's
place and length in the instructions before it, reads the table from the constant buffer, and
the words it read are part of the compiled program's key (`StageInterface::constants`).

**Texture handles in registers** (22 Dec 2026): the .B forms take the handle from a register. The
compiler follows it back to the constant buffer word it was copied from
(`TraceCbufWords`), and that word's place becomes the texture's name (`kHandleInCbuf`). The
renderer reads the handle there for every draw. Since 23 Dec 2026 a handle may also be put together
from up to four such words, each masked and shifted, with OR (engines that keep textures and samplers
apart): `HandleExpr`, evaluated by the renderer.

**Arrays of textures** (23 Dec 2026): when the word's offset is an unknown index times a stride plus a
constant, every element becomes a texture of its own (as many as a mask on the index allows, else 32).
The program compares the handle it read with the elements' words and switches to the one that is equal,
so nothing has to be known about the index. Implicit levels are computed before the switch, since the
threads of a quad may take different elements. An element whose header cannot be read or is of another
kind (dimensions, layers, samples) is left out (`StageInterface::texture_absent`) and gives zeros.
Limits: elements past the 32nd of an array whose index is not masked give zeros too; two indices in one
handle, arrays of storage images, and handles from other memory are refused.

**Storage images** (22 Dec 2026): image instructions become global memory accesses. The program
computes the texel's address in the image's own layout, block-linear or pitch, from a record of 16
words that the renderer fills from the texture header (`gpu/storage_image.h`); the format and
whether the image is block-linear are compiled in. So a store lands in guest memory where the
Switch would put it, and accesses of another size, atomics, copies, later launches and draws all
see it. Formatted loads and stores convert in the program: normalised values exactly as a
division, halves to nearest even, integers clamped to the component's range (assumed). Loads
outside the image give 0, stores and atomics there are dropped. Formatted accesses to sRGB images do not convert, and a header's
order of components is ignored (both told). An image that NEXUS cannot use reads as zeros, told.

Global memory: the program sees guest GPU addresses. The SPIR-V reads a translation table (a
storage buffer at StageInterface::global_table_binding; since 16 Dec 2026, cache format 14):
- the layout is a uvec4 header (range count), then a runtime array of u64: the scratch address,
  then guest base, size and host device address per range, sorted by base;
- it is searched by binary search, with no fixed number of ranges;
- memory is accessed through buffer device addresses (SPV_KHR_physical_storage_buffer, Int64;
  the device needs bufferDeviceAddress and shaderInt64).

The renderer fills the table (`gpu/vk/global_memory.h`): with every GPU mapping in place when the
device can import host memory, otherwise with copies of the mappings that traced base pointers
point into. An address in no range goes to the scratch area: loads and atomics there give 0, and
stores there are dropped. The hardware would fault; NEXUS does not model that. Atomics use device
scope and relaxed ordering.

Half-precision pairs: lane 0 is bits 15:0 and lane 1 bits 31:16; each lane is computed in single
precision and rounded once to half (nearest even), which is exact for add and multiply; for FMA
it can round twice in rare cases where the hardware rounds once. The operand selections and result
modes follow envydis's names for the fields and are not confirmed on hardware; nor is the packing
of immediates (nine bits and a sign for each lane, the low lane's in the lower bits).

Geometry shaders follow nouveau's code shape: the output handle starts at 0 in a register; inputs
are read with ALD giving ISBERD's handle for vertex index k as the vertex register; outputs with
AST giving the current output handle; OUT.EMIT/CUT return the next handle. NEXUS models a handle
as the vertex index (inputs) or a counter (outputs), which is exact for programs that only pass
handles between these instructions. nouveau computes ISBERD's operand as (invocation info & 0xff)
x (invocation info >> 16 & 0xff) + vertex index (S2R 0x1d); NEXUS reads the invocation info as 0
so that this gives the index (noted per program; a program using the info otherwise would be
translated wrongly). SPIR-V: the Geometry execution model with the input primitive
from the draw (StageInterface::geometry_input_vertices), output topology, vertex count and
invocations from the header; per-vertex inputs are arrays (an out-of-range vertex index reads the
last vertex).

Tessellation also follows nouveau's code shape (Mesa, MIT; read in UAM's copy): control shaders
read input vertex k through ISBERD's handle, write output vertex k with the index itself as the
vertex register (normally the invocation id from S2R 0x11), write patch attributes with .P
(tessellation levels at 0x000-0x014, patch attribute N at 0x020 + 16N, UAM's nv_attributes.h)
and synchronise with BAR.SYNC; evaluation shaders read the tessellation coordinate as output
attributes 0x2F0/0x2F4 with the lane id as vertex. NEXUS allows the lane id only in that role.
SPIR-V: input arrays of 32 (gl_MaxPatchVertices), control outputs as arrays of the header's
output vertex count, levels as TessLevelOuter/Inner, patch attribute N at Location 31 - N
(collisions with per-vertex locations are refused). The evaluation domain, spacing, winding and
point mode are draw state (StageInterface). The IR interpreter runs one invocation at a time
(a barrier is a no-op there), so reading another invocation's outputs is only checked on a GPU.

Local memory starts at zero in NEXUS (the hardware leaves it undefined); accesses beyond the
declared size read 0 and are dropped. The front-face input (a[0x3FC]) reads all ones when the
primitive is front-facing and zero otherwise (nouveau converts it to a float as -(face | 1)).

Semantics chosen where the hardware's are not documented (each to be confirmed on hardware):
.FMZ gives +0 for a zero operand (the sign is not documented); F2F to half writes zeros above the
16-bit result. Derivatives are the pattern nouveau emits for DFDX/DFDY (SHFL.BFLY lane xor 1 or
2 with bound 0x1c03, then FSWZADD 0x99 or 0xa5: SUB/SUBR per quad lane), translated as SPIR-V
fine derivatives when the source does not change between the two. PCNT pushes a continue point; CONT pops what is above it and the entry and jumps there
(nouveau places PCNT at the loop head, targeting itself).

RRO with MUFU: RRO's output is a range-reduced value in a format the hardware does not document;
compilers emit RRO immediately before MUFU.SIN/COS/EX2. NEXUS translates the pair as sin, cos or
exp2 of RRO's input and refuses a program where anything else reads RRO's result.

### Shared memory (compute)

LDS, STS and ATOMS (32, 64 and 128-bit loads and stores; atomic add, signed and unsigned
min/max, and, or, xor and exchange on 32 bits) are translated for compute programs whose
launch declares shared memory (`Translate(..., shared_memory_bytes)`).

- Encodings: LDS/STS have the size in bits 48..50 and the address as ra plus a 24-bit offset
  at bit 20. ATOMS has the operation in 52..55, the type in 28..29, the value in rb, and a
  22-bit offset in words at bit 30.
- Sources: nouveau's GM107 emitter as copied in UAM, checked with envydis. Facts only, no code.
- IR: LoadShared, StoreShared and SharedAtomic on byte addresses (32-bit words). Outside the
  declared size, reads give 0 and writes are dropped.
- SPIR-V: a Workgroup array of exactly the declared size (since 16 Dec 2026; cache format 13).
  Out-of-range stores and atomics are skipped by a branch (an atomic there returns 0), and
  out-of-range loads read word 0 and give 0. Before, a spare word took those accesses, so a
  launch declaring all of the device's `maxComputeSharedMemorySize` could not run.
- BAR.SYNC in compute programs becomes a workgroup barrier with workgroup memory semantics.
- Refused: 8- and 16-bit LDS/STS, ATOMS increment and decrement (they wrap), 64-bit ATOMS,
  ATOMS.CAS, and shared memory outside compute.

### Textures

A texture instruction names a 13-bit handle; the image and sampler behind it come from the
texture constant buffer (TIC and TSC indices), which is the renderer's to resolve (step E). The
IR records each operation (kind, dimension, array, depth compare, level mode, handle) and the
image type each handle needs; a handle used as two different types (2D and 3D, with a depth comparison and without)
is a texture for each, read from the same word (`kHandleKind`, since 24 Dec 2026; elements of an array of textures: still refused). In SPIR-V each
handle is a combined image and sampler at the texture binding base plus its rank among the
program's handles. Results are four floats. For handles that `StageInterface::texture_kind` names as integer (the
3D engine reads this from the bound texture's header), the image has a signed or unsigned
integer sampled type, and the integer texels are bitcast into the result registers.

Register layouts. Scalar forms (TEXS, TLDS, TLD4S): sources fill ra; when there are three or
more, ra and ra+1, then rb and rb+1 (TLDS for 2D arrays: layer in ra, x and y in rb, rb+1). The
first two results go to rd, rd+1, the others to the register at bits 28..35 and the next; the
component tables are envydis's. Vector forms (TEX, TLD, TLD4, TXQ): ra, ra+1, ... hold the layer
(arrays) and the coordinates; rb, rb+1, ... the level or bias and the depth reference; results
are the masked components, packed from rd. The layer is an integer in the low 16 bits. These
layouts come from nouveau's Maxwell code generator (Mesa, MIT; read in UAM's copy at commit
5a5afc2, `nv50_ir_ra.cpp` `handleScalarTexGM107`, `nv50_ir_lowering_nvc0.cpp` `handleTEX`): its
register constraints are what the hardware requires; the facts only, no code. Checked: each
encoding with envydis, the routing by known cases (`test_shader_textures`, 70 checks).

Offsets: one register in the operand list between the level and the depth reference, with
signed 4-bit fields (x, y, z) or, for gather, 8-bit fields (nouveau's handleTEX); TXD keeps them in
the upper half of the layer register. Vulkan allows register offsets only on gathers: an offset
the translator can see was set from a constant earlier in the same block (compilers load it just
before) becomes ConstOffset; a register offset on a fetch is added to the coordinates; on a gather
it is the Offset operand (ImageGatherExtended); on sampling it is refused.

Levels: an implicit level outside pixel shaders (no derivatives) is sampled at level 0 and noted;
a bias outside pixel shaders is refused. Implicit-level sampling inside the dispatch loop relies
on all invocations of a quad following the same blocks, as on the hardware.

Depth output: the register after the sample mask's, that is 4 x (enabled colour targets) + 1,
whether or not the sample mask is written (nouveau's output assignment for Kepler and later, in
UAM's `compiler_iface.cpp`, which states the rule). Emitted as FragDepth with DepthReplacing.

Texture differential (CI, `shader-vulkan`): `shader_tex_fuzz` generates programs of texture
instructions on six fixture textures (2D with levels, 2D array, 3D, cube, depth, 1D;
`tools/tex_fixture.h`) with coordinates at texel centres and whole levels, runs them on the IR
interpreter against a model of Vulkan's sampling rules, and `vk_texture_run` runs their SPIR-V on
lavapipe with real images bound. This checks NEXUS's SPIR-V for textures (bindings, coordinates,
layers, levels, cube faces, gather order, depth comparison, destinations) on a software
renderer; filtering, LOD computation from derivatives and formats other than RGBA32F and D32 are
not covered, and nothing here is GPU hardware.

### Real shader samples (`tests/shader_samples`)

13 GLSL sources written for NEXUS are compiled by UAM (devkitPro's deko3d shader compiler, zlib
licence, built in CI at commit 5a5afc2) into real Maxwell binaries in the CI job
`shader-samples`, translated there, and checked against `expected.txt`: a ratchet, failing when
a program expected to translate does not. No game or firmware code is involved. The compiled
binaries stay in CI (the development workspace cannot download CI artifacts).

### Graphics interface

Attribute addresses (bytes): tessellation factors 0x000 + 4i, primitive id 0x060, layer 0x064,
viewport 0x068, point size 0x06C, position 0x070-0x07C, generic attribute i at 0x080 + 16i,
colours 0x280 (back 0x2A0), clip distances 0x2C0-0x2DC, point sprite 0x2E0, fog 0x2E8,
tessellation coordinate 0x2F0, instance id 0x2F8, vertex id 0x2FC, texture coordinates 0x300 +
16i, front face 0x3FC (pixel). Derived from the shader program header's attribute order (one bit
per 32-bit attribute) and confirmed against nouveau's `nvc0_shader_input_address` (Mesa, MIT;
the facts only).

Pixel inputs: the header gives each generic component's interpolation. Maxwell interpolates
perspective components as attribute/w in screen space and programs multiply by w themselves
(IPA.PASS a[0x7C], MUFU.RCP, IPA.MULTIPLY), so NEXUS reads such a component as the Vulkan
perspective-correct value times FragCoord.w (= 1/w); screen-linear ones as NoPerspective;
constant ones as Flat bits. This is a derivation from the program pattern, to be confirmed
against hardware.

Pixel outputs: colour components of render targets with all four components enabled occupy
consecutive registers from R0, in render-target order, skipping disabled targets (nouveau: the
hardware skips unallocated slots); the sample mask follows, and depth after it (see "Textures").
A target with only some components enabled still takes four registers, as the Lichii shader compiler reads them (not
confirmed on hardware). Depth output: see
"Textures" below for its register.

## Integration with the command processor

The Maxwell 3D engine handles BEGIN / DRAW_VERTEX_ARRAY / END and the packed
DRAW_VERTEX_ARRAY_BEGIN_END_INSTANCE_FIRST/SUBSEQUENT draws, and records
BIND_GROUP_CONSTANT_BUFFER per binding group. On a draw it reads each enabled pipeline stage's
program from GPU memory (SET_PROGRAM_REGION_A/B plus SET_PIPELINE_PROGRAM(j): the 80-byte
header, then the code up to the end the control-flow analysis reaches), compiles it through the
shader cache and passes a `DrawCall` (topology, vertex range, instance, compiled stages, constant
buffers) to the `Renderer` interface. All five stage types are compiled: vertex, tessellation
control and evaluation (domain, spacing, winding and point mode from SET_TESSELLATION_PARAMETERS),
geometry (its input primitive from the draw's topology, or the evaluation stage's output) and
pixel. Each compiled shader lists what the renderer must provide: its texture handles with their
image types, whether it accesses global memory, its local memory. A program NEXUS cannot
translate, vertex program A, a geometry program on quads, split BEGIN modes, indexed draws and the
absence of a renderer each stop the channel with a gap naming them. Vertex input and colour output
types come from the vertex attribute and colour-target formats (integer formats are integer
inputs and outputs; since 16 Dec, cache format 6, which also records the constant buffers and
input slots a program reads). Texture descriptors (TIC/TSC), the global memory table and the
patch size are the renderer's (`docs/stage2/RENDERER.md`).

`tests/test_gpu_draw.cpp` (26 checks) drives this with pushbuffers and a recording renderer.

## Shader cache

Entries are keyed by the exact guest bytes, the stage, the stage interface, the compiler version
(`kShaderCompilerVersion`), the denormal mode and the device; a hit also compares the stored
bytes, so a collision costs a miss, never a wrong shader. Refusals are cached with their reason.
The cache file is versioned and every entry checksummed: a file from another compiler version,
denormal mode or device is rejected with the reason, and a corrupt or truncated entry stops the
load. `tests/test_shader_cache.cpp` (22 checks).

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

3. `tools/shader_fuzz_graphics` and `tools/vk_graphics_run`: random vertex + pixel shader pairs
   (two uint4 vertex inputs, three generic varyings through random constant, perspective or
   screen-linear interpolation, KIL, two uint render targets) drawn as one point through a
   Vulkan graphics pipeline; the pixels are compared with the interpreter running the pair. A
   killed pixel must keep the clear value. The first run found nothing in the compiler; its only
   differences were -0 read through interpolation and returned as +0 (Vulkan does not define the
   sign there), now not compared. Result for `24cce02`: 934 pairs over two seeds drawn, no
   differences; all vertex and fragment modules valid.

Latest results (CI run for `312be99`, 16 Dec 2026; lavapipe, software rendering): compute,
2,978 programs over three seeds with XMAD, IMAD, FMZ, half conversions and pairs, MUFU with RRO,
carry chains, local and global memory and atomics: no differences (about 1,000 values per seed
not compared, undefined bits); vertex+pixel, 968 pairs: no differences; textures, 800 programs on
the fixture textures: no differences; all modules valid. Geometry and tessellation draws (CI
run for `07b35fa`): 376 vertex+geometry+pixel and 370 vertex+tessellation control+evaluation+pixel
random cases drawn, no differences, all 2,608 modules valid.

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

Step E (the Vulkan renderer) consumes these shaders. Compiler work that remains is driven by
what games and step E need: the refusals above (surfaces and compute first), a structuriser in
place of the dispatch loop (performance, measured on GPUs), and hardware confirmation of the
chosen semantics.
