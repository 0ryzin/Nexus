# Stage 2: NEXUS's own emulation technology

Status document for the programme in which NEXUS gradually gets its own implementations of CPU,
GPU, shaders, audio, input and Horizon OS services. **Read the status table first: almost nothing
here runs a game yet.** This page is updated whenever the picture changes; claims are limited to
what the table's columns say was done.

## Status (what was actually done)

Legend: **R**esearched, **D**esigned, **I**mplemented, **C**ompiled, **U**nit tested,
**G**ame-verified (a real game ran on it). "Integrated" means linked into the NEXUS Engine and used
by a game.

| System | R | D | I | C | U | Integrated | G | What exists |
|---|---|---|---|---|---|---|---|---|
| Guest memory interface (`engine/nexus/common`) | yes | yes | yes | yes | yes (through the CPU tests) | no | no | `GuestMemory` interface, `FlatMemory` for tests |
| AArch64 decoder (`engine/nexus/cpu/a64_decode*`) | yes | yes | yes | yes | yes | no | no | The A64 instruction set of the Switch's Cortex-A57 (Armv8.0-A with CRC32 and the Cryptography Extension): integer, scalar FP, Advanced SIMD, crypto, system. Everything else is classified (undefined, or a named unsupported extension), never skipped. Checked against LLVM on about 200 000 words per CI run, including an exhaustive sweep of the crypto encoding space |
| AArch64 reference interpreter (`a64_interp.*`, `a64_simd.cpp`, `a64_crypto.cpp`) | yes | yes | yes | yes | yes | no | no | Executes every A64 instruction the A57 offers at EL0, except AArch32 (see "Instructions not executed"): integer, CRC32, exclusives (incl. pairs), scalar FP, NEON, crypto, EL0 cache maintenance (DC ZVA/CVAC/CVAU/CIVAC, IC IVAU), EL0 system registers (TPIDR, TPIDRRO, CNTFRQ, CNTVCT, CTR, DCZID, NZCV, FPCR, FPSR). Stops with a precise reason on anything else. The correctness baseline for the future recompiler |
| AArch32 interpreter (`cpu/a32_interp.*`, `a32_thumb.cpp`, `a32_vfp.cpp`, `a32_neon*.cpp`) | yes | yes | yes | yes | yes | no | no | A32 and T32 (Thumb/Thumb-2, IT blocks, interworking) integer instruction sets of the A57 at EL0, incl. DSP/saturating/parallel forms, SDIV/UDIV, CRC32, exclusives and ARMv8 acquire/release, CP15 TLS and counter registers; VFP (VFPv4-D32 + ARMv8 VSEL/VMAXNM/VRINT/VCVT{A,N,P,M}, half conversions), core/scalar transfers, VDUP; Advanced SIMD (all data-processing groups, VLD1-4/VST1-4 in every form, AES/SHA/VMULL.P64) with the standard FPSCR value. Decoders checked against LLVM (A32: 300 000 words per seed with extra weight on VFP; T32: every 16-bit encoding plus 200 000 random 32-bit ones). Semantics: independent Python oracle (about 1 000 A32 forms plus the T32-only forms); each T32 instruction against the A32 encoding of the same text on random states incl. FP registers (about 56 000 instructions, 4 000 of them VFP); VFP (182 forms) and Advanced SIMD (751 forms) against equivalent sequences on the hardware-verified A64 interpreter, both mutation-checked; assembled programs (124 checks). Guest-execution-tested: the step-1 guest program built as ARM and as Thumb-2 code runs in a 32-bit process on the NEXUS kernel (41/41 checks each). No AArch32 hardware oracle (GitHub's arm64 runners are AArch64-only) |
| Dynamic recompiler | yes | partly | no | no | no | no | no | Not started |
| Scalar floating point and SIMD&FP loads/stores | yes | yes | yes | yes | yes | no | no | Single/double: all arithmetic, rounding, conversions, compares, FMOV forms; half precision: conversions (FCVT), plus FEAT_FP16 arithmetic only when `Features::fp16` is enabled (off by default, as on the A57, where it is undefined). Exact Arm rounding/NaN/flush-to-zero/flag behaviour in a soft-float core (`cpu/softfloat.*`). FPCR trap bits read as zero (as on the Switch's CPU). Verified against Arm hardware (see below) |
| Advanced SIMD (NEON) | yes | yes | yes | yes | yes | no | no | All Advanced SIMD instructions of the A57 (Armv8.0): vector and scalar three-same, three-different, two-register misc, across lanes, shift by immediate, by element, copy, modified immediate, permute, EXT, TBL/TBX, pairwise, FRECPX, and LD1-LD4/ST1-ST4 structure loads/stores. Tested against LLVM (decoder), an independent Python oracle (about 30 000 executed instructions per run) and Arm hardware (79 NEON/FP instructions in the hardware check) |
| Cryptography Extension | yes | yes | yes | yes | yes | no | no | AESE/AESD/AESMC/AESIMC, SHA1C/P/M/H/SU0/SU1, SHA256H/H2/SU0/SU1, PMULL/PMULL2 .1Q. On the Switch's A57 (its Linux feature list reports `aes pmull sha1 sha2 crc32`). Tested with FIPS-197 and FIPS 180 known answers computed by guest code, mutation checks, the decoder sweep, and Arm hardware |
| Memory manager (`engine/nexus/memory`) | yes | yes | yes | yes | yes | no | no | `AddressSpace`: sparse page tables, blocks and aliases, R/W/X, atomic map/unmap/protect and accesses, fault info, region queries, host spans, write observers. Not yet: Horizon memory-state rules (kernel layer), device/uncached attributes, exclusive monitor across cores |
| GPU (Maxwell command processing, state, textures, Vulkan backend) | partly | partly | no | no | no | no | no | Not started |
| Shader decoder / IR / SPIR-V backend / cache | partly | partly | no | no | no | no | no | Not started |
| Audio renderer and services | partly | partly | no | no | no | no | no | Not started |
| HID / input services | partly | partly | no | no | no | no | no | Not started (the physical-controller side is NEXUS's existing code) |
| Horizon kernel (`engine/nexus/kernel`) | yes | yes | partly | yes | yes | no | no | Processes, threads, deterministic scheduler, 37 SVCs, IPC to host services; guest-execution-tested by a purpose-built AArch64 program (41 checks, about 85 000 instructions). Details and gaps: [docs/stage2/KERNEL.md](stage2/KERNEL.md) |
| Horizon services (`engine/nexus/horizon`) | partly | yes | partly | yes | yes | no | no | `sm:` and `csrng` only, guest-execution-tested. No placeholder services (KERNEL.md 7.3) |
| Loader and runtime (`engine/nexus/loader`, `runtime`) | yes | yes | partly | yes | yes | no | no | NRO only; `nexus_run` runs an NRO on NEXUS's CPU, kernel and services with no upstream code |

The engine that runs games today is still the upstream-derived one (yuzu → Eden → Lichii) with the
NEXUS patches. Nothing in `engine/nexus` is linked into it, and nothing here has been compared
with it on a real workload. No performance claim is made.

## CPU verification status

How each part of the CPU is checked, and what each check can and cannot show. "Verified" is used
only where the reference shares no logic with NEXUS.

| Check | Reference | Independent of NEXUS? | Covers |
|---|---|---|---|
| Decoder vs LLVM (`tools/decode_check.py`) | LLVM's AArch64 disassembler | yes | Which words are valid, undefined or a named extension: about 200 000 words per run (random plus an exhaustive crypto/PMULL sweep), several seeds locally |
| Integer and program tests (`tests/test_cpu.cpp`) | host arithmetic written separately; LLVM-assembled words | yes | 552 instruction forms over edge-case operands (453 096 executions), 23 guest programs |
| FP and NEON oracle (`tools/fp_oracle.py`, `simd_insn_oracle.py`) | Python with exact rational arithmetic, written from the Arm ARM | **partly**: same manual, same reader. A misreading shared by both passes (this happened once: see the FCVT/AHP entry in REGRESSION_HISTORY) | All FP and NEON instruction classes, random and edge operands, all FPCR modes |
| **Hardware differential** (`tools/hw_check_a64.cpp`, arm64 CI job) | the host's Arm CPU (Neoverse-N2 on GitHub's arm64 runners) | **yes** | 129 instructions, about 30 million executions per run: all reciprocal/rsqrt estimates and steps (full exponent × table-index sweeps), core FP arithmetic and conversions in every FPCR mode, 79 NEON/FP instructions, all 16 crypto instructions with random 128-bit operands. Valid because these results are architecturally defined for FPCR.AH = 0, the only mode the A57 has |
| Known answers | FIPS-197 (AES), FIPS 180 (SHA-1/SHA-256), Arm-documented values | yes | Crypto; FRECPE/FRSQRTE spot values; CRC32/CRC32C ("123456789" check value) |
| Mutation checks | deliberately broken copies of the code | n/a | That the tests above fail when the implementation is wrong |

Items that are **not** fully verified:

* **CTR_EL0 = 0x8444C004, DCZID_EL0 = 4.** Implementation-defined, so other Arm hardware cannot
  confirm them. Source: the Cortex-A57 MPCore TRM r1p0 (ARM DDI 0488C) field values (CWG 4, ERG
  4, DminLine 4, L1Ip PIPT, IminLine 4; DCZID BS 4, DZP 0). The Switch's cores report revision
  r1p1; no value was read from a console.
* **The hardware check cannot judge FEAT_FP16 behaviour.** The runner's CPU has FP16 and the A57
  does not, so the "undefined on the A57" behaviour is covered only by unit tests
  (`TestFp16Gate`).
* **FRSQRTS's Python oracle** shares NEXUS's formulation, `1.5 + a·(b/2)` rounded once. Hardware
  now verifies FRSQRTS directly (0 mismatches), so the oracle is no longer what the claim rests on.
* **The hardware check runs only on CI** (the sandbox is x86-64). Its result is read from the CI
  log for each commit.

## Instructions not executed

### Not present on the Switch's CPU (UNDEFINED on the console)

The A57 implements Armv8.0-A with CRC32 and the Cryptography Extension. Later extensions are not
there: a game built for the Switch cannot use them, and on the console they raise an
undefined-instruction exception. The decoder names them, and the interpreter stops with
`Halt::Unsupported` and the extension's name.

* FEAT_LSE atomics (CAS, CASP, SWP, LDADD and the other atomic memory operations), FEAT_LRCPC/LRCPC2
  (LDAPR, LDAPUR, STLUR), pointer authentication (PAC*, AUT*, XPAC*, LDRAA/LDRAB, BRAA…),
  FEAT_FlagM (RMIF, SETF8/16), FEAT_JSCVT (FJCVTZS), FEAT_FRINTTS (FRINT32/64), FEAT_MTE (IRG,
  SUBP…), SVE/SME.
* FEAT_FP16 arithmetic, scalar and vector (incl. FHM FMLAL/FMLSL), FEAT_DotProd, FEAT_RDM
  (SQRDMLAH/SQRDMLSH), FEAT_FCMA, BF16, I8MM, SHA3/SHA512/SM3/SM4.

Scalar FP16 arithmetic is implemented behind `Features::fp16`. It is off by default and raises
`Halt::Undefined`, exactly as on the A57. Vector FP16 and the other extensions above report
`Unsupported`. On the console they are undefined. Both stop the guest today. The difference
matters once the kernel delivers undefined-instruction exceptions to guest handlers (KERNEL.md
3.2). Before that, these will be reported as `Undefined` when the feature is disabled.

### Present on the Switch's CPU but not executed by NEXUS (NEXUS gaps)

* **AArch32: hardware verification.** 32-bit code now runs on NEXUS (interpreter, 32-bit processes,
  the 32-bit SVC convention), but no AArch32 hardware oracle is available to compare against. A 32-bit title cannot run until those exist. This is the
  largest remaining CPU gap.
* **Privileged and debug instructions at EL0**: HVC, SMC, HLT, DCPS, ERET, DRPS, SYSL, and SYS/MSR/MRS
  forms that need EL1. On the console these are UNDEFINED from user code (or trap to the kernel).
  NEXUS stops with `Unsupported` and names them. Guest code does not use them.
* **System registers not modelled**: an MRS/MSR of any EL0-accessible register other than those
  listed in the interpreter row stops with `Unsupported` and the register encoding.

Nothing else in the A57's A64 user-mode instruction set is known to be missing. The LLVM sweep
reports no word that LLVM accepts for Armv8.0+CRC+crypto and NEXUS rejects, but that is evidence,
not proof.

## 1. Technical assessment of the existing engine

Measured on the engine tree the patches apply to (`src/`; physical lines of `.cpp`/`.h`):

| Subsystem | Directory | Files | Lines | Notes |
|---|---|---|---|---|
| Kernel, HLE services, loaders, file system, crypto, memory | `core/` | 1259 | ~302 000 | 84 entries (directories and files) under `core/hle/service`, 37 SVC files under `core/hle/kernel/svc` |
| ARM JIT | `dynarmic/` | 420 | ~99 000 | Instruction frontends, an IR and an x64/arm64 backend |
| GPU, renderers, caches | `video_core/` | 525 | ~175 000 | Vulkan and OpenGL renderers, Maxwell engines under `engines/` |
| Shader recompiler | `shader_recompiler/` | 251 | ~59 000 | Maxwell frontend → IR → SPIR-V / GLSL / GLASM backends, `ir_opt` passes |
| Audio | `audio_core/` | 216 | ~33 000 | The audio renderer (`renderer/`), sinks for cubeb and SDL3 |
| HID | `hid_core/` | 136 | ~21 000 | Shared-memory formats and controller resources |
| Input drivers | `input_common/` | 62 | ~16 500 | SDL, keyboard, mouse, touch, UDP, virtual amiibo |
| Common utilities | `common/` | 188 | ~33 500 | |
| NEXUS host layer | `nexus_engine/` | 5 | ~3 000 | NEXUS's own: the C interface the app uses |

SPDX headers in the first six directories (counts of files): GPL-3.0-or-later 2426, GPL-2.0-or-later
1844, 0BSD 385, MIT 16, BSD-3-Clause 2, MPL-2.0 1. The engine is GPL, and `docs/SOURCE_AUDIT.md`
(its summary was re-read and still holds) says it must not be described as
independent. This document does not change that.

### How a game runs today (traced through the source)

1. **Load.** The app starts a session through `nexus_engine`. `core/loader` picks a loader by
   container (`nsp.cpp`, `xci.cpp`, `nca.cpp`, `nro.cpp`, `nso.cpp`, `kip.cpp`, `nup.cpp`);
   `nso.cpp` maps the executable's segments into the process.
2. **Process.** The kernel (`core/hle/kernel`, `k_process.cpp` and the `k_*` objects) creates the
   process, its address space and the main thread.
3. **CPU.** `core/arm/dynarmic/arm_dynarmic_64.cpp` runs the guest through Dynarmic's JIT; on ARM
   hosts there is also native code execution (`core/arm/nce`). Both implement `arm_interface.h`,
   which is the seam where a NEXUS CPU can be plugged in.
4. **Memory.** `core/memory.cpp`/`device_memory*.{h,inc}` translate guest addresses; the JIT reads
   page tables directly.
5. **Services.** `SVC` instructions reach `core/hle/kernel/svc`; IPC goes through `hle_ipc.cpp`
   and the service framework (`core/hle/service/service.cpp`, `server_manager.cpp`) to the HLE
   services (`am`, `fs`, `hid`, `audio`, `nvdrv`, `vi`, `nvnflinger`, ...).
6. **GPU.** Graphics commands arrive through `nvdrv` (`/dev/nvhost-gpu` and friends), are parsed by
   `video_core/dma_pusher.cpp`/`gpu.cpp`, and dispatched to the engines in `video_core/engines`
   (`maxwell_3d`, `maxwell_dma`, `kepler_compute`, `fermi_2d`, ...).
7. **Shaders.** The renderer asks `shader_recompiler` to translate Maxwell machine code
   (`frontend/maxwell` → IR → `ir_opt` passes → `backend/spirv`), builds pipelines and caches them
   on disk.
8. **Host submission.** `video_core/renderer_vulkan` records and submits command buffers; the
   frame goes to the NEXUS window.
9. **Audio.** `audio_core/renderer` mixes voices; a sink (`cubeb_sink`, `sdl3_sink`) plays it.
10. **Input.** Physical devices (`input_common/drivers`) feed `hid_core` resources, which write the
    shared-memory structures the game reads through the `hid` service. NEXUS's own controller
    layer (patches 0007, 0017) maps its settings onto this.

### Dependencies and what can be replaced independently

```
loader ──▶ kernel/process ──▶ CPU backend ◀──▶ guest memory
                │                  │ SVC
                ▼                  ▼
          HLE services ◀──── IPC (HIPC)
      ┌─────┬───┴───┬──────┬─────────┐
     hid  audio  nvdrv   fs/account  am/applets
      │     │      │
   input  sink    GPU ──▶ shaders ──▶ renderer (Vulkan) ──▶ window
```

* **Independent seams:** the CPU backend (behind `arm_interface.h` plus a memory interface), an
  audio sink, an input driver, a shader backend, the renderer backend.
* **Shared interfaces that must exist first:** guest memory (the CPU, the GPU's DMA, the services
  and the audio renderer all read it), the SVC/IPC boundary, and the scheduler/timing.
* **Not independent:** the services share kernel objects (handles, events, shared memory); they
  can only be replaced together with a NEXUS kernel object model.

Nothing was deleted.

## 2. Architecture proposal

Repository layout (created only as each part gets real code; `Natives/` stays reserved for
game-specific native recompilation and is not touched):

```
engine/nexus/            standalone, GPL-3.0-or-later, C++20, own CMake project
  common/                types, GuestMemory interface            (exists)
  cpu/                   A64 decoder, interpreter, later the recompiler   (decoder, interpreter exist)
  tests/ tools/          tests live beside the code they test      (exist)
  (later) memory/ gpu/ shaders/ audio/ input/ horizon/ runtime/
```

Interfaces (each testable without the others):

* `GuestMemory` (exists): all guest accesses, with fault reporting; no host pointers leak into the
  CPU.
* `CpuBackend` (planned): `Run(until)` → halt reason (SVC, fault, undefined, unsupported, step
  limit), plus register access. The interpreter already returns exactly this; a recompiler must
  return the same and is tested against the interpreter instruction by instruction.
* `Kernel` (planned): receives SVC numbers and the register file, owns handles/threads/events.
* `ServiceManager` (planned): HIPC request/response with real command tables per service.
* `GpuCommandProcessor` → `GraphicsTranslation` → `HostRenderer` (planned): guest GPU state is
  separate from the translation to Vulkan, so the renderer can change without touching guest
  behaviour.

Rules this implies: no subsystem includes another's internals; a new component is compared with
the upstream-derived one (which stays as the temporary reference) before anything is switched.

## 3. Milestones, difficulties, ETA

| Milestone | Scope | Main difficulties | Honest size |
|---|---|---|---|
| 1 Foundation | This document, interfaces, test strategy | Keeping claims accurate | Done in this session (first version) |
| 2 CPU + memory | Full A64 integer set (done), SIMD/FP (NEON, scalar FP, half precision), atomics, the Switch's cache/system registers, exceptions, a real memory manager, then a recompiler | SIMD/FP semantics are large (rounding modes, NaN rules, flush-to-zero); the recompiler needs a register allocator, block cache and invalidation, and self-modifying code handling | The existing JIT is ~99 000 lines; an interpreter with full FP/SIMD is weeks of focused work, a recompiler months |
| 3 GPU | Maxwell command processing, state, memory, textures, a Vulkan backend | The Maxwell 3D state and its quirks, texture formats, synchronisation, driver differences | The upstream GPU code is ~175 000 lines; months to years |
| 4 Shaders | Maxwell shader decoder, IR, passes, SPIR-V, cache | Control flow reconstruction, hundreds of opcodes, driver-specific bugs | ~59 000 lines upstream; months |
| 5 Audio + input | Audio renderer commands/mixing, HID shared memory | Exact audio timing; motion/rumble | Weeks to months |
| 6 Horizon OS | Kernel objects, SVCs, HIPC, ~80 services | Breadth: games need many services; behaviour must match real software | ~300 000 lines upstream in `core/`; the largest item |
| 7 Integration | All of the above together, Windows and Linux | Performance, compatibility regressions | Follows 2–6 |
| 8 Replacement readiness | Compare, regression-test, migration plan | Needs real games and hardware | Follows 7 |

**ETA.** There is no honest date for "NEXUS runs commercial games on its own engine". The
upstream equivalents were written by large teams over years. Realistic expectations for this
programme: working, tested components arrive one at a time (the first, the CPU's integer core, is
here); a first homebrew program running on a NEXUS CPU + NEXUS kernel is the next integration
goal; commercial games are a long way after. Estimates will be revised in each progress report
with what was actually measured.

## 4. Testing strategy

* **Oracle independence.** Instruction words come from LLVM's assembler; the decoder is checked
  against LLVM's disassembler on random words; expected results are computed with host
  arithmetic written separately from the interpreter. LLVM is used as a test tool only; nothing of
  it is shipped.
* **What is covered now** (`engine/nexus/tests`, `tools/decode_check.py`):
  * decoder vs LLVM on 1.6 million random words (4 seeds): no disagreement left (finding the
    disagreements fixed seven decoder mistakes during development);
  * 552 assembled instruction forms executed 453 096 times over edge-case and random operands,
    including flags, with expectations from host arithmetic;
  * all 7680 valid logical-immediate encodings (5334 distinct values) checked for structure;
  * 23 assembled programs (loops, calls, loads/stores, pairs, exclusives and exclusive pairs, CRC,
    cache maintenance, system registers, faults, AES-128 and SHA-1/SHA-256 known answers,
    halting on unsupported SIMD, BRK/UDF, SVC dispatch through the kernel layer);
  * the whole suite also runs clean under AddressSanitizer and UndefinedBehaviorSanitizer.
* **Hardware differential execution** now runs on every CI run (see "CPU verification status").
  CI also builds and tests on Windows with clang-cl, the Windows engine toolchain.
* **Still missing:** anything involving a game; differential execution of whole programs (the
  hardware check runs one instruction at a time); AArch32.
* **Never in the repository or CI:** games, firmware, keys. Homebrew and the user's own files
  are used locally only.

## 5. Source independence and licensing

* `engine/nexus` is original NEXUS code, written from the Arm Architecture Reference Manual's
  encoding and pseudocode rules. Dynarmic, Eden, yuzu, Lichii and Ryujinx source was **not**
  consulted or copied for it. The author of the code is an AI model whose training data includes
  public emulator sources; that influence cannot be excluded or measured. Before any upstream code
  is removed, a licence and provenance review by a person is required (`docs/SOURCE_AUDIT.md`
  section 4 stays the checklist).
* Licence: GPL-3.0-or-later, the same as the rest of NEXUS. No third-party code was added, so
  `THIRD_PARTY_NOTICES.md` is unchanged. Upstream notices stay untouched.
* Using LLVM's tools for tests is a development dependency, not a shipped one.

## 6. Next steps

1. Kernel phase 1, in the order of [KERNEL.md section 10](stage2/KERNEL.md): homebrew loader,
   deterministic scheduler and clock, thread and event SVCs, memory SVCs, address arbitration,
   sessions and HIPC translation, and `sm:` as the first host service. The first end-to-end test
   is a purpose-built homebrew program with its source in the repository.
2. CPU: AArch32 (A32/T32) decoder and interpreter, tested the same way (LLVM decoder sweep,
   hardware check on an arm64 runner that supports AArch32 at EL0, if one is available). Report
   disabled-extension instructions as `Undefined`.
3. Recompiler design, with the interpreter as its per-slice reference (`RunSlice` contract).
4. GPU/shader groundwork: a Maxwell shader instruction decoder. It needs a source of known-good
   shader binaries; none is available in the repository.
