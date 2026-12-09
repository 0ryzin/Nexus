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
| AArch64 decoder (`engine/nexus/cpu/a64_decode.*`) | yes | yes | yes | yes | yes | no | no | Base integer instruction set and scalar floating point; everything else is classified, never skipped |
| AArch64 reference interpreter (`a64_interp.*`) | yes | yes | yes | yes | yes | no | no | Integer data processing, scalar floating point, branches, loads/stores (incl. pairs, register offsets, exclusives, SIMD&FP registers), a few system registers; stops with a precise reason on anything else |
| Dynamic recompiler | yes | partly | no | no | no | no | no | Not started |
| Scalar floating point and SIMD&FP loads/stores | yes | yes | yes | yes | yes | no | no | Half/single/double: all arithmetic, rounding, conversions, compares, FMOV forms; exact Arm rounding/NaN/flush-to-zero/flag behaviour in a soft-float core (`cpu/softfloat.*`). FPCR trap bits read as zero (as on the Switch's CPU) |
| Advanced SIMD (NEON) | yes | yes | yes | yes | no | no | no | Implemented, compiled and unit-tested for the Cortex-A57 feature set: vector and scalar forms of three-same, three-different, two-register misc, across lanes, shift by immediate, by element, copy, modified immediate, permute, EXT, TBL/TBX, pairwise, and LD1-LD4/ST1-ST4 structure loads/stores. Tested against LLVM (decoder) and an independent Python oracle (about 30k executed instructions per run). Only partly verified: FRECPE/FRSQRTE/URECPE/URSQRTE (known results and accuracy bound; no independent oracle for the tables). Deliberately Unsupported (not on the Switch CPU): crypto (AES/SHA/PMULL64), half-precision vector arithmetic (FEAT_FP16), FHM, DotProd, RDM, FCMA, FRINT32/64, BF16; FRECPX not implemented. |
| Memory manager (`engine/nexus/memory`) | yes | yes | yes | yes | yes | no | no | `AddressSpace`: sparse page tables, blocks and aliases, R/W/X, atomic map/unmap/protect and accesses, fault info, region queries, host spans, write observers. Not yet: Horizon memory-state rules (kernel layer), device/uncached attributes, exclusive monitor across cores |
| GPU (Maxwell command processing, state, textures, Vulkan backend) | partly | partly | no | no | no | no | no | Not started |
| Shader decoder / IR / SPIR-V backend / cache | partly | partly | no | no | no | no | no | Not started |
| Audio renderer and services | partly | partly | no | no | no | no | no | Not started |
| HID / input services | partly | partly | no | no | no | no | no | Not started (the physical-controller side is NEXUS's existing code) |
| Horizon kernel, IPC, services | partly | partly | no | no | no | no | no | Not started |

The engine that runs games today is still the upstream-derived one (yuzu → Eden → Lichii) with the
NEXUS patches. Nothing in `engine/nexus` is linked into it, and nothing here has been compared
with it on a real workload. No performance claim is made.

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
  * 14 assembled programs (loops, calls, loads/stores, pairs, exclusives, system registers,
    faults, halting on unsupported SIMD, BRK/UDF);
  * the whole suite also runs clean under AddressSanitizer and UndefinedBehaviorSanitizer.
* **Still missing:** differential execution against another implementation (no AArch64 emulator
  is available in the sandbox), SIMD/FP, anything involving a game.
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

1. Integrate the memory interface and CPU interface with a first runner: load a public-domain
   homebrew NRO, execute it on the NEXUS interpreter, answer a small set of SVCs.
2. SIMD/FP in the interpreter, with host-FPU-independent soft-float where rounding rules require.
3. Begin the Horizon kernel object model and HIPC framing behind the SVC boundary.
4. The first GPU/shader groundwork: a Maxwell shader instruction decoder tested the same way (an
   independent oracle is `nvdisasm`-style output, which is not available here; this needs a
   source of known-good shader binaries from the user or from homebrew).
