# Independent NEXUS engine: programme progress (resume point)

This file is the checkpoint for the long-running programme that builds NEXUS's own emulation
engine (`engine/nexus`). A new session resumes from here and from the repository. Do not repeat
the audit; do not rewrite completed work. Status words: researched, designed, implemented,
compiled, unit-tested, differentially tested, integration-tested, guest-execution-tested,
hardware-verified, performance-benchmarked. Nothing else counts as "done".

The production engine (Lichii-derived, `engine/patches`, `nexus_engine` C interface) stays the one
that runs games. It is not modified by this programme until a replacement assessment says so.

## Current position

- **Branch** `engine-dev` (from 15 Dec 2026; before that `android-dev`, see docs/BRANCHES.md). Programme started at `672787f` (2026-12-09).
- **Current step:** 5, GPU. Step 3 (recompiler) is at its first stopping point (native FP/SIMD, block linking and the persistent cache deferred, see Decisions); step 4 (services, filesystem, loaders) has its first commercial-start-up set. Now: steps 5a (nvdrv), 5b (vi, buffer queue) and 5c (command processor) done; 5d (shader compiler) in progress (D1 decoder done).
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

## Step 2 (done): AArch32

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

- [x] `cpu/a32_neon.cpp`, `a32_neon_ldst.cpp`: Advanced SIMD data processing (three-same,
  three-different, by-scalar, shifts, modified immediate, two-register misc,
  VEXT/VTBL/VTBX/VDUP, AES/SHA/VMULL.P64), VLD1-4/VST1-4 (multiple, single lane, all lanes,
  alignment faults). Float uses the standard FPSCR value (FZ, DN, RN; AHP from FPSCR);
  VRECPS/VRSQRTS are non-fused as AArch32 defines them.
- [x] `tools/neon_equiv_check.py`: 751 forms vs the hardware-verified A64 Advanced SIMD, 1 500
  random states each: 0 mismatches; 7 of 7 mutations caught. Decoder vs LLVM covers the
  Advanced SIMD spaces (A32 and T32); T32 NEON vs A32 NEON through `t32_vs_a32`.
- [x] Programs: structure loads/stores of every type, lane/all-lane forms, VRECPS/VRSQRTS inf*0,
  in ARM and Thumb (124 checks in total).
- [x] Kernel 32-bit processes: AArch32 threads (SP = R13, Thumb from entry bit 0), per-core
  `A32Interpreter` (`Kernel::Interpreter32For`), `kernel/svc32.cpp` (switchbrew Argument32 table:
  64-bit view built before dispatch, outputs mapped back, other registers restored),
  `Runtime::DefaultLayout32`, `nexus_run --aarch32`. Design notes in docs/stage2/KERNEL.md.
- [x] Guest: `guest/crt0_32.S`, `svc32.S` (AAPCS32 -> Argument32), `link32.ld`; `kernel_test.c`
  made portable (REL relocations, pointer widths); `mknro.py` reads ELF32. ctests
  `guest_kernel_arm` and `guest_kernel_thumb`: 41/41 each (guest-execution-tested). The SVC32
  table is mutation-checked (5/5) after the 2 ms timeout check gained an upper bound.

Step 2 is complete. Not done (recorded, not blocking): AArch32 hardware oracle (none available);
AArch32 exception entry beyond SVC/UDF/aborts (EL0 has no other way in); NSO/NPDM loading for
32-bit titles (step 4, with the loaders).

## Step 3 (next): NEXUS dynamic recompiler

Plan (pipeline: guest -> decoder -> NEXUS IR -> passes -> x86-64 -> code cache):
1. `engine/nexus/jit/ir.*`: typed SSA IR per basic block (values u1/u8/u16/u32/u64/u128,
   get/set guest register, flags as explicit values, memory ops with access size and ordering,
   calls to helpers, exits with a reason). Document in docs/stage2/JIT.md.
2. A64 front end first (integer, branches, loads/stores), translating from the same decoded
   `Inst` the interpreter uses; anything not translated ends the block and falls back to the
   interpreter for one instruction (counted in diagnostics).
3. Passes: constant folding/propagation, dead-flag and dead-code elimination, redundant
   get/set elimination; a linear-scan register allocator.
4. x86-64 back end (System V and Windows x64 calling conventions), own encoder (no upstream JIT);
   executable memory with W^X (mmap/VirtualAlloc, separate RW/RX views or protect flips), code
   cache keyed by (pc, ISA state, translation version), invalidation on guest code writes.
