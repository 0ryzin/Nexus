# Independent NEXUS engine: programme progress (resume point)

This file is the checkpoint for the long-running programme that builds NEXUS's own emulation
engine (`engine/nexus`). A new session resumes from here and from the repository. Do not repeat
the audit; do not rewrite completed work. Status words: researched, designed, implemented,
compiled, unit-tested, differentially tested, integration-tested, guest-execution-tested,
hardware-verified, performance-benchmarked. Nothing else counts as "done".

The production engine (Lichii-derived, `engine/patches`, `nexus_engine` C interface) stays the one
that runs games. It is not modified by this programme until a replacement assessment says so.

## Current position

- **Branch** `android-dev`. Programme started at `672787f` (2026-12-09).
- **Current step:** 2, AArch32: interpreter complete (integer, VFP, Advanced SIMD); next: kernel 32-bit processes + SVC32 ABI, then a 32-bit guest program.
- **Next files and tasks:** see "Step 2".

## Order of work

1. First guest execution: kernel phase 1, NRO loader, runtime, purpose-built AArch64 homebrew.
2. AArch32 interpreter (A32, T32/Thumb-2, VFP/NEON, exclusives, interworking) + AArch32 homebrew.
3. Recompiler: NEXUS IR, passes, x86-64 backend, executable memory, translation cache,
   invalidation; differential testing against the interpreter; A64 first, then A32.
4. Horizon services and filesystem; NSO/NPDM; NCA/NSP/XCI with the user's local keys only.
5. GPU: nvservices, GPFIFO, Maxwell engines, Vulkan backend, presentation.
6. Shaders: Maxwell decoder, IR, SPIR-V, caches.
7. Audio renderer and output; HID and NEXUS controller integration.
8. Runtime integration in the app behind a developer setting; compatibility; performance;
   replacement assessment.

## Overall ETA (revised each report)

Roughly 1,200 to 2,500+ hours of focused session time for the whole programme (estimate at
start, not measured). Step estimates: AArch32 40 to 80 h; JIT 150 to 300 h; kernel, services and FS
to a first commercial boot 300 to 600 h; GPU and shaders to a first correct commercial frame 600 to
1,200 h; audio and input 100 to 200 h; integration open-ended.

## Done before the programme started (see docs/STAGE2.md)

- AArch64 interpreter for the A57's user-mode A64 set: hardware-verified (129 instructions,
  33.5M executions, 0 mismatches), LLVM decoder-checked, unit-tested.
- Guest memory manager (`memory/AddressSpace`): unit-tested, TSan-clean.
- Kernel foundation: results, handle table, SVC dispatch, `RunSlice`, HIPC layout: unit-tested.

## Step 1 checklist

- [x] Kernel: virtual clock, deterministic scheduler, threads, events, waits, sleep/yield
- [x] Kernel: memory SVCs (SetHeapSize, QueryMemory, SetMemoryPermission, MapMemory/UnmapMemory)
- [x] Kernel: mutex/condvar arbitration, WaitForAddress/SignalToAddress, GetInfo, GetSystemTick, Break, OutputDebugString
- [x] IPC: HIPC + CMIF for host services, handle moves, `sm:` (RegisterClient, GetServiceHandle), `csrng`
- [x] Loader: NRO
- [x] Runtime + `nexus_run` (`--trace`, `--stats`)
- [x] Guest test program `engine/nexus/guest/kernel_test.c` (clang + lld, freestanding), built by CMake
- [x] Guest-execution test `guest_kernel` in ctest (41 checks, SVC coverage enforced, mutation-checked)
- [x] CI result on Linux, Windows, arm64 for the step-1 commit (`173391e`: all three passed)

Step 1 result: guest-execution-tested (not integrated into the app, no game).

## Step 2 (in progress): AArch32 interpreter

