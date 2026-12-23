# NEXUS dynamic recompiler (stage 3)

`engine/nexus/jit/`: original NEXUS code. No upstream JIT is used or wrapped.

## Pipeline

guest instruction words → `cpu::Decode` (the interpreter's decoder) → `TranslateA64` (NEXUS IR) →
`FoldConstants`, `RemoveRedundantState`, `EliminateDeadCode` → `Validate` → `CompileX64` or `CompileA64` (the host's) →
`ExecArena` (W^X code memory) → block cache (guest PC → host code).

`jit::Jit` has the interpreter's contract: the same `cpu::State`, `Run(max_steps)` / `Step()`,
the same `HaltInfo` for every halt, and the same instruction counts. The kernel can therefore
select it per run (`KernelOptions::use_jit`, `nexus_run --jit`). Runs are then identical to
interpreter runs, scheduling included.

## IR (`jit/ir.h`)

**Shape.** A block is a list of SSA instructions; operands refer to earlier instructions.

**Values and types.**
- Values are 64-bit host words.
- `I32` values are always zero-extended, as AArch64 W writes are.
- Operations take their width from the result type (`I32` or `I64`).

**Guest state.**
- Access is explicit and in program order: `GetX`/`SetX`, `GetSP`/`SetSP`, `GetNZCV`/`SetNZCV`
  (packed N:Z:C:V in bits 3..0) and `SetPC`.
- At every point that can stop a block (a memory access, an interpreter fallback, an exit),
  the `State` in memory is exactly what the interpreter would hold.

**Instruction boundaries.** `GuestInst` markers delimit guest instructions. A fault or halt
reports the right PC and instruction count; a store to translated code leaves the block at the
next boundary.

**Flags.**
- `AddF`/`SubF`/`AdcF`/`SbcF`/`LogicF` produce a value; `Nzcv(v)` reads that operation's flags.
- `CondHolds(cond, nzcv)` evaluates a condition through a 16-bit truth table per condition code
  (`kCondTable`).

**Memory.** `Load`/`Store` are 1/2/4/8 bytes and zero-extending; sign extension is a separate op.
They may fault.

**Fallback.** `Interp` runs the current guest instruction on the embedded interpreter, from
inside the block. Any instruction without a native translation uses it, so every block is
complete. Each fallback is counted (`JitStats::interp_fallback_insts`).

**Arithmetic edge cases.** `UDiv`/`SDiv` follow AArch64: x/0 = 0 and INT_MIN/-1 = INT_MIN. The
back end never executes an x86 division that would trap.

**Validator** (`Validate`) checks:
- operands are defined earlier and produce values;
- types are present;
- the block ends with `Exit` and covers at least one guest instruction;
- memory accesses and fallbacks come after a `GuestInst`.

**Passes.** All of them preserve every observable `State`:
- **`FoldConstants`:** constant folding and identities.
- **`RemoveRedundantState`:** forwards known register values; removes a `SetX`/`SetNZCV` that
  is overwritten later with no possible exit and no read in between.
- **`EliminateDeadCode`.**

## Natively translated (AArch64)

- **Data processing:**
  - ADR/ADRP;
  - ADD/SUB (immediate, shifted, extended) incl. flag setting;
  - logical (immediate, shifted) incl. ANDS and BIC/ORN/EON;
  - MOVZ/MOVN/MOVK, SBFM/BFM/UBFM, EXTR, ADC/SBC(S), CCMP/CCMN;
  - CSEL/CSINC/CSINV/CSNEG;
  - UDIV/SDIV and LSLV/LSRV/ASRV/RORV;
  - MADD/MSUB/SMADDL/SMSUBL/UMADDL/UMSUBL/SMULH/UMULH.
- **Branches:** B, BL, B.cond, CBZ/CBNZ, TBZ/TBNZ, BR/BLR/RET.
- **Loads and stores (integer registers):** immediate (all index modes), register offset, pairs
  (incl. LDPSW), literal; hints and barriers.

- Since 22 Dec 2026 also: 128-bit loads and stores (each all or nothing), LDXR/STXR/LDAR/STLR and CLREX, CLZ/CLS/
  RBIT/REV forms, the thread pointers, and floating point and SIMD (next section).

Everything else runs through `Interp`: exclusive pairs, other system registers, CRC32, some structure stores
and loads of bytes and halfwords (ST2-ST4, LD3), and what the next section leaves out. That is a performance gap, not a correctness gap.

## Floating point and SIMD (`jit/simd.h`, since 22 Dec 2026)

Moves between registers (FMOV, FCSEL, UMOV, SMOV, DUP to a scalar) are ordinary IR. Every other instruction is one
IR operation (`Simd`, `SimdIn`, `SimdOut`) that works on the V registers in the `State`.

**ARM64 hosts** run the instruction itself with its registers renamed, under the guest's own FPCR.

**x86-64 hosts** with AVX2 and FMA (checked at run time; others interpret):
- Taken: scalar and vector arithmetic, FMA, minimum and maximum, comparisons, conversions, rounding, most integer
  SIMD (add, subtract, multiply, shifts, comparisons, permutes, table lookups, widening and narrowing).
- Results are the interpreter's, bit for bit. Where x86 differs from ARM (which NaN is returned, conversions that do not
  fit, infinity times 0 in FRECPS and FRSQRTS), a comparison finds out first and the interpreter runs that
  instruction.
- Only for FPCR 0, the default. Blocks entered with another FPCR are kept apart and interpret their floating point.
- Since 23 Dec 2026 also: saturating forms (an instruction in which something does saturate goes to the interpreter, which
  sets FPSR.QC), halving and rounding ones, reciprocal estimates (the architecture's tables, read with a gather), pairwise
  and across-vector operations, widening by an element, TBX, bytes multiplied, conversion to fixed point.
- Not taken yet: shifts by a register that round or saturate, half precision, cryptography, FMULX, the scalar forms of
  the saturating instructions.

**Exception flags** collect in the host's status register and move to FPSR when generated code is left or the
interpreter is called. One known difference on x86-64: FPSR.UFC stays clear when a result that is tiny before
rounding becomes the smallest normal number.

**Tests.** `jit_check --simd`: random floating-point and SIMD programs on NaNs, infinities, zeros, subnormals and integer
limits, compared with the interpreter in every register and flag. 3.4 million instructions on x86-64 (30 runs of
72,000 differed in the underflow flag alone) and 1.7 million of the ARM64 code in the simulated host: no other difference.

## AArch32 front end (`jit/a32_translate.cpp`)

A32 and T32 code is translated into the same IR, so the passes, back end, TLB and block cache are
shared. One `Jit` per process serves both execution states: it owns the A64 interpreter and an
`A32Interpreter` that work on one shared `State`, and picks the front end from `State::aarch32`
and `State::thumb` at every block boundary.

**Validity.** Every instruction is first classified by the reference interpreter (`ClassifyArm` /
`ClassifyThumb`). Only encodings it accepts are translated natively, so UNDEFINED and
UNPREDICTABLE handling is exactly the interpreter's.

**Native forms.** All integer instructions that compilers use in both instruction sets: data processing with every kind of
operand, multiplies (long, halfword and dual ones, too), division, bit fields, extension, reversal, SSAT/USAT, single,
dual and multiple loads and stores with every addressing form, PUSH/POP, the exclusives and acquire/release forms,
barriers, the thread ID registers, and every branch: BX/BLX, TBB/TBH, and data processing, LDR, LDM and POP to the PC.

**Conditions.** A conditional instruction with simple results chooses between old and new values (`Select`). One that
accesses memory, or has other effects, is passed over: `SkipUnless` jumps to the instruction's `SkipEnd`. No value made in
between may be used after it (`Validate` checks that), and the redundancy pass keeps only what held before.

**Rare cases stay with the interpreter.** `InterpIf` runs the instruction there instead of the code that follows, when a
condition known before its first effect holds: an LDM or STM that is misaligned or crosses a page (so a fault has the
interpreter's address and nothing is half done), a misaligned exclusive, a branch to an ARM address with bit 1 set.

**Fallbacks.** The parallel add/subtract group, SEL, USAD8, the saturating QADD group, CRC32, MRS/MSR, most of CP15 and what the
next paragraph leaves out run on the A32 interpreter from inside the block. After a fallback the block continues only when the PC is
the next instruction, the state is unchanged and CPSR.IT is what the block expects; otherwise it leaves.

**IT blocks.** Blocks are entered only outside IT blocks. An IT instruction and the one to four instructions it governs are
translated together, each with its condition; CPSR.IT is stored before anything that can stop, so a fault in the middle
leaves the interpreter's state (it then runs the rest of the IT block). When they do not all fit in the block (its length
limit, the end of the page), the IT instruction ends it.

**Computed branches** look up the next block in generated code, as AArch64's do, with the key made from the PC and the
Thumb bit.

**Block keys.** AArch32 keys are the PC plus bit 62 (AArch32) and bit 61 (Thumb), so the same
bytes executed as A32 and as T32 have separate translations. An AArch64 PC with any of bits 63..61
set is never looked up; the interpreter reports the fetch fault.

**Verification.**
- `jit_check --a32` / `--t32` (ctests `jit_a32_vs_interpreter`, `jit_t32_vs_interpreter`) run
  random classifier-validated programs: branches, IT blocks, interworking returns and every
  instruction class. They compare halts, State (including T/IT/Q/GE), instruction counts and
  memory in all 3 modes.
- `test_jit` has A32/T32 interworking with the same bytes in both states, IT blocks at every
  budget, and A32 self-modifying code.
- The guest suite runs on the JIT (`guest_kernel_{arm,thumb}_jit`) and is identical to the
  interpreter run (`guest_{arm,thumb}_jit_same_as_interpreter`).
- Mutation checks: 16 of 16 planted front-end bugs were caught. Two of them (ThumbExpandImm) were
  first missed because the random T32 generator never produced `11110` first halfwords; the
  generator was fixed.

**Floating point and Advanced SIMD (`jit/a32_translate_fp.cpp`).** Transfers, immediates, VMOV/VABS/VNEG, VSEL, loads and
stores (VLD1-VLD4 and VST1-VST4 with words; VLD2 and VLD4 with any element) are ordinary IR. Arithmetic is the AArch64
instruction that computes the same, on AArch32's registers: a `SimdForm` (`simd.h`) says how wide each operand is, and only
the destination's own bytes are written. The two instruction sets number Advanced SIMD operations alike, so most of the
translation is moving fields. What has no AArch64 counterpart is spelled out: VMLA and VMLS round the product, VRECPS and
VRSQRTS too, VTRN/VUZP/VZIP write both registers.
- Scalar (VFP) code follows FPSCR as AArch64 code follows FPCR: on x86-64 natively for FPSCR 0 only.
- Advanced SIMD arithmetic has the "standard FPSCR" (subnormal numbers are zeros, default NaN). ARM64 hosts switch FPCR
  around the instruction. x86-64 code sends subnormal operands and results, and products that may be tiny (by the sum of
  the exponents), to the interpreter, so results and flags stay exact.
- VMSR ends the block.
- `jit_check --a32-fp` and `--t32-fp` test it like `--simd`: 600,000 random programs on x86-64 and 60,000 in the simulated
  ARM64 host during development, no difference left but the underflow flag.

**Not yet native.** Half precision, SHA and AES, VLD3 and VST2-VST4 of bytes and halfwords, VRSHL and VQSHL by a register.

## x86-64 back end (`jit/x64_backend.cpp`, `jit/x64_emit.cpp`)

**Encoder.** NEXUS's own. Every encoding (about 185,000 forms) is compared byte-for-byte with LLVM's
assembler (`tools/x64_check.py`, ctest `x64_encoder_vs_llvm`).

**Code shape** (rewritten 22 Dec 2026).
- RBX is the guest `State`, R12 the `JitContext`; RAX, RCX and RDX are scratch. Values live in the other
  registers: caller-saved ones when no helper call happens in between, callee-saved ones across a call, then
  stack slots. Windows x64 and System V differ only in which registers are which.
- Constants have no register: they become immediates or are made where they are used.
- Comparisons and the conditions read from them are fused (see "Plan" below).
- **Inline software TLB** (256 read + 256 write entries in `JitContext`), filled by the helpers from
  `GuestMemory::HostPage`. A page with translated code never gets a write entry, so stores to code stay on the
  watched path. Translating code on a page drops the page's write entry, and invalidation, unmap and protect
  flush the page's entries. The helper calls are placed after the block's code.
- **Pre-decoded fallbacks:** interpreter fallbacks run the instruction decoded at translation time
  (`Interpreter::ExecuteDecoded`). The decoded forms live in a pool that is freed only with the code arena.

**Host support.** x86-64 (Windows, Linux) and ARM64 Linux. On any other host `Jit::HostSupported()` is false,
`Run` steps the interpreter and the JIT tests report skipped.

## ARM64 back end (`jit/a64_backend.cpp`, `jit/a64_emit.cpp`; since 22 Dec 2026)

Original NEXUS code for ARM64 Linux hosts; the front ends, passes, caches and helpers are shared.

**Encoder.** Every form (about 90,000 instructions, with every logical immediate) is compared with LLVM's
assembler; constants are checked by evaluating their sequences (`tools/a64_check.py`, ctest
`a64_encoder_vs_llvm`).

**Code shape.**
- X19 is the guest `State`, X20 the `JitContext`. Values live in X9–X15, or X21–X28 across a helper call, then in
  stack slots. X18, the platform register, is not touched.
- Constants have no register: they become immediates, the zero register, or are made where they are used.
- Guest and host arithmetic agree (division, carries, zero-extended 32-bit results), so most IR operations are one
  instruction, and flags come straight from NZCV.
- The software TLB's fast path is inline. The helper calls are placed after the block's code.
- `ExecArena` cleans and invalidates the instruction cache after each change.

**Tests on any host.** `test_jit --a64-host` and `jit_check --a64-host` run the generated ARM64 code in a simulated
ARM64 host (`tools/a64_host_sim.h`): NEXUS's own AArch64 interpreter working on the process's memory. Helper
calls destroy every register the calling convention lets them destroy, and kept registers, the stack pointer and
its alignment are checked. On an ARM64 host the same tests run on the processor (`nexus-core`, job `arm64`).

## Linked blocks and the plan (both back ends, since 22 Dec 2026)

**Entering and leaving** (`jit/backend.h`). Generated code is entered through one stub, which saves the host's
registers and makes the frame all blocks share. A block has no prologue. It checks that `ctx->left` (the budget)
covers all its instructions, and subtracts what it retired when it ends, so instruction counts and thread
switches are exactly the interpreter's.

**Links.**
- A constant target has a `Link`: a cell with the address of the target's code, or of the way out while there is
  none. Blocks jump through it. Dropping a block changes the cell and never the code, which stays W^X.
- A computed target (BR, RET) is looked up in the direct-mapped table `Lookup` also uses.
- Blocks that end in the interpreter leave.

**Plan** (`jit/plan.h`). Before generating a block, the back end works out:
- which flag results are only stored or tested: the host's own flags are used, and the comparison is repeated next
  to its user if something came in between;
- which conditions only choose a value or the next block: they become a conditional move or branch;
- how long each value is needed.

## Executable memory and the code cache

**`ExecArena`.**
- One region per emulated core, 256 MiB of addresses; memory is only taken as it fills (since 23 Dec 2026; 64 MiB before, which a large
  game would have filled again and again).
- W^X: the region has two views, one to write and one to run (memfd on Linux, a section on Windows), so adding a block needs no
  system call. Where the system refuses that, one view whose pages change from writable to executable.
- `Reset()` happens only between blocks, when the arena fills or after `InvalidateAll`.

**Block cache.** Keyed by guest PC (with the AArch32/Thumb bits for 32-bit code). Blocks never cross a 4 KiB guest page, and an index by page
supports invalidation.

**Invalidation.**
- **Writes the JIT makes:** native stores and interpreter fallbacks go through `Jit::Watch`. A
  write to a page with translations drops them and makes the running block leave at the next
  instruction boundary.
- **IC IVAU:** drops the line's translations.
- **Under the kernel:** the process address space's `WriteObserver` also reports kernel-side
  writes, `Unmap` and `Protect`.
- **Result:** the JIT always runs the current code, as the interpreter does. That is stricter
  than the A57, which may run stale code until IC IVAU.

## Verification

**`jit_check` (ctest `jit_vs_interpreter`).** Random AArch64 programs of every integer, branch
and load/store class, plus in-range branches and loops, with loads/stores mostly based on SP
inside a data window. Each program runs three ways: optimised, unoptimised and
interpreter-only blocks. Compared: halt, `State`, count, all memory. 20,000 programs × 3 modes
across 4 seeds: 0 mismatches.

**`test_jit` (ctest `jit`).**
- 49 instruction forms × 18×18 edge operand pairs × 4 flag states.
- Self-modifying code: the running block, another block, an interpreter-fallback store,
  IC IVAU.
- Every budget from 1 to 60 (exact stops inside blocks).

**Mutation testing.** 10 of 10 planted back-end, front-end and pass bugs were caught. Two were
caught only after the directed tests were added: SDIV by -1 (it crashes the host with SIGFPE) and
the self-modifying-code exit.

**Guest programs.**
- `guest_kernel_jit`: the step-1 guest program on the JIT, 41/41.
- `guest_jit_same_as_interpreter`: guest output, kernel statistics and instruction count are
  identical to the interpreter run.

**Sanitizers.** ASan+UBSan: all of the above pass.

## Performance

Measured numbers are in docs/PERFORMANCE.md (`jit_bench`).

## Next

- V registers kept in host registers within a block; the SIMD instructions listed as not taken.
- A persistent cache.
