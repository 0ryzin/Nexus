# NEXUS dynamic recompiler (stage 3)

`engine/nexus/jit/`: original NEXUS code. No upstream JIT is used or wrapped.

## Pipeline

guest instruction words → `cpu::Decode` (the interpreter's decoder) → `TranslateA64` (NEXUS IR) →
`FoldConstants`, `RemoveRedundantState`, `EliminateDeadCode` → `Validate` → `CompileX64` (x86-64) →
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

Everything else runs through `Interp`: FP/SIMD, exclusives, system registers, CRC32, CLZ/CLS/RBIT
and REV forms. Not translating them is a performance gap, not a correctness gap.

## x86-64 back end (`jit/x64_backend.cpp`, `jit/x64_emit.cpp`)

**Encoder.** NEXUS's own. Every encoding (42,706 forms) is compared byte-for-byte with LLVM's
assembler (`tools/x64_check.py`, ctest `x64_encoder_vs_llvm`).

**Optimisations since version 1.**
- **Register allocation:** a linear scan per block. Values live across a possible helper call get
  RBP/R13–R15, others may also use R10/R11; the rest stay in stack slots.
- **Inline software TLB** (256 read + 256 write entries in `JitContext`), filled by the helpers
  from `GuestMemory::HostPage`. A page with translated code never gets a write entry, so stores
  to code stay on the watched path. Translating code on a page drops the page's write entry, and
  invalidation, unmap and protect flush the page's entries.
- **Direct-mapped block lookup cache.**
- **Pre-decoded fallbacks:** interpreter fallbacks run the instruction decoded at translation
  time (`Interpreter::ExecuteDecoded`). The decoded forms live in a pool that is freed only with
  the code arena.
- **Native SIMD&FP loads and stores:** B/H/S/D register loads/stores, single and pair. Q forms
  stay on the interpreter because a 16-byte access is all-or-nothing.

**Version 1 code shape.**
- Every IR value lives in a stack slot; operations use RAX/RCX/RDX/R8-R9.
- Guest state is addressed through RBX, the `JitContext` through R12.
- Memory accesses call helpers that go through `GuestMemory`. Faults are therefore exact, and
  writes are watched for self-modifying code.
- Windows x64 and System V conventions: argument registers, 32-byte shadow area, 16-byte
  alignment at calls, page-by-page stack probing for large frames.
- RSI/RDI are never used except as System V argument registers.

**Host support.** `Jit::HostSupported()` is false on non-x86-64 hosts (the arm64 CI runner). There
`Run` steps the interpreter, and the JIT tests report skipped. The back end is selected per host;
an ARM64 back end would implement the same `CompileX64`-style entry point.

## Executable memory and the code cache

**`ExecArena`.**
- Reserved with `mmap` / `VirtualAlloc`.
- Code is copied in by making the pages RW, then switching them back to RX. No page is ever
  writable and executable at once.
- On Windows, `FlushInstructionCache` runs after each change.
- `Reset()` happens only between blocks, when the arena fills or after `InvalidateAll`.

**Block cache.** Keyed by guest PC. Blocks never cross a 4 KiB guest page, and an index by page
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

- Block linking.
- Native FP/SIMD.
- A persistent cache.
- The AArch32 front end on the same IR.