Done (unit-tested, not yet guest-execution-tested):
- [x] `cpu/a32_interp.*`: A32 (ARM state) integer instruction set of the A57 at EL0: data processing
  (all shifts, RRX, register shifts), multiplies incl. DSP halfword/dual/most-significant forms,
  SDIV/UDIV, saturation, parallel add/sub with GE, SEL, USAD8, packing/extension/reversal,
  bitfields, CRC32/CRC32C, all load/store forms, LDM/STM, exclusives incl. LDREXD/STREXD and the
  ARMv8 LDA/STL/LDAEX/STLEX forms, B/BL/BX/BLX/BXJ and interworking loads, MRS/MSR (APSR),
  barriers, hints, PLD/PLI, SETEND LE, BKPT, SVC, CP15 TPIDRURO/TPIDRURW/CNTFRQ/CNTVCT.
  Shares cpu::State with A64 (architectural register mapping).
- [x] `tools/a32_decode_check.py`: decoder vs LLVM armv8a on 150 000 random words per seed: no
  disagreement except UNPREDICTABLE encodings LLVM does not check (counted by mnemonic) and one
  documented LLVM quirk (STRD immediate with imm4L = 1111).
- [x] `tools/a32_oracle.py` + `tests/test_a32.cpp`: about 1 000 instruction forms, independent
  Python oracle, crossed edge values; mutation-checked.
- [x] `tests/test_a32_prog.cpp`: LLVM-assembled and linked programs: load/store forms, LDM/STM,
  calls/interworking, exclusives, CP15, faults.
- [x] `cpu/a32_thumb.cpp` (+ `a32_exec.h`, the shared execution context): T32 16-bit and 32-bit
  integer instructions, IT blocks (ITSTATE advance, failed conditions validated then skipped,
  flag setting of 16-bit forms only outside IT), ThumbExpandImm, interworking (BX/BLX register and
  immediate, POP/LDM/LDR to PC). Register-only operations identical to an A32 instruction are
  re-encoded and run by the tested A32 handler.
- [x] `tools/t32_decode_check.py`: decoder vs LLVM thumbv8a: every 16-bit encoding (except IT)
  plus 200 000 random 32-bit ones per CI run (300 000 x 3 seeds locally): no disagreement apart
  from UNPREDICTABLE encodings LLVM does not check, and the unallocated memory hints the Arm ARM
  says to treat as NOP (LLVM rejects them). Uses libLLVM through ctypes for per-instruction
  decoding (llvm-mc's byte stream loses alignment after an invalid 32-bit encoding).
- [x] `tools/t32_equiv_check.py` + `tools/t32_vs_a32.cpp`: each implemented T32 instruction that
  has an A32 encoding of the same LLVM text (about 55 000 per seed) runs against the A32
  interpreter on 20 to 30 random states: registers, flags, Q/GE, monitor, memory, faults: 0
  mismatches over 4 seeds.
- [x] `tools/t32_oracle.py`: the T32-only forms (modified immediates incl. replicated patterns and
  their carry rule, ORN/ORNS, ADDW/SUBW, 16-bit flag-setting forms) on the independent oracle;
  mutation-checked (carry, ORN, pattern, ADDW i bit all caught).
- [x] Programs (`tests/test_a32_prog.cpp`, 71 checks): Thumb arithmetic, IT blocks with failed
  conditions incl. a skipped store, Thumb-2 wide forms, multiplies/saturation, memory forms
  without an A32 equivalent (LDRD/STRD 10-bit offsets, imm12 halfword forms, LDREX/STREX offsets,
  LDRT/STRT), TBB/TBH, B<c>.W/B.W, CBNZ, ARM <-> Thumb calls in both directions.
- No native AArch32 hardware oracle: GitHub's arm64 runners are AArch64-only (the runner changed
  from Neoverse-N2 to Neoverse-V3 during step 1; neither supports AArch32 at EL0).