5. Equivalence: every translated block runs against the interpreter on random states and on the
   guest programs (registers, flags, FP/SIMD, memory, exits); the kernel selects interpreter or
   JIT per process (`KernelOptions`), with per-instruction fallback visible in `--stats`.
6. Then A64 FP/SIMD in the JIT (helpers first, native later), then the AArch32 front end on
   the same IR.

## Step 3 progress

- [x] Milestone 1 (see docs/stage2/JIT.md):
  - `jit/`: x86-64 encoder (42,706 forms byte-identical to LLVM), W^X `ExecArena`, IR with
    validator and three passes, AArch64 front end (integer, branches, loads/stores; the rest via
    in-block interpreter fallback), x86-64 back end (Windows x64 + System V), block cache with
    page-indexed invalidation, self-modifying-code handling (watched writes + IC IVAU + address
    space observer for kernel writes, unmap, protect).
  - Kernel `use_jit` (one Jit per process), `nexus_run --jit`.
  - Tests: `jit_vs_interpreter` (random differential, 3 modes), `jit` (edge operands, SMC,
    budgets), `x64_encoder_vs_llvm`, `guest_kernel_jit`, `guest_jit_same_as_interpreter` (the
    whole guest run is identical to the interpreter's). Mutation-checked 10/10.
  - Benchmarks: docs/PERFORMANCE.md (7.9x ALU, 3.2x memory, 3.4x branchy, 1.4x FP-mixed on the
    dev container).
- [x] Optimisation round 1: register allocation, inline TLB memory path, lookup cache, pre-decoded
  fallbacks, native SIMD&FP loads/stores (8.4x ALU, 8.1x memory, 4.2x branchy, 1.8x FP-mixed).
- [ ] Block linking (dispatch now dominates the ALU/branchy loops).
- [ ] Native FP/SIMD (scalar FP first, then common NEON), FP16 conversions via helpers.
- [ ] Persistent translation cache (versioned, checksummed), multi-core execution (one Jit per core
  with shared invalidation) once the kernel runs cores on host threads.
- [x] AArch32 front end on the same IR (A32 and T32 integer, branches, loads/stores; IT blocks and
  BX/BLX via the A32 interpreter): one Jit per process for both states, random differential tests
  (`jit_a32/t32_vs_interpreter`), 32-bit guest suite identical on the JIT; 2.6x to 12.1x over the
  A32 interpreter (docs/PERFORMANCE.md). Mutation-checked 16/16.

## Step 4 (current): Horizon services, filesystem and loaders

ETA given at the start (09 Dec 2026), in session time, rough:
| Part | ETA |
|---|---|
| IPC completion (domains, TIPC, control) | ~2 h |
| NSO/NPDM loading and an NSO guest test | ~3 h |
| fsp-srv with SD card, RomFS and save data (backup rules apply) | ~6 h |
| PFS0/HFS0/RomFS/NCA parsing and NCA crypto, with the user's keys at runtime and synthetic keys in tests | ~8 h |
| NSP/XCI containers and updates/DLC layering | ~4 h |
| The system services a commercial title asks for first (set, apm, am/applet, acc, time, hid stub-free subset, ...), driven by the gaps a real title reports | open-ended |

**Blocker for commercial titles.** Games, keys and firmware stay on the user's computer, so
commercial boot attempts must run there (or with files the user provides locally). This cloud
workspace has none.

- [x] IPC: CMIF domains (requests, input/output objects, Release), control commands 0-4, TIPC;
  differentially tested against libnx (ctest `ipc_vs_libnx`, 21 checks, mutation-checked).
- [x] NSO (LZ4, segment hashes), NPDM (META, ACI0 kernel capabilities, service access), ExeFS
  process creation from NPDM; `nexus_run <exefs-dir>`; guest test program as ExeFS (64-bit, ARM,
  Thumb) passes 42/42; `test_loader`. See docs/stage2/LOADERS.md. zstd NSOs and 36/42-bit address
  spaces are reported as gaps.
- [x] Content: AES/CTR/XTS, user key files, PFS0/HFS0, RomFS, NCA3 (key area and rights id with
  tickets, CTR sections, ExeFS hash verification), NSP and XCI launching (`nexus_run game.nsp --keys
  prod.keys`). Synthetic-key fixtures, accepted by hactool; the guest program runs from inside an
  encrypted NCA and NSP. Not yet: updates/DLC (BKTR), IVFC verification, NCA2/NCA0, XTS sections.
- [x] fsp-srv: SD card, save data (journaled commit, discard on close, interrupted-commit recovery),
  RomFS IStorage, IFileSystem/IFile/IDirectory with console result codes; 55 checks through libnx's
  client (docs/stage2/SERVICES.md). `nexus_run --sd DIR --saves DIR`.
- [x] Start-up services: appletOE (am application side), apm, set, lm, acc:u0 (one configured user,
  preselected-user launch parameter, EnsureSaveData); 40 checks through libnx's client.
- [x] time:u/a/s (UTC device, host clock, calendar conversion); hid (shared memory written by
  NEXUS, layout checked against libnx's hid.h; connected controller per console state; 5 ms
  updates via kernel host timers; input hook for the front end). Kernel: shared memory objects,
  svcMapSharedMemory/svcUnmapSharedMemory, host timers, host-signalled events.
- [ ] Later: pl (shared fonts need the user's firmware); further services as real titles report
  them as gaps.

## Step 5 (current): GPU

ETA given 10 Dec 2026 (session time, rough): a. nvdrv and transfer memory ~4-6 h; b. vi and the
IHOSBinderDriver buffer queue with a 60 Hz vsync ~4-6 h; c. command processor (GPU MMU, GPFIFO and
pushbuffers, Maxwell 3D state, DMA, inline-to-memory, 2D, semaphores) ~2-3 days; d. Maxwell
shader compiler to SPIR-V ~1-2 weeks; e. Vulkan renderer, validated in CI with lavapipe and
spirv-tools (this workspace has no Vulkan driver) ~1-2 weeks.

- [x] a. Kernel: svcCreateTransferMemory (source locked with the given permission until the last
  handle closes; guest test, 55/55 on AArch64, ARM and Thumb, interpreter and JIT); requests carry
  copied and moved handles to host services. `engine/nexus/gpu`: syncpoints, GPU address spaces,
  channels. nvdrv/nvdrv:a with /dev/nvmap, nvhost-as-gpu, nvhost-ctrl (syncpoints, event slots,
  asynchronous waits signalled on increment), nvhost-ctrl-gpu (GM20B characteristics), nvhost-gpu
  (channel set-up, GPFIFO submission with fences). 76 checks through libnx's own ioctl code
  (`tests/test_nv.c`), 23 in `test_gpu`; mutation-checked. GPFIFO entries are reported as a gap
  until step c. docs/stage2/GPU.md.
- [x] b. vi:u (displays, managed and stray layers, vsync event), IHOSBinderDriver and the
  IGraphicBufferProducer buffer queue, 60 Hz refresh showing queued buffers in order and handing
  them to the front end (`HostConfig::present`); am CreateManagedDisplayLayer now makes vi layers.
  51 checks through libnx's vi/binder/parcel/buffer_producer code (GCC; 17 with Clang, which
  cannot compile buffer_producer.c), mutation-checked. Shared nvmap registry moved into
  `gpu::Gpu`. docs/stage2/GPU.md.
- [x] c. command processor (15 Dec): GPFIFO queues per channel, pushbuffer decoding, host
  methods (semaphores, syncpoints), 3D state with macros, constant-buffer loads and report
  semaphores, copy engine (pitch/block-linear, remap), inline-to-memory, 2D and compute state;
  draws, clears, blits and compute launches are gaps naming the method. Method tables generated
  from NVIDIA's open-gpu-doc headers. 37 command-processor checks + 5 through nvdrv with a real
  pushbuffer in guest memory; mutation-checked. docs/stage2/GPU.md.
- [ ] d. Maxwell shader compiler (ETA restated 15 Dec: 1-2 weeks). docs/stage2/SHADERS.md.
  - [x] D1 instruction decoder (15 Dec): NEXUS's own opcode table for every GM20B encoding
    (operation, operand form, predicate, registers, constant buffer, immediates, branch targets;
    unknown words are Invalid). 185 known-case checks; random differential against envydis
    (envytools, MIT, built only as a test reference): 3 × 200,000 words, no differences, with
    operands compared on ~65,000 words and branch targets on ~140 per run; three planted bugs
    caught. CI job `shader-reference`: passed on `0b82f94` and `598c8d4` (4 seeds x 200,000 words,
    envydis built in CI from the pinned commit).
  - [x] Shader program header parser (15 Dec): stage, local memory, call stack, geometry output,
    attribute maps (VTG and pixel layouts, interpolation modes, render-target outputs);
    inconsistent headers refused with the reason. 2,607 checks against positions derived
    independently from the specification's tables; four planted offset bugs caught.
  - [x] Control flow (15 Dec): basic blocks with the SSY/SYNC and PBK/BRK stack resolved
    statically; calls, indirect jumps, condition-code branches and stack conflicts refused by
    name. 23 checks; four planted bugs caught.
  - [x] IR, translator and IR interpreter (15 Dec): first instruction set (float add, multiply,
    fused multiply-add, min/max, MUFU RCP/RSQ/LG2/SQRT, FSETP, ISETP, IADD, MOV, SEL, LOP32I with
    their modifiers); unsupported instructions and modifiers refused by name. 55 checks; test
    encodings checked with envydis; seven planted bugs caught.
  - [ ] Remaining instructions (memory and attributes next, then integer/logic, then textures).
  - [x] Data-flow optimiser (forwarding, liveness, dead writes and values): 20,000 random
    programs give identical interpreter results; four planted bugs caught.
  - [x] SPIR-V generation (test compute entry point), spirv-val and a lavapipe differential in
    CI (job shader-vulkan, software rendering): 2,941 random programs agree with the IR
    interpreter on `18786d1`. Found and fixed on the way: a repeated decoration, denormal
    requests, NoContraction, signed-zero min/max in the interpreter, generator reproducibility.
  - [x] Vertex and fragment entry points (attributes, interpolation, LDC, colour outputs, KIL),
    validated by spirv-val and a vertex+pixel differential on lavapipe (934 pairs, no
    differences on `24cce02`).
  - [x] Shader cache (persistence, invalidation) and command-processor integration: draws read,
    compile and hand programs to the renderer interface (test_gpu_draw, test_shader_cache).
  - [x] Integer, logic, conversion and set instructions (67 known cases).
  - [x] XMAD, IMAD, RRO + SIN/COS/EX2, FMZ, half conversions and pairs (HADD2/HMUL2/HFMA2),
    carry chains, S2R (indices, Y direction, invocation id), local and global memory and
    atomics (16 Dec); known cases checked with envydis, compute differential on lavapipe.
  - [x] Textures (16 Dec): TEXS/TLDS/TLD4S/TEX/TLD/TLD4/TXQ/TXD with arrays, cube, depth
    compare, levels, gradients, offsets; register layouts from nouveau (read in UAM's copy, facts
    only); texture differential on lavapipe (800 programs on fixture textures, no differences).
  - [x] Pixel depth output; geometry and tessellation control/evaluation stages; draws compile
    all five stages.
  - [x] Real shader samples: 13 GLSL programs written for NEXUS, compiled by UAM in CI; 13 of 13
    translate with valid SPIR-V (ratchet).
  - [x] SPIR-V generation with spirv-val in CI; untranslated instructions reported by name.
  - [ ] Real-GPU validation (needs hardware; lavapipe only so far).
  - Step D summary and the list of what is refused: `docs/stage2/SHADERS.md`, "Step D".
  - **Step D complete (16 Dec 2026)** within that scope: geometry and tessellation draws on
    lavapipe (746 random cases, no differences, `07b35fa`) were the last validation.
- [ ] e. Vulkan renderer (started 16 Dec):
  - [x] E1 Vulkan access: Khronos headers vendored (Apache-2.0 OR MIT, pinned), Vulkan loaded at
    run time (no link-time dependency), device creation with feature negotiation (what is missing
    is recorded, not assumed), buffers, one-time submission. Runs on lavapipe in CI.
  - [ ] E2 guest state to Vulkan (in progress): `VulkanRenderer` draws non-indexed draws into
    colour targets in guest memory (pitch and block-linear, read before and written back after),
    with vertex streams, constant buffers, viewport 0, surface clip and scissor, write masks and
    cached pipelines from the compiled shaders of all five stages. Everything else is refused
    with a gap. Indexed draws (8/16/32-bit, base vertex, primitive restart for strips) and
    instances. 19 checks on lavapipe (`tests/test_vk_renderer.cpp`); no GPU hardware. Details,
    gaps and unconfirmed semantics: `docs/stage2/RENDERER.md`. A draw now runs end to end
    from libnx's nvdrv client code (nvmap, address space, channel, SUBMIT_GPFIFO) to pixels in
    guest memory (`tests/test_draw.c`, lavapipe). `nexus_run --vulkan [--frames DIR]` attaches
    the renderer to guest runs. Still to do in E2: inline indices, and a draw from a real
    program's pushbuffer (deko3d homebrew).
  - [ ] E3 textures (in progress): TIC/TSC decoding (open-gpu-doc clb197tex.h), handle ->
    header/sampler indices, 1D/2D/2D-array/3D textures with all levels and layers (pitch and
    block-linear, envytools' level layout), uncompressed, BC, ETC2/EAC and ASTC formats,
    swizzles, samplers (filters, address modes, anisotropy, LOD, fixed border colours).
    Checked on lavapipe (`test_vk_renderer`, `test_texture`). Done since: cube maps,
    integer textures, global memory (base pointers traced to constant buffers at compile time,
    guest windows mapped through the translation table, written back after stores). Still to
    do: depth textures and shadow sampling, a texture and surface cache across draws.
  - [ ] E5 compute (in progress): QMD 01_07 launches with constant buffers, global memory,
    shared memory and barriers, semaphore releases (lavapipe). Still to do: textures in compute,
    device limits.
  - [ ] E4 (in progress): CLEAR_SURFACE (colour, depth, stencil; clear rectangle, scissor,
    viewport clip), depth targets (Z16, ZF32, S8Z24, Z24S8, X8Z24) with depth test/write/func,
    blending (common and per-target state, separate alpha, constants), one-sided stencil. Still
    to do: the front-face orientation (culling, two-sided stencil, the front-face input), logic
    operations, points/lines, presentation in the front end. Done since: alpha test (compiled into
    the pixel program), cube maps, integer textures, inline indices, 2D copies.

## Decisions taken (and why)

- Recompiler stopping point (09 Dec 2026), following the instruction to balance CPU work against
  the unimplemented systems:
  - **Native FP/SIMD arithmetic is deferred.** Pre-decoded interpreter fallbacks keep it exact,
    and FP-mixed code already runs 1.8x faster.
  - **The persistent translation cache is deferred.** Compiling costs about 0.03 to 0.1 ms per
    block, and a versioned on-disk format is premature while the IR is still changing.
  - **Block linking and native IT/BX are deferred.** Each is a measured but bounded cost.

  All of these come back once real titles can be profiled.

- Recompiler: one Jit per process under the single-host-thread kernel (one code cache sees every
  write); exact instruction counting (blocks are skipped when the slice budget is smaller than
  the block) so runs stay identical to the interpreter's; translations always follow the current
  code (stricter than the A57's incoherent I-cache, never less correct).

- Test homebrew uses NEXUS's own freestanding runtime (clang + lld, no libnx): devkitPro is not
  available offline in the development sandbox, and this keeps the test fully reviewable.
- Scheduler phase 1 is deterministic and single host thread (KERNEL.md section 9).

## Tests run (latest)

- Step 5c (local): 40/40 ctest Release (clang), 39/39 ASan+UBSan (GCC); `ipc_vs_libnx` 303 checks
  with GCC; `gpu_command_processor` 37.
- CPU (15 Dec): AArch32 vs QEMU 10.2 (`a32_vs_qemu_{1,2,3}`, CI only: QEMU is not in the
  workspace), 3 x 4000 instructions x 3 states each. **Correction (15 Dec, 15:40):** this was
  recorded as "no difference", but from the strengthened generator (`3e7433e`) onwards seed 3
  failed in CI (runs 49541315166 and 49543470581, not noticed at the time): VCVT fixed to float
  rounded with FPSCR.RMode instead of to nearest. Fixed in `598c8d4` (see REGRESSION_HISTORY);
  CI run 49563665026 for `598c8d4`: all jobs passed (Linux including `a32_vs_qemu_{1,2,3}` and
  the ASan/UBSan suite, Windows, arm64 hardware, shader-reference). Three planted bugs (EOR, SSAT,
  VADD NaN operand order) were all caught on a temporary branch (`feature/qemu-mutation-check`,
  approved for deletion; CI runs 49540895569 and 49541335985). The planted changes, for repeating the
  check: EOR result `^ ((a & 0xFF) == 0x7F)` in `a32_interp.cpp`; SSAT #8 saturating to 7 bits;
  VADD with its operands swapped (`fp::Add(f, m, n, c)`) in `a32_vfp.cpp`. QEMU reported e.g.
  `ssatle r8, #8, r6, lsl #24: r8 qemu ffffff80 nexus ffffffc0` and
  `vadd.f32 s0, s6, s1: d0 qemu 7ff80000ffffffff nexus 7ff800007ff80000`.

- Step 5b (local): 38/38 ctest Release (clang), 37/37 ASan+UBSan (GCC); `ipc_vs_libnx` 298 checks
  with GCC. CI for `8e24168` (5a): Linux, Windows, arm64 passed.
- Step 5a (local): 38/38 ctest Release (clang), 37/37 ASan+UBSan (GCC, which also builds libnx's
  nvchannel.c); `ipc_vs_libnx` 247 checks; guest_kernel 55/55 in every mode.

- Step 2, 32-bit processes (local): 18/18 ctest Release; 17/17 ASan+UBSan. CI `a56f011` green.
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