- [x] `cpu/a32_vfp.cpp`: VFP data processing (incl. non-fused VMLA family, fused VFMA family, all
  conversions incl. fixed point and half, VRINT*, VSEL, VMAXNM), VMOV core/S/D/scalar, VDUP,
  VMRS/VMSR (FPSCR; FPSID/MVFR/FPEXC are not accessible at EL0), VLDR/VSTR/VLDM/VSTM/VPUSH/VPOP.
  T32 coprocessor space routed to the A32 handlers (`Coproc32`). FPSCR = fpcr | fpsr (NZCV in
  fpsr 31:28); Len/Stride RES0 (Arm's AArch32 MVFR0 description, 2026-03 XML: Armv8 permits only FPShVec = 0).
- [x] `tools/vfp_equiv_check.py` + `vfp_vs_a64.cpp`: 182 VFP forms vs equivalent A64 sequences on
  the hardware-verified A64 interpreter, 300-500 random states each incl. NaN/inf/denormal
  operands and random DN/FZ/AHP/RMode: 0 mismatches over 3 seeds; 9 of 9 mutations caught.
- [x] Decoder checks extended with weight on the VFP spaces (A32 and T32); `t32_vs_a32` now also
  randomises and compares FP registers and FPSCR (about 4 000 VFP pairs per seed).
- [x] Programs: core/VFP transfers, lanes, VDUP, VMRS/VMSR, VLDR literal, VLDM/VSTM/VPUSH/VPOP,
  16-bit fixed point, the same from Thumb incl. VSEL/VCVTA (T=1) and MRC TPIDRURO (92 checks).

Next:
- [ ] Advanced SIMD (AArch32), incl. crypto
- [ ] Kernel: 32-bit processes (address space, 32-bit SVC ABI from switchbrew's Argument32 columns)
- [ ] AArch32 guest test program

Plan: `engine/nexus/cpu/a32_*` (decoder A32 + T32, interpreter sharing `softfloat` and
`a64_crypto`), CPSR/ITSTATE, interworking (BX/BLX/LDR pc), VFP/AdvSIMD (AArch32), LDREX/STREX,
SVC to the kernel with the 32-bit SVC ABI (switchbrew lists the 32-bit register convention
separately; research it first), decoder differential test against LLVM (`-triple=armv7`/`thumbv7`),
and an AArch32 guest test program (clang `--target=armv7a-none-eabi`/`thumbv7`).

## Decisions taken (and why)

- Test homebrew uses NEXUS's own freestanding runtime (clang + lld, no libnx): devkitPro is not
  available offline in the development sandbox, and this keeps the test fully reviewable.
- Scheduler phase 1 is deterministic and single host thread (KERNEL.md section 9).

## Tests run (latest)

- Step 2, NEON (local): 16/16 ctest Release; 15/15 ASan+UBSan (GCC). CI for `2073a68` (VFP):
  Linux, Windows, arm64 passed.
- Step 2, VFP (local): 15/15 ctest Release (clang); 14/14 ASan+UBSan (GCC, t32_vs_a32 run
  separately earlier). CI for the T32 commit `904a2a0`: Linux, Windows, arm64 passed.
- Step 2, T32 (local): 14/14 ctest Release (clang) and 14/14 Debug with ASan+UBSan (GCC); no
  warnings. CI for the A32 commit `bbf5835`: Windows and arm64 passed, Linux failed at the
  generated-files check (newer ld.lld needs `--image-base`; fixed in the T32 commit).
- Step 1 (local): 9/9 ctest (Release; ASan+UBSan; clang), guest_kernel 41/41, no warnings GCC/clang.

- At `672787f`: 8/8 ctest local (Release, ASan+UBSan, clang), TSan memory+kernel, CI Linux/Windows/arm64 green.

## Open bugs and blockers

- None blocking step 1. Environment limits: no GPU/audio device in the sandbox; no Steam Deck;
  Windows only through CI; commercial content only on the user's computer.
