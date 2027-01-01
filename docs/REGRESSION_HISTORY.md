# Regression and bug-fix history

Each entry: problem · diagnosis · cause · files · fix · test · how to recognise it again.
Newest first.

## CI and delivery

- **Creating a branch re-ran the private delivery** (15 Dec 2026). Pushing the new `engine-dev`
  branch started `nexus-deliver`, because GitHub counts every file as changed when a branch is
  created, so the `.github/deliver-request.json` path filter matched. The workflow replaced the
  0.9.13 draft with a new draft made from the same two CI runs (the files passed their SHA-256
  and commit checks; it stayed a draft, no tag, nothing published). The run was cancelled after
  the upload had finished.
  - **Fix:** `nexus-deliver` skips pushes whose `before` commit is all zeros (a new branch).
  - **Recognise it:** a `nexus-deliver` run on a push that did not change the request file.

## Stage 2 (engine/nexus, not in any release build)

### The first two commercial games on the independent engine (24 Dec 2026, the user's Windows PC, RTX 4060)

Both stopped within five seconds; two unrelated causes.

- **Final Fantasy Resonance (0100606026F12000, 1.0.0): "message to fsp-srv without the SFCI magic", then `svcBreak`.**
  Cause: `CloneCurrentObject(Ex)` on a session that had been made a domain gave a session that was no domain. The clone must reach
  the same domain; a program opens several sessions to `fsp-srv` this way and uses an object's id on any of them. The next message on
  the clone starts with a domain header, which NEXUS read as a CMIF header. Files: `kernel/ipc.cpp`, `kernel/kernel.cpp`.
  Test: `guest/game_test.c` ("clone of a domain session"): stopped with the same message before the fix. Whether the game then goes on
  is **not known**: it has to be tried again.
  Why no test had it: homebrew uses the clones of a domain only when several threads wait for files at once.
- **Zelda: Ocarina of Time (0400486024DEC000): "pointer authentication branch" at the program's start.** Not a fault: the game is made
  for the Switch 2, whose processor (ARMv8.3 and later) has instructions the Switch's Cortex-A57 does not; its graphics
  and system calls differ too. The independent engine now says that it is a Switch 2 game before starting it.
- **What the next stop leaves behind:** `Engine/independent/reports/<title id>.trail.txt`: the last requests with their results, where modules
  were loaded, and where every thread was. `svcBreak`'s message has the result code the game gave up with and the callers.

### The Windows window test and the mouse (CI, 24 Dec 2026)

`fde6508`: "the game holds the mouse" failed on Windows while "the mouse turns the camera", before and after another program was in front, passed.
The test took "confined to less than the screen" for "held"; a NEXUS window that fills the runner's screen confines the cursor to
all of it. The test now also asks whether the cursor is hidden, and says what it found.

### Three things that only a real graphics card would have shown (found by reading, 24 Dec 2026)

Everything runs on software Vulkan here, which has one kind of memory and hardly any limits. Compared with what drivers of real cards report:

- **Pictures came back through memory that the processor reads very slowly.** The first mappable kind of most cards is write-combined; the write-back of render targets used it. It takes
  a cached kind now (`PickHostMemory`, `gpu/vk/limits.h`, tested with the lists of several cards), and one buffer again and again instead of a new one each time.
- **Vertex and index data that is kept had an allocation for each range** (from 2 KiB on). Windows drivers often allow 4096 in all; past that, the next texture fails and the game stops.
  Blocks of 16 MiB now (`Device::Kept`; `test_vk_device`: 5,000 buffers in fewer than ten).
- **Samplers were kept without a limit**; NVIDIA's drivers allow 4000. Made anew past 2000 (`TrimSamplers`; `test_vk_renderer` runs with a limit of 4).

None of it was seen on a card, and what it gains there is not measured.

### A key was dead after a NEXUS screen closed (24 Dec 2026)

Found by `engine_game` under the address sanitizer, which failed once: a press that ends the game was never seen. Keys held while NEXUS Home or a dialog closes are not presses in
the game until they are let go (`Session::Loop`, `held_`). When the release and the next press came between two looks at the keyboard, the engine saw no release, and the key did nothing
until it was pressed yet again; during play such a second press was taken for one long one. `HostInput::again` tells it now: up for one look, then down. Reproduced on purpose in
`test_engine_game` (three of three before, none of four after). Keyboard and mouse buttons, all systems. Whether it is what stopped Quake's test once (below) is not known.

### A save could be reported as failed on Windows (found by reading, 24 Dec 2026)

Windows does not move a directory while a file in it is open. A virus scanner opens new files, and a commit moves two directories: the game would have been told `TargetLocked`,
which many treat as fatal. `HostFileSystem::Commit` now tries again for up to a second; `test_save_commit` holds a file open for 0.2 s (Windows). What a program wrote to a file that it
had not closed could also be missing from the commit (the C library's buffer): files have no such buffer now. No report of either from a user; the saves on disk were never damaged by it.

### Quake stood still in the Windows window once (CI, 24 Dec 2026, `de08009`)

3 different pictures of 21, where nine runs before had 23 of 23; the film decoders were the only change. Not explained: the pictures' colours point to its menu, that is a
simulated key press that did not arrive. The test now records the frame rate as well, which tells a menu from a game that stopped. The next run (`e0063f0`) had 17 of 17 different pictures, at 3 frames a second on that machine, so the cause stays unknown. Found while looking, and fixed: a
key held while the keyboard went to NEXUS's page and back was forgotten (`host/window_win32.cpp`).

### Which engine ran was not said, and could be the wrong one (NEXUS, 24 Dec 2026)

- **Seen:** the user measured the production engine for an hour believing it was the independent one. The setting takes effect when NEXUS starts
  again; until then games started on the old engine without a word. NEXUS's log, the diagnostic files and the compatibility records
  said "0.8.0" for sessions on either engine.
- **Checked:** the choice is saved, read at the start, and survives a restart (the 01:10 session loaded the right library). There is no path that
  falls back to the production engine after an error.
- **Fix:** `Emulator.Identity()` names the loaded engine and is used everywhere (loading screen, running game's card, performance
  bar, Settings, log, diagnostics, compatibility records); a game does not start while the loaded engine is not the chosen one.
  Test: `TestEngineIdentity`.

### Three waits and settings games rely on (independent engine, 23 Dec 2026)

Found by comparing with Lichii what games ask for, not by a game; none was visible in the tests before.

- **A GPU fence wait held the whole service call.** `/dev/nvhost-ctrl` waited inside the ioctl. The console arms an event
  and returns "timeout" at once; the game then waits on the event. Files: `horizon/nvdrv.cpp`. Test: `test_nv.c`.
  An event used again while still signalled had to be cleared when armed.
- **Drawing began from zeroed GPU registers.** Games never write some that the console's driver sets. Files:
  `gpu/engines.h` (`Maxwell3D`), docs/research/GPU_FACTS.md. Recognise it by: pictures missing entirely, or drawn
  with one colour channel or no depth range.
- **`time` had no shared memory (command 20).** Every game made with a current SDK reads its clocks there.
- **Status froze with a dialog closed by the game:** `StatusJson` took its lock twice (never committed; caught by
  `test_engine_game`).

### Threads that hang when one is moved between cores (independent engine, 23 Dec 2026)

`guest_smp_jit_core-threads` ran for ever in about 1 of 15 runs (a host thread per core only). Found with the stacks of
the hanging process (`gdb -p`): two causes.

- **SetThreadCoreMask never came back:** it waited until the thread was on *no* core, and the thread's new core had
  picked it up before the waiting one looked again. `WaitUntilOffCore` waits for the cores it may no longer use.
- **A thread that calls the kernel all the time never let an equal one run:** turns were changed only at the end of a
  slice, which such a thread never reaches. Both schedulers now look at the turn after a kernel call too.
- **Test:** `smp_test` moves a running thread 500 times; the engine before the fix hangs there every time.

### What only a long run showed (independent engine, 23 Dec 2026)

Found by 400,000 random operations (`test_vk_residency 400000 78`) and by the guest game in a window for minutes
(`/proc/<pid>/maps`, VmRSS), not by any test that lasts seconds:

- **Crash after about 100,000 draws on llvmpipe:** a descriptor pool was replaced only when the driver called it full, and
  llvmpipe never does; each set there is a mapping, and Linux allows 65,530. `Device::AllocateSet` counts for itself.
- **11 MB a second with a game that draws with the CPU only** (or shows a film): the presenter's upload buffers were
  recycled at the next draw, which never came. The presenter begins an operation of its own.
- **A wrong pixel in a halved 2D copy:** its point samples lie exactly between two texels, and `vkCmdBlitImage` took the
  other one. Such copies go through guest memory.
- Kept as tests: `vk_residency_long` (12,000 operations, and the number of mappings at the end).

### Everything clipped away on one driver (independent engine, 23 Dec 2026)

- **Symptom:** nothing drawn on SwiftShader when a program writes one of several enabled clip distances; fine on llvmpipe.
- **Cause:** the other elements of `gl_ClipDistance` were never written, which Vulkan leaves undefined. Generic outputs and
  inputs had the same hole.
- **Fix:** defaults for all outputs, constants for inputs nobody writes (docs/stage2/RENDERER.md).
- **Recognise it:** results that differ between drivers. Run the renderer tests on a second one.

### A common depth format refused; texture uploads byte by byte (independent engine, 23 Dec 2026)

- **Symptom:** a game with a 32-bit float depth and stencil target (ZF32_X24S8) would stop at its first draw; loading
  would be slow. Found by reading the list of refusals, not by a game.
- **Fix:** `DepthLayout::ZF32X24S8`; `gpu/surface_copy.h`. When a list of gaps is written, order it by how many games use each.

### Graphics state that was accepted and ignored (independent engine, 23 Dec 2026)

- **Symptom:** none in the tests; in a game, shadows with stripes (no depth bias), filled wireframes, wrong flat colours.
- **Cause:** the 3D engine stores every register; state that no code read was silently without effect: depth bias, polygon
  mode, the provoking vertex, clip plane enables, read-only depth. Indexed draws with a vertex offset were refused, because
  deko3d also writes `SET_VERTEX_ID_BASE` for them.
- **Fix:** every state method of the class was compared with the code (docs/stage2/RENDERER.md, "State that the engine only
  stores"): carried out, or refused when switched on (`UnsupportedState`). When a method is added to the engine's tables,
  decide which of these it is.

### Threads of the independent engine: traps met while building them (22 Dec 2026)

- One stopped GPU channel silenced all the others with the GPU thread on: the error was kept for the whole GPU. It
  belongs to the channel and is reported once (`gpu/gpu_thread.cpp`).
- "Every thread is waiting" although one had just been woken: its core had not picked it up yet. `Kernel::Stuck` looks
  for runnable threads too.
- Two equal threads did not share a core: the turn's clock started again at each return to the kernel
  (`Thread::turn_ticks`).
- A guest that yields in a loop kept the kernel's lock from the core it waited for. A yield now also gives up the host's
  processor.
- The controllers' shared memory was written in an order that a reader on another core could misread
  (`horizon/hid.cpp`, `Slot`).

- **`jit_vs_interpreter` crashed on real ARM64 processors** (22 Dec 2026, CI job `arm64`, since `6d2a4b2`).
  - **Diagnosis:** `jit_check` was given a crash handler; it printed SIGILL and the host word `64226420`.
  - **Cause:** the AArch64 decoder took words of the SVE group (bits 28:25 = 0010) for SIMD. The interpreter carried
    them out, and the ARM64 back end hands SIMD instructions to the host as they are. The simulated ARM64 host uses
    the same decoder, so it agreed. (The console's processor has no SVE, so games do not contain such words.)
  - **Fix:** `cpu/a64_decode.cpp`: groups 0-3 are unsupported. `jit_check --simd` now also makes scalar forms.
  - **Test:** `test_cpu` decodes 4 million words and checks each one's group.

- **A store with writeback into its own block lost the new base** (22 Dec 2026, found by `jit_check` seed 9).
  When a store changes translated code, the block leaves before the next instruction. The pass that removes
  overwritten register writes (`RemoveRedundantState`) did not count that as an exit, so the base register's update
  was dropped if a later instruction of the block overwrote it. The start of the instruction after a store now counts.
  `test_jit` has the case (it fails without the fix).
- **`test_disk_cache` crashed on Windows** (22 Dec 2026). `setvbuf` with line buffering and size 0 is an invalid
  parameter for the Windows C runtime, which ends the program. The test now runs unbuffered. The engine is not affected.

- **Shaders were compiled without the device's denormal mode** (22 Dec 2026, found while adding the disk cache).
  `caps.denorm_mode` was measured but never given to the shader compiler's configuration. `DiskCache` now passes
  it, for the engine library and for `nexus_run`. `test_disk_cache` checks it.
- **A shader cache could not be saved twice on Windows** (22 Dec 2026, found by reading; not seen in use).
  `std::rename` does not replace an existing file there. `std::filesystem::rename` does.
- **`test_engine_game` failed once on its touch check** (22 Dec 2026), then passed three times alone. Tests with a
  window ran side by side on one X server, sharing its pointer and focus: the likely cause. They now run one
  at a time (`RESOURCE_LOCK display`).

- **The Windows job failed after the audio renderer was added** (22 Dec 2026, `bf84d74`).
  - **Likely cause:** `tests/test_audren.cpp` used `M_PI`, which the Windows headers do not define. The
    log cannot be read from the workspace, so this is inferred from the source.
  - **Fix:** `std::numbers::pi`. The job now also reports its first errors as annotations.
  - **Recognise:** only `windows` fails, in the build step.
- **"JIT same as interpreter" failed in slow builds only** (22 Dec 2026, ASan). The runs' guest results were
  identical; ALSA had logged a second attempt to open the missing sound device, which NEXUS retries on the
  host's clock. ALSA's own logging is now off (NEXUS reports the reason itself), and `compare_runs.py`
  runs without a sound device.
- **An empty string sent to a library applet copied from a null pointer** (22 Dec 2026, found by UBSan,
  `horizon/applets.cpp`). Fixed; `test_services.c` covers it under ASan+UBSan.

- **deko3d's own command streams stopped the GPU** (found 22 Dec 2026 by building deko3d for the
  host and running it on NEXUS's GPU; all fixed in `361b850`, before any release).
  - **Causes:**
    - A macro loop ended after one pass: the exit bit in the delay slot of a *taken* branch must
      be ignored.
    - Methods with no handling: the macro shadow RAM modes (macros read what was written before,
      not the register's reset value), `SET_FALCON04`, `MEM_OP_A/B`, the Z-cull and decompress
      methods.
    - Every point draw was refused, because deko3d always leaves point sprites and the size
      attribute on; and its blend option for floats.
  - **Test:** `tests/deko3d`, CI job `deko3d-host`.
  - **Recognise:** a gap naming a macro, a `0x0800`-range method or point sprites at start-up.
- **Conditional rendering was ignored, and semaphore reductions were written as plain values**
  (since the 3D engine's start; fixed 22 Dec 2026, before any release). Two silent errors against
  NEXUS's rule that nothing is skipped without a gap.
  - Transform feedback (`SET_STREAM_OUTPUT`) was ignored in the same way; it now works (test 25c).
  - **Cause:** `SET_RENDER_ENABLE_A..C` were recorded as state and never looked at, so a draw
    that an occlusion query should have hidden was drawn. `SET_REPORT_SEMAPHORE_D`'s
    REDUCTION_ENABLE was not read, so deko3d's `dkCmdBufSignalVariable` with add, and, or, xor
    stored the operand. REPORT_ONLY (deko3d's timestamps and counters) was refused.
  - **Fix:** `RenderEnabled` in `gpu/engines.cpp` for draws, clears, launches and copies; the
    reductions; `gpu/vk/counters.h`.
  - **Test:** 25b in `test_vk_renderer`; `Reports` in `tests/deko3d`.
- **Compute launches could not read texture buffers** (since texture buffers were added in
  `7bb73c0`; fixed 22 Dec 2026). The compute pipeline's layout declared every texture as an image
  with a sampler. lavapipe accepted the mismatch, so the test passed.
  - **Fix:** `Dispatch` declares texel buffers as such.
  - **Recognise:** validation errors about descriptor types, or nothing read, on a real driver.
- **A launch could miss an earlier launch's stores to the same memory** (fixed 22 Dec 2026). The
  barrier after a program that writes guest memory in place covered the host only. It now covers
  later programs too. Not seen on lavapipe, which runs work in order.
- **`a07d88e` was pushed with a failing `test_texture`** (22 Dec 2026; fixed in `7bb73c0`). The full
  test suite had not been run before the push. Pushes now go through a script that runs it.
- **Windows-only build breaks from new code** (22 Dec 2026; found by the Windows CI job, fixed the
  same day; never in a release).
  - **Causes:**
    - The texture cache's view key put `VkComponentSwizzle` values into a braced list of `u64`.
      That enum is signed under the Microsoft ABI, so it is a narrowing error there (fixed in
      `92f54c3`).
    - The WASAPI sink called `std::min` after `windows.h`, whose `min` macro broke it (fixed in
      `8290898` with `NOMINMAX`).
  - **Recognise:** code that builds on Linux and fails on clang-cl. Cast enums explicitly in
    braced lists; define `NOMINMAX` before `windows.h`.
- **LeakSanitizer failed the audio tests on machines without sound hardware** (22 Dec 2026;
  fixed in `8290898`).
  - **Cause:** libasound allocates and never frees when `snd_pcm_open` finds no card. The sink
    then unloaded the library, so the leak's stack could not even be attributed to it.
  - **Fix:** sound libraries stay loaded once opened, and `tests/lsan.supp` suppresses leaks
    inside libasound and libpulse for the audio and engine_abi tests.
  - **Recognise:** a leak report whose frames are `<unknown module>` under `OpenAlsaSink`.

- **The depth clip range was read from the wrong register, and deko3d's normal clip control was
  refused** (since the renderer's start; fixed 22 Dec 2026, before any release).
  - **Problem:** the renderer took bit 0 of `SET_VIEWPORT_CLIP_CONTROL` (0x193C) as the −1..1 /
    0..1 clip range, and refused `PIXEL_MIN_Z/MAX_Z` CLAMP as "depth clamping".
  - **Cause:** the range is a separate method, `SET_VIEWPORT_Z_CLIP` (0xD7C). open-gpu-doc
    `clb197.h`, rnndb `DEPTH_CLIP_NEGATIVE_Z` and deko3d `SetDepthMode` all say so. deko3d writes
    0x181D or 0x101A to 0x193C for every rasterizer state, so the pixel clamp bits are always
    set, and bit 0 is clear whenever depth clamp is on. So every deko3d-style draw would have
    been refused, and depth clamp would have been reported as the −1..1 range.
  - **Found by:** reading deko3d's `gpu_3d_base.cpp` and `gpu_3d_state.cpp` while implementing
    depth clamping.
  - **Fix:** `gpu/vk/renderer.cpp` reads the range from 0xD7C, using `VK_EXT_depth_clip_control`
    for −1..1, and maps `GEOMETRY_CLIP` with the pixel clamp bits to Vulkan's depth clamp. The
    renderer tests and `test_draw.c` now set 0xD7C for 0..1.
  - **Test:** 15c uses deko3d's two values.
  - **Recognise:** a gap saying "depth clamping … not supported" or "−1..1" for a guest that
    never asked for either.

- **A compute launch using global memory in place could read render targets that were not yet
  written back** (introduced in `0a6aed3` on 16 Dec 2026; fixed 17 Dec 2026, before any release).
  - **Cause:** an edit script inserted the "write back render targets before in-place global
    memory" step for Draw and Dispatch. Its second pattern matched inside the first insertion,
    so Draw got the step twice and Dispatch never got it.
  - **Found by:** reading the code while adding batching.
  - **Fix:** the step is in Dispatch, and Draw has it once.
  - **Test:** `test_vk_renderer` ("batching": a clear, then a compute launch reading the target
    through global memory). Removing the step fails it.
  - **Recognise it:** compute results based on a render target's old contents.

- **Global memory past 64 MiB from a base pointer went to a scratch area; unmapped reads could
  return another access's data** (16 Dec 2026).
  - **What went wrong:** each traced base pointer got a copy of at most 64 MiB from the pointer.
    Accesses further on, before the pointer, into the next mapping, or through untraced
    pointers were wrong or refused. All unmapped accesses also shared one scratch word, so a
    read of unmapped memory could return what a store to another unmapped address had left
    there.
  - **Cause:** a fixed window in place of resolving guest GPU addresses to their backing, and
    no miss handling in the shaders.
  - **Files:** `gpu/vk/global_memory.{h,cpp}`, `gpu/vk/device.{h,cpp}`, `gpu/shader/spirv.cpp`,
    `common/guest_memory.h`, `common/host_alloc.h`, `memory/address_space.{h,cpp}`,
    `gpu/gpu.{h,cpp}`.
  - **Fix:**
    - With `VK_EXT_external_memory_host`, guest memory is imported and used in place, with
      every GPU mapping in a sorted table that the shaders binary-search.
    - Otherwise, whole mappings are copied, with no cap.
    - Loads and atomics that miss give 0.
  - **Found while fixing it:** the view's cache, keyed by address-space pointer and a per-object
    counter, served a stale table when a new address space was created at a freed one's address
    (an ABA problem). Map generations now come from one process-wide counter.
  - **Test:** `test_vk_renderer` ("global memory beyond the old 64 MiB window", both paths);
    `test_memory` (`TestHostRuns`). Three mutation checks fail them.
  - **Recognise it:** shader data that is right near a buffer's start and wrong far into it; a
    read of an unmapped address that returns non-zero.

- **Compute launches were not checked against the device; full-size shared memory could not
  run** (16 Dec 2026, found while adding device-limit checks). The shader compiler capped
  blocks at a fixed 1024 threads, the renderer capped grids at a fixed 65535, and nothing
  compared the block shape, shared memory or descriptor counts with the Vulkan device. The
  shared-memory array also had one spare word for out-of-range accesses. On a device whose
  `maxComputeSharedMemorySize` equals Maxwell's 48 KiB, a guest launch using all of it would
  have asked for one word more than the device allows.
  - **Cause:** fixed numbers in place of `VkPhysicalDeviceLimits`; the spare word.
  - **Files:** `gpu/vk/limits.{h,cpp}` (new), `gpu/vk/device.{h,cpp}`, `gpu/vk/renderer.cpp`,
    `gpu/shader/spirv.cpp`.
  - **Fix:** the device's limits are checked before submission, and refused with the limit
    named. Larger grids are split with `vkCmdDispatchBase`. Out-of-range shared stores and
    atomics are skipped by a branch, so the array is exactly the declared size (cache format 13).
  - **Test:** `test_vk_limits` (minimum limits); `test_vk_renderer` (shared memory at lavapipe's
    exact limit, an oversized block, a 65537-block grid). Mutation checks fail both.
  - **Recognise it:** a compute launch that fails in `vkCreateComputePipelines` or crashes the
    driver instead of being refused by name; blocks with wrong `ctaid` values after a split.

- **Shader cache could serve a shader compiled for another interface; depth writes could be
  optimised away** (16 Dec 2026, found while adding textures and geometry). The cache key, the
  identity check on a hit and the cache file covered only the attribute types and the constant
  buffer binding base, not the texture binding base, the Y direction, the geometry input
  primitive or (later) the tessellation state. Separately, `CompileGraphics` told the optimiser
  only about colour and sample-mask registers, so the pixel depth register's write was dead.
  - **Fix:** `cache.cpp` hashes, compares and stores the whole `StageInterface` (file format 3);
    `LiveOutputs()` includes the depth register; `kShaderCompilerVersion` 2.
  - **Tests:** `test_shader_cache` (key per field, save/load of the new fields, `LiveOutputs`);
    removing either fix makes it fail.
  - **Recognise it:** a new `StageInterface` field must be added to `HashIface`, `SameIface`,
    `Save` and `Load`; a new pixel output must be added to `LiveOutputs`.
- **Texture offsets produced invalid SPIR-V for Vulkan** (16 Dec 2026, CI spirv-val on 4217e8f:
  `VUID-RuntimeSpirv-Offset-10213`, in the unit-test module and in the real sample
  `tex_gather_offset`). A register offset was emitted as the `Offset` image operand, which Vulkan
  allows only on gathers.
  - **Fix:** the translator knows a register's value when it was set from a constant earlier in the
    same block (`ConstValue`); such offsets become `ConstOffset`. A register offset on a fetch is
    added to the coordinates; on a gather it stays `Offset`; on sampling it is refused by name.
  - **Test:** `test_shader_textures` (constant and register offsets, the refusal); the CI texture
    differential and spirv-val cover the emitted modules.
- **Branches to a scheduling word refused** (16 Dec 2026, real sample `control.vert` compiled by
  UAM). nouveau's code generator branches to the start of a group (its scheduling word) when a
  block begins a group; the control-flow analysis rejected such targets.
  - **Fix:** `cfg.cpp` treats a target on a scheduling word as the group's first instruction.
  - **Test:** `test_shader_translate` "branch to a scheduling word" (fails without the fix).

- **Shader compiler output differed from the IR on Vulkan** (15 Dec 2026, CI job shader-vulkan,
  lavapipe). Found, in order: (1) an array type shared by two constant buffers decorated twice
  (spirv-val); (2) no denormal request, so the driver flushed denormals that Maxwell keeps;
  (3) float operations without `NoContraction`, which drivers may reassociate or fuse (case 476:
  IEEE `c2ec4c46`, lavapipe `c2ec4c48`); (4) the interpreter's `fmin`/`fmax` left the sign of
  zero to the C library, so its own results differed between GCC builds; (5) the random-program
  generator was not reproducible across compilers (unspecified evaluation order,
  `std::uniform_real_distribution`, floating-point contraction), which hid what CI saw. Each is
  fixed; lavapipe's own behaviours outside the specification are listed in
  `docs/stage2/SHADERS.md`. Lesson: a NaN- or zero-sign-sensitive comparison needs the IR to say
  which bits it defines; the interpreter now tracks that per value.

- **AArch32 VCVT fixed to float rounded with FPSCR's mode** (found 15 Dec 2026 by the QEMU
  differential, `a32_vs_qemu_3`). `VCVT.F32.S32/U32 Sd, Sd, #fbits` (and the F64 forms) always
  round to nearest even (Arm ARM: FixedToFP with FPRounding_TIEEVEN); NEXUS used FPSCR.RMode, so
  under the other modes results were one unit in the last place off
  (`vcvtlo.f32.u32 s12, s12, #12`: QEMU 493d31da, NEXUS 493d31d9; input 0xbd31d9ff, the exact value
  rounds up to nearest). The `vfp_vs_a64` pairing test had the same mistake: it compared the
  A32 form with A64 SCVTF/UCVTF under the same FPCR, but those follow FPCR. It now runs the A64
  side with RMode forced to nearest (mode "N"), and catches the old interpreter code (10 of 182
  pairs). Lesson: a CI failure went unnoticed for two runs because the result was read from the
  wrong run list; CI results are now checked per commit before they are recorded.

- **Recompiler: a 32-bit Thumb instruction across a page boundary looped forever** (found
  10 Dec 2026). The guest test program grew, and a `bhi.w` landed at 0x...FFE: its two halfwords
  were on two pages. The AArch32 front end runs such an instruction through the interpreter as a
  one-instruction block. That block then set the PC back to the instruction instead of to the one
  after it, so the thread re-executed it forever (`guest_kernel_thumb_jit` hit its time limit).
  The AArch64 front end has no such case, because A64 instructions are aligned and cannot
  straddle.
  - **Fix:** the block continues at PC + size. A change of PC, state or IT block, or a fault,
    still stops it inside the helper.
  - **Regression test:** `test_jit` "T32 instruction across a page boundary". It fails without the
    fix.
  - **Recognise it:** a Thumb thread spinning at one PC whose address ends in ...FFE under
    `--jit`, while the interpreter run is fine.

- **Recompiler: an AArch64 PC with bit 62 set was taken for an AArch32 block** (found before
  commit by `jit_vs_interpreter`, which crashed). Adding AArch32 blocks made the cache key "PC |
  bit 62 (| bit 61 for Thumb)". A random 64-bit `RET` target with bit 62 set then looked up, and
  translated, an AArch32 block. Its fallback immediate was read as a decoded-instruction
  pointer, and the program crashed.
  - **Fix:** AArch64 PCs with any of bits 63..61 set are never looked up; such PCs are never
    mapped, and the interpreter reports the fault.
  - **Regression test:** `test_jit` HighPcTest.
  - **Recognise it:** a crash in the Jit after a branch to a wild address.
- **Benchmark only: the A32/T32 branchy workload looped forever.** llvm-mc leaves `BL` to a local
  label as a relocation (BL to itself) in an unlinked object. `gen_jit_bench.py` now links with
  ld.lld before extracting the code; the AArch64 words are unchanged.

- **Recompiler (found before commit by `jit_check`), three bugs:**
  - **Dead-store pass:** it removed a `SetX` that a later `GetX` of the same register still read
    from the State.
  - **Unaligned PC near a page end:** a `RET` to an unaligned PC near the end of a page produced
    an empty block, so `Run` spun forever. The validator now rejects empty blocks; such PCs are
    a one-instruction interpreter block.
  - **Stale translation:** a store into the running block's own later instructions ran the old
    translation. Writes are now watched and the block leaves at the next boundary.
  - **Regression tests:** `test_jit` (SMC cases, budgets, edge operands) and `jit_check`.
- **AArch32 NEON: 64-bit VQSHL/VQRSHL (register) by 64 or more gave wrong saturation** (found
  before commit by `neon_vs_a64`). The shift was clamped to 65 and applied to a 128-bit
  intermediate, which overflows for 64-bit elements. Shifts of at least the element width now
  saturate directly (any non-zero value). Recognise it: a 64-bit saturating shift returning 0 or
  the opposite-signed limit.
- **CI only: `gen_a32_programs.py` failed with newer ld.lld** ("section '.text' address (0x1000)
  is smaller than image base"). LLD 18 accepted linking `.text` at 0x1000; newer LLD needs an
  explicit `--image-base`. Fixed by passing `--image-base=0`; the generated words are unchanged.
  Recognise it: the Linux job's "Generated test files are up to date" step fails in `ld.lld`.
- **Thumb: BX/BLX to an ARM address stayed in Thumb state** (found before commit by the T32
  program tests). `BXWritePC` set the T bit for odd targets but never cleared it for even ones;
  ARM-state code could not notice. Recognise it: ARM code executed as Thumb right after a BX/BLX.
- **Thumb: LDM/STM/PUSH/POP accepted unaligned addresses** (found before commit by
  `t32_equiv_check.py`); block transfers always need word alignment, as the A32 handler already
  enforced. Other decode errors found before commit by `t32_decode_check.py`: should-be-zero bits
  treated as UNDEFINED instead of UNPREDICTABLE, multiply bits 7:6 not checked, stores with Rt = PC
  accepted, SETEND mis-decoded, ADDW/SUBW SP, SP rejected, SEL rejected when Rn != Rm.
- **FCVT to half precision with FPCR.AHP = 1 lost the sign of a NaN input.** Found by the new
  hardware differential check (`tools/hw_check_a64.cpp`, arm64 CI runner): hardware returns
  0x8000 for a negative NaN, NEXUS returned 0x0000. Cause: `ConvertMode` returned `Zero(to, false)`;
  the Arm ARM's FPConvert returns `FPZero(sign)`. The Python oracle (`tools/fp_oracle.py`) had the
  same misreading, which is why the oracle tests passed: both were fixed. Recognise it: a
  NEXUS-vs-hardware mismatch whose fpcr has bit 26 set. Lesson: an oracle written from the same
  reading of the manual as the code cannot catch that reading; the hardware check can.
- **Windows (clang-cl) link failure: `__udivti3`/`__umodti3` undefined.** FDIV used 128-bit
  division, which needs a compiler-rt helper that the MSVC runtime lacks. Found by the new Windows
  job in `nexus-core.yml`. Fixed with an explicit restoring division in `softfloat.cpp`; Linux CI now
  rejects any object that references these helpers.
- **CI only (LLVM 21): LDXP/LDAXP with Rs != 11111 accepted.** Rs is a should-be-one field; NEXUS
  now rejects it as it already did for LDXR. LLVM 18 accepts these words and LLVM 21 flags them,
  so `decode_check.py` skips only that version-dependent direction.

## 0.9.13 (in development)

- **Removed on purpose, do not bring back**: NEXUS's own Mii editor / 3D Mii (`web/mii3d.js`, the
  basic editor, `POST /api/profiles/{id}/miis`) and the "OOT Launch" startup animation
  (`web/bootoot.js`, `startup.animation`, `startup.ootHome`). The firmware Mii Maker launcher,
  Mii import, default/delete and the engine's Mii database hand-off (`mii.go`, `engine.go`) stay.
  Old `settings.json` files with the OOT keys are backed up once and rewritten without them
  (`dropRemovedStartupKeys`); guarded by `TestStartupAnimationMigration` and `startup_animation.py`.

## 0.9.12 (delivered as a private test build)

- **Cloud sync "Conflict needs attention" on the Steam Deck while Windows said "Synced".** A user's
  chosen menu controller (the Deck's built-in pad), its name, the engine input profile and user slot
  were synchronised as part of the user, so picking a controller on both devices made the user
  "changed on two devices" at every sync. These fields stay on each device now; waiting conflicts
  whose two versions hold the same content clear themselves; each conflict logs its reason.
  `TestAccountDeviceLocalControlsNoConflict` fails on the old code. Not verified on the user's Deck.
- **Linux AppImage: no GameBanana thumbnails in the mod menu.** The AppImage carried its own GLib
  but not glib-networking's TLS module, and the bundled GLib looked for it in Ubuntu's folder, so on
  SteamOS WebKitGTK had no HTTPS. GameBanana pictures now come through NEXUS (Go TLS, cached);
  the AppImage bundles libgiognutls.so with GIO_MODULE_DIR set in AppRun; CI checks it.
- **Game version stayed at the game file's version after an update.** The library now shows the
  newest update that applies (managed or in the games folder): `TestGameVersionFollowsUpdates`.
- **"Could not connect" said nothing about why.** A discovered session's host echo now tells a
  blocked game port (firewall) from an unreachable host: `TestMultiplayerNoAnswerExplained`.
- **UI tests controller_robust, profile_delete, game_request and shader_data "failing locally".**
  Not application bugs: the local runs used a fixture folder without `portable.txt`, so NEXUS used
  the test machine's own shared data folder (8 users left by earlier runs, old logs), unlike CI.
  With a portable fixture all four pass locally, as in CI. The test harness now refuses a data folder
  without `portable.txt`, which also keeps tests away from a real user's data.

## 0.9.8 (in development)

### Save lost when the disk was full (engine, from Lichii, patch 0056)
- **Cause:** a guest write or resize that needed room failed on a full host disk, and the engine
  told the game it had succeeded; a game that deletes and recreates its save file (Breath of the
  Wild) was left with a 0-byte save and its previous save gone.
- **Fix:** Lichii `6f2eddfae`: the write reports "not enough free space"; a file that can't get
  its size is not created; a move keeps its source until the copy is complete.
- **Test:** Lichii's own test (not included); engine build in CI. **Recognise:** a game says it
  could not save; the log has "Wrote … of … bytes" or "No room for".

### Keyboard and mouse: new risks to watch (engine patch 0055)
- **What changed:** the engine captures the mouse (SDL relative mode) for the mouse camera and
  sends the cursor as touch when free; keyboard bindings are written to the session ini for
  player 1 when the game has no controller profile.
- **Risks:** the cursor stuck hidden after a game (capture is released on focus loss and at
  shutdown); Esc taken by the game instead of freeing the mouse; a controller profile chosen for
  a game replaces the keyboard bindings (by design: the profile wins).
- **Tests:** `kbm_test.go` (bindings to engine parameters, conflicts, NEXUS shortcuts, profile
  rename/delete), `tools/uitest/kbm_settings.py` (capture, conflict, profile per game, restore).
- **Recognise:** no cursor after closing a game (press Alt, or click outside), or a key doing two
  things (Settings › Keyboard & mouse lists keys used twice).

### Windows: NEXUS closed at game start (engine shader cache, 20 Nov crash report)
- **Diagnosis:** the crash report decoded with the 0.8.1 engine's symbols:
  `__scrt_throw_std_bad_alloc ← new ← vector insert ← EncodeRecord ← CompactLog ← CacheWriter::Run`.
- **Cause:** `CompactLog` built the whole compacted shader file in memory (294 MB shared cache)
  while a Switch 2 game held its memory; the allocation failed and nothing caught it.
- **Files:** engine patch 0049 (`cache_file.cpp`, `cache_writer.cpp`).
- **Fix:** records are streamed to `file.tmp`, committed, then renamed; `std::bad_alloc` is caught
  and logged, and compaction is skipped.
- **Test:** engine build in CI. Not yet run on the PC.
- **Recognise:** a crash at game start with `CompactLog` in the stack, or the log line
  "shader cache compaction skipped".

### Update NSP shown as a base game
- **Cause:** identification used the program NCA's title ID, and an update's program carries the
  base game's ID. **Fix:** the package's .cnmt decides (nx.go `readContentMeta`).
- **Test:** `TestIdentifyPackageKindFromContentMeta`, `TestUpdatesNewestApplies`.

### Controllers screen swallowed the first press of a controller
- **Diagnosis:** found by `players_assign.py`: A on Player 1 opened "Controller for NEXUS menus"
  instead. **Cause:** the first press of a pad changes the pad in use, which redrew the screen;
  the player slots draw asynchronously, so focus went back by index to another control and the
  press went there. **Fix:** the pad in use only toggles a highlight (`Controllers.markActive`);
  `refreshList` waits for the slots and list before restoring focus (by label, then index) and
  never takes focus from a dialog. **Test:** `players_assign.py`.

### Profile icon picker: overlapping icons and A–F groups
- **Cause:** firmware icon files named like `0000B.png` were grouped by their last letter, and
  grid items had no fixed row height. **Files:** avatars.go, app.js, app.css.
- **Fix:** groups only from names of three or more letters; fixed-size grid cells.
- **Test:** a 300-icon fixture checked for overlaps at 1280×800 and 1920×1080 (none);
  `users_strip.py` for the Users strip and the profile page.
- **Note for tests:** run the fixture step with `go test -count=1`; a cached result writes no
  files and the library comes up empty.

## 0.9.3 (in development)

### Account page blank and Home account indicator missing (Windows, 0.8.1–0.9.2, 24 Nov)
- **Diagnosis:** Tom's `nexus.log` (24 Nov) shows the background synchronisation starting and
  never finishing before NEXUS was closed (27 s and 68 s runs; an earlier one took 1 min 13 s),
  and no interface errors. `Account.Status` counted unsent changes by reading every item, which
  waited for `artSyncMu`, held by `uploadCustomArt` for the whole of each picture upload, and
  read and hashed every custom picture each time.
- **Fix:** the count is worked out in the background (`accountpending.go`, at most 150 ms wait,
  then the last count); picture hashes are cached by path, size and time; the lock is not held
  while a picture is sent.
- **Files:** `account.go`, `accountpending.go`, `artsync.go`.
- **Tests:** `TestStatusFastWhileArtUploads` (about 2 s before, 1 ms after),
  `TestStatusFastWhileGitHubHangs`. Not yet seen on the user's PC.

### Chinese-named folder next to NEXUS.exe (Windows, 0.8.x–0.9.2)
- **Diagnosis:** the name in Tom's screenshot, read as UTF-16 code units, is the ASCII text
  `…sers\tmill\AppData\Roaming…`: WebView2 was given a damaged data-folder path.
- **Cause (likely):** the loader call (`webviewloader`, not a syscall) did not keep the UTF-16
  path alive, so its memory could be reused mid-call.
- **Fix:** `runtime.KeepAlive` on the strings; the folder also given through
  `WEBVIEW2_USER_DATA_FOLDER`; `removeMisnamedWebViewFolders` removes such folders at start
  (all non-ASCII name that decodes to a path, holding only `EBWebView`).
- **Tests:** `TestMisnamedWebViewFolder`. Needs a Windows run to confirm the folder no longer appears.

### Controller input in menus (D-pad reported dead on Windows, 0.8.1–0.9.2)
- **Not yet reproduced.** The log shows the controller detected and no interface errors.
- **Hardening:** `Pad.poll` scheduled the next poll at its end, so one exception stopped all
  controller input until restart; now caught and logged. Non-standard controllers' hat D-pad
  is read. The log records each controller (id, mapping, buttons, axes) and its first 16 presses.
- **Tests:** `tools/uitest/controller_robust.py`.

### Save conflict: the default choice could keep the less advanced copy (0.9.3)
- **Risk found while checking cloud safety:** the conflict dialog's primary (first-focused)
  button was "Keep this device's"; on the PC one press of A kept the PC's Ocarina of Time save over
  the Deck's further-ahead one in the account (the Deck would then have asked in turn; nothing was
  deleted, the replaced copy is backed up). The dialog showed only save times.
- **Fix:** "Decide later" is focused first; each device's play time and last play are shown
  (`SaveSyncConflict.LocalPlay/RemotePlay`, from this device's statistics and the other device's
  synchronised ones), with `Ahead` only when play time and save time agree. Link conflicts: no
  default either.
- **Test:** `TestSaveConflictShowsWhichIsAhead` (PC and Deck both change the save; the Deck has
  10 h, the PC 1 h: the PC's copy untouched, the Deck's marked ahead, choosing it backs up the PC's).

### Shader import: about 5,000 shaders to 0 after importing a 15,000-shader cache (0.9.3)
- **Cause (from the engine's code; the user's engine log not seen):** imports appended the
  source's `Used` records (one per play session: the pipelines it used). The engine keeps the 16
  newest sessions (`UsedPipelinesMaxAge`) and tombstones the rest at the next start, and builds at
  start the pipelines of the newest two sessions. Another device's newer sessions displaced and
  then deleted this device's own lists, so its pipelines were no longer built at start
  ("0 ready from the shader cache").
- **Fix:** `appendPortableStats` adds `Used` records only to a log that has none (the archive's
  programs and pipelines are still added); counts before and after from the file
  (`countShaderRecords`); `RestoreShaderBackup` puts back the pre-import backup (current data
  backed up first), "Undo the last import" in Import Shader Data.
- **Tests:** `TestImportKeepsThisDevicesUsedLists`, `TestRestoreShaderBackup`. Not yet seen on
  the user's PC.

### Texture quality never reached the engine (0.9.2, found 24 Nov while adding Joy-Con Compatibility)
- **Cause:** `engineProject` writes only engine keys listed in `EmuOptions`;
  `Renderer/astc_recompression` was bound (`engineBinds`) but not listed, so it was dropped
  without a word. 0.9.2's test checked the mapping only.
- **Fix:** listed (and `Controls/enable_joycon_driver`); `TestTextureQuality` now checks the
  projected session value. **Recognise it again:** a new `engineBinds` entry needs an
  `EmuOptions` entry; test through `engineProject`, not the map.

## 0.9.2

### Custom game artwork never reached the Steam Deck (PC and Deck both on 0.8.1, 24 Nov)
- **Cause (reproduced in a test):** a game's pictures travelled inside its library item (title,
  hidden, art preference, fit, controls). When both devices had changed that item (the Deck had
  its own per-game details for Ocarina of Time), synchronisation parked it as a conflict waiting
  for the user's choice, and a parked item received no further updates: the PC's cover reference
  never arrived, however often either device synchronised. Pictures sent from the Deck were held
  back the same way.
- **Fix:** each game's pictures are their own account item (`library/<TID>.art`), merged picture
  by picture: the newer one wins (time it was chosen, carried with it), an older picture never
  replaces a newer one, replaced pictures are kept as backups, and such an item never becomes a
  conflict. A conflict about the game's other details no longer holds pictures back either.
  Unchanged pictures are not sent or downloaded again (SHA-256).
- **Files:** `account.go`, `artsync.go`.
- **Tests:** `TestArtworkRealOrder` (the user's order: both linked, then a cover chosen on the PC
  through the interface, Deck has its own details: failed before the fix), `TestArtworkNewerKept`
  (a newer Deck cover stays and reaches the PC), `TestArtworkPCToDeckAndBack`. Not yet seen on
  the user's two devices.

## 0.8.1

### Steam Deck Desktop Mode: some controller buttons did nothing (report, 19 Nov)
- **Cause:** started outside Steam in Desktop Mode, NEXUS receives no controller at all: Steam
  holds the Deck's controller and turns it into the keys of its Desktop configuration (A Enter,
  B Escape, Y Space, X Steam's keyboard, Select Tab, Start Escape, L1 Ctrl, R1 Alt, R4/R5 Page
  Up/Down, L4 Shift, D-pad arrows, triggers mouse clicks). NEXUS read Enter/Escape/arrows/Page keys,
  but a lone Ctrl or Alt (L1/R1) did nothing, Space (Y) acted as A, and X can only open Steam's
  keyboard.
- **Fix:** on a Steam Deck outside Gaming Mode, lone Ctrl/Alt switch tabs (Ctrl+key shortcuts
  untouched), Space is Y (options), a lone Shift is L4 (Home, when L4 is the Home button), and
  these keys are ignored while a real controller is in use (no double presses). A one-time tip says
  that X belongs to Steam and that starting NEXUS from Steam gives every button.
- **Test:** `tools/uitest/deck_desktop_keys.py`. Not yet tried on the Deck.

### A deleted save came back: the game still offered Continue (Steam Deck report, 19 Nov)
- **Problem:** *Settings › Users › profile › Save Data › Delete* showed the save as deleted, but
  Final Fantasy Resonance still offered Continue.
- **Cause (code path, reproduced in a test):** Delete removed `Saves/<user>/<game>` (correct: the
  engine reads exactly that folder, `save_directory` + patch 0019 folder names). But save sync's
  three-way decision treated "not on this device, in the account" as *a save this device never
  had* and installed the account's copy again at the next sync (start, wake, game closed, every
  15 min). Two smaller gaps: a stale copy in the engine's own layout inside the user's folder
  (`user/save/0000…/<user>/<title>`) was moved back by Tidy; and the game's *device save* (a
  separate entry) stayed, which some games read for Continue.
- **Fix:** `SaveSync.MarkDeleted` records the deletion; the next sync writes a deletion record to
  the account (`deleted: true`, no blob URL) and never installs that save here again. Other
  devices do not delete their copy silently: they ask (Delete here too / Keep this device's). A
  new save made after the deletion synchronises normally. `SaveOrganizer.DeleteSave` also deletes
  the engine-layout copies of that game in that user's folder, and, when chosen in the dialog, the
  device save. Everything is backed up first. Refused while that user is playing, with the reason.
  Other users' saves are never touched. Older NEXUS versions cannot install a deletion record
  (no URL), so they do not resurrect it either; if they *play* it, they send it again.
- **Files:** `saves.go`, `savesync.go`, `server.go`, `web/app.js`.
- **Test:** `TestSaveDeleteStaysDeleted` (Deck deletes Tom's save + device save + engine copy;
  two syncs and a listing later it is still gone; Ann's untouched; the account has two deletion
  records; the PC asks, then deletes after agreeing; a new game afterwards syncs normally),
  `TestSaveDeleteOtherCopyNotSynced`. Not yet tested on the Deck with the real game.
- **Recognise it:** a log line `save sync: … 1 save(s) received` right after `saves: deleted …`.

## 0.8.0 (in development)

### Ocarina of Time title screen without its background on the Steam Deck (18 Nov)
- **Problem:** the title menu (Continue, New Game, Options) showed, but not the scene behind it
  (adult Link on Epona, the moon).
- **Cause:** that background is a video (Lichii #2204 describes it), and Switch 2 videos are AV1.
  The Linux engine's FFmpeg (`LICHII_USE_EXTERNAL_FFMPEG`) was built with H.264, VP8 and VP9 only,
  so `avcodec_find_decoder_by_name("libdav1d")` found nothing (a gap recorded in LINUX.md since
  0.7). The Windows engine has dav1d.
- **Fix:** engine patch 0044 + CI: a static dav1d 1.5.1, `--enable-libdav1d`. CI's engine test
  `nx2_video_av1` (skipped before) decodes AV1. Not yet seen on a Deck.
- **Game audio (same report):** not explained by this; cause unconfirmed without a Deck log
  (Settings › Storage › Send this device's logs).

### Installing title.keys "not accepted" and prod.keys lost (Steam Deck report, 18 Nov)
- **Cause:** *Install title.keys* called `InstallKeys(<installed prod.keys>, title)`. InstallKeys
  first moved the installed files to the archive, then copied prod.keys from its installed path,
  which no longer existed: the copy failed ("not accepted") and prod.keys was left in the archive.
- **Fix:** `InstallTitleKeys` checks and installs title.keys alone; prod.keys is never touched.
  `InstallKeys` reads and checks both files before anything changes, copies the installed files to
  the archive (they stay in place) and replaces them atomically. A title.keys file must hold
  `<32-digit rights ID> = <32-digit key>` lines; a prod.keys chosen by mistake is named as such.
- **Test:** `TestTitleKeysNeverBreakProdKeys` (invalid title keys, prod.keys as title keys, valid
  title keys, replacement, the old route).

### Play time nearly doubled on the Steam Deck (15.5 h shown as ~31 h, 18 Nov)
- **Evidence (the user's PC data):** the account listed the PC three times ("Toms_Pc", three
  device IDs, one per earlier sign-in) plus the Deck. Each PC ID's last upload of its play time
  was kept, and every device added up all other devices' uploads. The PC's 55,770 s were added two
  or three times on the Deck. (The PC's `adjusted` field, 53,989 s, is only a note of a manual
  correction and is not counted again.)
- **Fix:** `ProfileStore.Stats` adds another device's record only if it is not an older upload of
  one already counted: records that share a session start second or the first-play second come
  from the same install, and only the newest counts. Applies to this device's own older uploads
  too. Nothing is deleted or rewritten. (Re-sign-in already keeps the device ID since 0.7.)
- **Test:** `TestStatsOneDeviceUnderSeveralIDs` (the user's numbers).

### "MiNS" could not be deleted (Steam Deck report, 18 Nov)
- **Problem:** typing the user's name in the delete dialog and pressing Enter did not delete it.
- **Causes (three):**
  1. Enter in a dialog's text field chose the *primary* button, or else the first button. The
     delete dialog's Delete is a danger button, not primary, so Enter chose Cancel and closed
     without a message.
  2. The name had to match exactly: "Mins" did not delete "MiNS" (said only "did not match").
  3. When deletion was reached (Delete clicked), `ProfileStore.Delete` deadlocked (entry below).
- **Fix:** Enter confirms with the button that returns the text when none is primary; the name
  is compared without regard to capitals or surrounding spaces (interface and server); the
  mismatch message names what to type.
- **Test:** `tools/uitest/profile_delete.py` (CI): keyboard ("mins" + Enter), controller only
  (A on Delete; B cancels), wrong name, restart, data archived. The build before the fix hangs
  in it.

### Settings with a controller: Right went to the search box; Down left the panel (18 Nov)
- **Problem:** at 1280×800 (Steam Deck) Right on a settings category focused the search box above
  the list; Down past the last row of a short panel moved into the category list and switched
  category.
- **Cause:** Nav.move's geometry scored the nearby search box above the panel's first row, and
  nothing kept Up/Down inside the panel.
- **Fix:** category buttons send Right to the panel row nearest them; `#set-panel` is a
  `data-nav-column`, which keeps Up/Down inside it.
- **Test:** `tools/uitest/controller_sweep.py` (CI): every Home shortcut and settings category,
  controller only.

### Deleting a profile hung NEXUS (found by a test, 18 Nov)
- **Problem:** deleting a user never returned; NEXUS stopped responding to that request.
- **Cause:** `ProfileStore.Delete` held the store's lock and called `SaveDir`, which calls `Get`,
  which takes the same lock (Go mutexes are not re-entrant).
- **Fix:** `saveDirFor(profile)` resolves the folder without locking; `Delete` uses it.
- **Test:** `TestTemporaryUserRemoved` deletes a user.
- **Recognise it:** a goroutine dump with `ProfileStore.Get` under `ProfileStore.Delete`.

### Ocarina of Time save missing on the Steam Deck (18 Nov)
- **Problem:** a save made on Windows was not on the Deck after signing in to the same account.
- **Cause:** game saves were never synchronised; the account synced only profiles and settings
  ("Game saves stay on each device for now").
- **Fix:** `savesync.go` (see CHANGELOG 0.8.0). **Test:** `TestSaveSyncWindowsToDeck`.

### No on-screen keyboard on the Steam Deck (18 Nov)
- **Cause:** NEXUS's keyboard opened only after gamepad input; in Desktop Mode the Deck's controls
  arrive as mouse and keyboard, so it never opened. Steam+X depends on Steam Input's own mode.
- **Fix:** on a Deck (DMI Valve Jupiter/Galileo) or in Gaming Mode text fields open the Steam
  keyboard, then NEXUS's own. Not tested on a Deck.

### No interface sounds on the Steam Deck (18 Nov)
- **Cause (probable, not confirmed on a Deck):** the AppImage lacked GStreamer's `interleave`
  plugin, which WebKit's Web Audio needs, and WebKit's autoplay policy could block sound.
- **Fix:** plugins added, autoplay allowed. **Test:** CI records the start-up sound (peak > 500).

### Linux packages that would only have worked on Ubuntu (found by CI, 18 Nov)
- **Problem:** the first Linux packages linked Ubuntu's FFmpeg 6 (libavcodec.so.60 plus about 40
  codec libraries). In the AppImage, NEXUS (in `usr/lib/nexus`) had RUNPATH `$ORIGIN` and found
  the bundled WebKitGTK only on systems that had their own. On Arch-based systems such as SteamOS,
  the engine or the interface would not have loaded.
- **Cause:** the engine used system FFmpeg; linuxdeploy's GTK plugin sets `$ORIGIN` on every ELF
  file under `usr/lib`, including the ones in subfolders.
- **Fix:**
  - FFmpeg is built into the engine (engine patch 0040; `-Wl,-Bsymbolic`).
  - libusb, OpenSSL 3 and lz4 are copied next to the engine.
  - `appimage_rpaths` in `make_linux.py` gives programs and plugins below `usr/lib` a path back to it.
  - The WebKit helper-path rewrite has the right length.
- **Test:**
  - nexus-linux fails if the engine links a version-specific system library.
  - Every smoke test (host, plain Ubuntu, Arch) checks that the engine loads and the interface starts.
- **Recognise it:** "error while loading shared libraries" or "the engine library does not load"
  in the smoke test.

### Linux reported no graphics card (18 Nov)
- **Problem:** on Linux NEXUS never detected a GPU or display. Frame generation was never offered
  there, and the optimiser assumed an entry-level GPU.
- **Fix:** `hardware_sysfs.go` reads graphics cards and displays from sysfs. It recognises the
  Steam Deck's APUs and portrait panel, and skips firmware framebuffers and virtual machines'
  adapters.
- **Test:** `TestSysfsSteamDeck`, `TestSysfsDesktop`, `TestHardwareDetectionHonest`.

### NEXUS volume output one step off Lichii's at 100 %
- **Problem (found 17 Nov, CI on build 316):** Lichii's `nx2_sysmix` test (Orbitals 5.1 audio
  downmixed to stereo) failed in the NEXUS Engine: centre sample 9765, expected 9764.
- **Cause:** NEXUS's gain helper (`audio_core/sink/nexus_gain.h`, patch 0001) rounded samples where
  Lichii truncates, although it promises output identical to Lichii's at or below 100 %.
- **Fix:** truncation as upstream at or below 100 %; rounding only above 100 % (NEXUS's range).
  Engine patch 0024. Inaudible (one step in 32,768), but now exact.
- **Test:** Lichii's `nx2_sysmix` test and NEXUS's `nexus_gain` tests, every 16-bit sample at 100 %.

### Installing keys could race with a background vault copy
- **Problem (found 17 Nov, CI):** `TestSystemFilesKeys` failed intermittently ("keys not
  installed into the NEXUS engine"; locally also "directory not empty" after the test).
- **Cause:** `InstallKeys` started a background copy between the engine's keys and the per-user
  system vault on every call, including rejected files, and these copies ran unsynchronised
  with each other and with the next install, so one could copy keys while another wrote them.
- **Fix:** the vault is synchronised only after a successful install, before `InstallKeys`
  returns; all vault copies (start-up, keys, firmware) take one lock.
- **Files:** `app/systemfiles.go`, `app/systemvault.go`.
- **Test:** `TestSystemFilesKeys` passes 60 runs in a row and under shuffled test order (it
  failed in 4 of 6 shuffled orders before).

### NEXUS Account unsynchronised after a period of inactivity
- **Problem (13 Nov):** after NEXUS had been left alone, the account showed as unsynchronised or
  signed out.
- **Cause (from the code; several):** (1) synchronisation was skipped while any game was running,
  and NEXUS keeps games running behind Home, possibly for hours; (2) "15 minutes since the last
  sync" used Go's monotonic clock, which on Windows stops while the computer sleeps, so after a
  night asleep nothing was pulled until 15 more awake minutes; (3) nothing tried again when the
  computer woke or NEXUS came to the front, so "offline" could stay for 10-15 minutes; (4) one 401
  from GitHub deleted the sign-in; (5) one failed read of the stored sign-in at start signed the
  device out for good.
- **Fix:** only a game in front waits; wall-clock timing; sync after wake and on coming to the
  front (at most every 30 s); a 401 is confirmed with `/user` before signing out; an unreadable
  sign-in is retried five times. Switching to a different account holds this device's uploads
  until the user chooses (data from one account is never copied into another by accident).
- **Files:** `app/account.go`, `app/account_github.go`, `app/web/app.js`.
- **Tests:** `account_session_test.go` (switch hold and release both ways, transient 401 vs
  revoked, unreadable sign-in retried then ended, a background game does not stop sync). Sleep
  detection is not unit-tested (it needs a real suspend); check on your PC.

### Home with a running game: the controller could not reach Close game
- **Problem (13 Nov):** from NEXUS Home with a game running in the background, a controller
  could not get to the Close game button.
- **Cause (found with the controller UI test):** two faults in the same path. (1) Pressing Home
  shortly after a game appeared (within the loading screen's ~2-3 s fade) left the loading
  screen's `launch` layer on the navigation stack, so the controller's focus stayed on that
  invisible layer; its timers then switched the interface to the in-game "playing" screen behind
  the backgrounded game, whose only control is "Return to game". (2) `goHome` closes every dialog
  layer with `layer.close()`, and the loading screen's layer had no `close`, so it threw and
  stopped half-way. Also, Close game existed only on the Home banner, reachable only through
  spatial navigation.
- **Fix:** going Home closes the loading screen, its timers no longer leave Home once the game is
  set aside, and its layer has a `close`. Close game is now in three places, all with one
  confirmation that opens with Cancel focused: the running game's Options menu (Y/X on its
  tile: Resume, Close Game), the Power menu (Start: Resume / Close <game>), and the Home banner,
  which Up from the tiles now always reaches. If the banner disappears while focused, focus
  returns to a tile. Controller disconnection is announced and clears held-button state.
- **Files:** `app/web/app.js`.
- **Test:** `tools/uitest/controller_close.py` (Linux CI job): the real interface in Chrome
  with a scripted controller through the Gamepad API, all three ways, checking Cancel is focused
  first, the session ends, the running light goes and focus stays on a tile. Against the old
  build it fails with `left Home after Home was pressed: screen 'playing'`.

### Loading screen waited forever when a game started quickly
- **Problem (found by the same test):** a second launch in a row never left the loading screen,
  although the engine reported the game running.
- **Cause:** `launchGame` sends the launch, plays the tile animation (up to ~0.9 s), then opens
  the loading screen with the launch reply. State updates that arrived during the animation,
  including "playing", were overwritten by that older reply, and the loading screen waited for a
  "playing" it had already missed. Any start faster than the animation hit it.
- **Fix:** the newest state of the same session (`S.emuLatest`) wins over the launch reply.
- **Test:** the second and third launches in `controller_close.py`.

### Performance bar only appeared after pressing F11 twice
- **Problem (13 Nov):** at game start the performance bar was often missing; leaving and
  re-entering full screen (F11) made it appear.
- **Cause (from the code):** the bar is a separate layered window *owned* by the window the game is
  drawn in. Its owner is set after it is created (`GWLP_HWNDPARENT`), and Windows only re-stacks
  owned windows above their owner when the owner itself is re-stacked. Until that happened the
  bar could sit below the game window, drawn but covered. F11's `SetWindowPos` on the NEXUS
  window re-stacked it, which is why F11 "fixed" it.
- **Fix:** the bar puts itself directly above its owner (just below whatever window is in front of
  the owner, so it never covers another program) whenever it is shown, changes owner, or the
  owner moves, resizes, is restored or comes to the front. Whether it is on screen is asked from
  Windows instead of remembered (Windows hides and re-shows owned windows on minimise). No
  periodic redraw was added. The refresh timer now runs only while a game is running (it used to
  wake the HUD thread twice a second on Home too).
- **Files:** `app/overlay_windows.go`.
- **Test:** `TestHUDStacksAboveItsOwner` (Windows CI, real windows). The full in-game check needs
  your PC: start a game in full screen and in a window, minimise/restore, change resolution.

### NEXUS started without a window (audio played, nothing on screen)
- **Problem (13 Nov):** sometimes NEXUS.exe started, the boot sound played, but no window
  appeared; starting it a second time sometimes made it appear.
- **Cause (from the code):** when NEXUS started in full screen (saved whenever F11 is pressed on
  Home, which is why it was intermittent), `applyFullscreen` wrote `WS_POPUP|WS_VISIBLE` into the
  style of a window that had never been shown and then called `SetWindowPos(SWP_SHOWWINDOW)`.
  Windows treats a window with the WS_VISIBLE bit as already shown, so nothing was shown. WebView2
  still loaded the interface, so the boot sound played. The second NEXUS.exe's `SW_RESTORE`
  sometimes forced it on screen. A second click while the first NEXUS was still starting (no
  window yet) found nothing and exited silently.
- **Fix:** the window is created hidden, laid out (full screen or not) while hidden and shown
  once with `ShowWindow`; the style's WS_VISIBLE bit is never written by hand
  (`windowStyleFor`). After the interface loads, the window is checked and brought back if it is
  hidden or off every monitor. A second NEXUS.exe waits up to 20 s for the window, lets the
  running NEXUS take the foreground and asks it to show itself (it restores its own full screen);
  if there is no window it says so. A panic shows a message instead of vanishing.
- **Files:** `app/app_windows.go`, `app/window_windows.go`, `app/main.go`.
- **Test:** `window_windows_test.go` (runs on the Windows CI runner with real windows):
  full screen before first show leaves the window hidden until shown, then visible; hidden,
  off-screen and minimised windows are recovered; a second instance finds the window.
- **Recognise:** `nexus.log` now has `startup:` lines (core ready, window created, window shown
  with its state, WebView2 ready, interface loaded, and any recovery).

### Ocarina of Time: black screen after loading a save (open)
- **Problem (13 Nov):** Play → load a save → black screen that keeps loading.
- **Diagnosis so far:** source comparison only; the game cannot be run here. The engine moved
  to Lichii build 177, which fixes an update's ExeFS being applied over a NUP program (#1504)
  and several GPU-service waits that could not end (#1413, #1512, #1590). NEXUS's optimiser also
  turned reactive flushing off for most profiles, unlike the engine's tested default.
- **Files:** `engine.lock` (build 177), `app/optimize.go` (`switch2Limits`), `app/engine.go`
  (`switch2SessionSummary`).
- **Test:** `TestSwitch2OptimiserLimits`, `TestSwitch2SessionSummary`. Not confirmed with the game.
- **Recognise:** the NEXUS log line `engine: Switch 2 session ...` shows the settings and update
  files; the engine log shows `ExeFS: Ignoring installed update` when #1504 applies.

### Switch 2 low-RAM warning test passed only on PCs with less than 16 GB
- **Problem:** `TestSwitch2LowRAMWarning` failed in the Linux CI job (16 GB runner).
- **Cause:** the test set the hardware cache directly, but detection replaced it with the real
  machine's memory; on an 8 GB PC the warning appeared anyway.
- **Fix:** the test uses the `NEXUS_HARDWARE` override (`useHardware`) and also checks that a
  32 GB PC gets no warning.

## 0.7.0 (in development)

### Typing in the settings search triggered shortcuts (17 Nov)
- **Problem:** in the Settings search box (added the same day) H went Home, X opened Options,
  Q/E switched tabs; the same in e-mail and password fields of the sign-in forms.
- **Cause:** the keyboard handler treated only `input[type=text]` as a text field.
- **Fix:** `isTextField()` (text, search, e-mail, password, URL, number, phone, textarea) in
  the key handler, focus and Back.
- **Tests:** `tools/uitest/resets_osk.py` types "hex" into the search box.

### Signed out of GitHub again and again (17 Nov)
- **Problem:** NEXUS kept signing the user out of the connected GitHub account (three times
  between 12 and 17 Nov), with nothing in `nexus.log`.
- **Diagnosis:** `account.json`'s own history (read on the user's PC; no credentials read): every
  sign-out was "GitHub no longer accepts NEXUS's sign-in", i.e. a 401 from GitHub confirmed by
  `GET /user`, never NEXUS deleting the token by itself. Sign-in 17 Nov 13:31 still worked at
  18:12 (4 h 41 min) and was refused at 22:03 (8 h 32 min); the other two failures also came
  after more than eight hours. Since August 2026 GitHub gives new OAuth apps (NEXUS's included)
  eight-hour access tokens with a six-month refresh token; NEXUS kept only the access token and
  discarded the refresh token. The new download folders each time were a coincidence (the data
  folder and the DPAPI-encrypted `session.bin` do not depend on it).
- **Files:** `app/account_github.go`, `app/account_github_cred.go`, `app/account.go`,
  `app/web/app.js` (AccountUI).
- **Fix:** the whole sign-in (access token, refresh token, expiry times) is kept, encrypted with
  Windows data protection as before; renewed 10 min before it expires and after a 401, with the
  request retried; the rotated refresh token is saved at once. The sign-in ends only on
  Disconnect or when GitHub refuses the refresh token itself (`bad_refresh_token` /
  `invalid_grant`). Network errors, 5xx and unknown renewal errors keep it. Device flow asks for
  `gist offline_access`. Reconnecting the same account keeps the device's entry (the user's list
  had three "Toms_Pc").
- **Tests:** `account_persist_test.go` (the brief's seven steps against a GitHub stand-in with
  expiring tokens, plus revocation, 503 while renewing, old-format sign-in), run on Linux and in
  the Windows CI job (DPAPI; also checks the file holds no token in plain text). **Not yet
  confirmed on the user's PC against github.com:** the existing sign-in has no refresh token, so
  one more Connect is needed after updating.

### Ocarina of Time: about 100 s (once 10 min) before the title screen at every start (17 Nov)
- **Problem:** every start of Ocarina of Time built the shader precache again, until *Start now*.
- **Diagnosis:** the user's engine logs (two sessions). "Shader precache: 4671 of 4794 compute
  programs to build" both times, although 4,141 had been built the first time. The `.done`
  marker was written only when the precache finished; there was no partial record.
- **Files:** engine `video_core/renderer_vulkan/vk_pipeline_cache.cpp` (PrecacheShaders),
  `video_core/shader_warm/shader_warm_builder.*` (patch 0028).
- **Fix:** `<precache>.partial` with the built programs' key hashes, under the marker's stamp.
- **Tests:** engine `ShaderPrecache: progress of an unfinished precache is kept for the same
  stamp`. **Loading time on the user's PC not measured yet.**

### Controllers shown as "Xbox 360 Controller" (17 Nov)
- **Problem:** an Xbox Series X controller was shown as an Xbox 360 controller in NEXUS menus.
- **Diagnosis:** the menus used the browser Gamepad API's name, which is "Xbox 360 Controller"
  for every XInput device. The engine (SDL) saw `045E:0B12` (`controllers.json` on the PC).
- **Files:** `app/padmodels.go`, `app/controllers.go`, `app/web/pads.js`, `app/web/app.js`.
- **Fix:** names from vendor and product IDs. Browser pads matched to the engine's list; prompts
  per controller family.
- **Tests:** `padmodels_test.go`, `tools/uitest/pads_test.js`, `controller_prompts.py`.
  **Not tested with physical controllers.**

### Ocarina of Time: NEXUS closed without a message after "Load existing save" (17 Nov)
- **Problem:** menu fine (about 150 FPS); loading a save gave a black screen, then the whole of
  NEXUS closed with no dialog, no report and no dump.
- **Diagnosis:** the user's `nexus.log` and `eden_log.txt` (read only). The engine log ends at
  666.7 s right after a burst of unmapped device reads from `buffer_cache.h:4005`; no `Host crash`
  line. Silent because `nexus_engine` never installed the engine's crash handler and the Go runtime
  disables Windows Error Reporting (`SEM_NOGPFAULTERRORBOX`). Likely cause: Lichii #2041, a
  Windows race where the sparse-vector fault handler sets a page read-only while another thread
  writes to it. Not confirmed with a dump.
- **Files:** engine patches 0025 (#2041), 0026 (#2062), 0027 (crash handler); `app/crashreport.go`,
  `app/engine.go`, `app/main.go`, `app/server.go`, `app/web/app.js`, `app/web/eta.js`.
- **Fix:** the two upstream fixes; crash handler, WER, Go crash output, session record and crash
  report at the next start (docs/CRASHES.md).
- **Tests:** engine `sparse_large_vector` test (CI `tests.exe`); `crashreport_test.go`;
  `tools/uitest/eta_test.js`, `shader_progress.py`. **Not tested with the game on the user's PC.**

### Home showed a menu instead of the Home screen
- **Problem:** pressing Home during a game showed a screen with *Return to game / Close game /
  Show performance monitor*. Choosing the running game on Home asked *Cancel / Close / Resume*.
- **Diagnosis:** source reading. `emulator.home` correctly opened Home, but the NEXUS window then
  received focus (`app.focus` event) and `showPlaying()` replaced Home with the "playing" screen,
  even though the game was suspended. Selecting the suspended game opened a dialog.
- **Files:** `app/web/app.js` (`app.focus` handler, `launchGame`).
- **Fix:** `app.focus` only shows the playing screen when the game is in front; selecting the
  running game resumes it directly (closing it stays on the Home banner).
- **Recognise:** any handler that calls `showPlaying()` must check `S.playing.suspended`.

### Keys and firmware missing after extracting a new version
- **Problem:** a new NEXUS folder started without the keys and firmware installed before.
- **Cause:** portable copies (`portable.txt`, recommended for test builds) keep all data in their
  own folder, so a new folder has none.
- **Files:** `app/systemvault.go`, `main.go`, `systemfiles.go`; tests `systemvault_test.go`.
- **Fix:** a per-user vault, synchronised at start in both directions (newer file wins, nothing
  deleted), and a one-time search of sibling NEXUS folders for an earlier copy's keys.
- **Test:** `TestSystemVault`, `TestSystemVaultFindsEarlierCopy`.

### Ocarina of Time stuck on its loading screen (open)
- **Status:** not reproduced (no game in CI). See `COMPATIBILITY.md` for what was ruled out and
  what the next test must collect.

## 0.6.0
- F11 stuck: full-screen state read before the previous change was applied; now atomic
  (`ToggleFullscreen`) and every press counted (`engine.go`, `app_windows.go`).
- Keyboard not reaching a game drawn in the NEXUS window: clicks on a child window do not move
  the keyboard focus; engine patch 0017 gives focus back while the game is in front.
- Loading-screen Cancel: asked a question the game could cover; now stops at once.
- Duplicate play statistics: play time recorded under the old file-name key (`f-…`) before the
  Title ID was readable; merged after each scan (`statsmerge.go`).
- Tests writing into removed folders: online artwork worker and game sessions outliving tests;
  `App.Close` waits for the worker, test apps stop sessions (`artwork_online.go`, fixtures).

Earlier fixes: see `CHANGELOG.md` and `docs/SOURCE_AUDIT.md`.

## Home showed a "Now playing" menu instead of the Home screen (0.7.0 development)
1. **Problem:** pressing Home (or Back/Escape in NEXUS while a game was in front) sometimes showed the
   "Now playing" screen with Return to game / Close game / Performance monitor instead of Home.
2. **Diagnosis:** `goHome()` in `web/app.js` showed that screen whenever a game was running and not
   yet suspended, unless the call came from the Home button itself; Back on that screen resumed the game.
3. **Fix:** `goHome()` always sets a running game aside first (suspend/background per Settings) and
   the `emulator.home` event then shows Home; Back on the "Now playing" view goes Home; that view
   (only visible behind a game in its own window) has no menu any more: the running game's tile
   resumes it and the Home banner offers Close game.
4. **Tested:** UI logic only (headless); not yet with a game.
5. **Recognise it:** a screen with game art and Resume/Close buttons appears where Home was expected.

## 0.9.9 (from real 0.9.8 testing)

- Closing a game paused on NEXUS Home crashed in the NVIDIA driver (BeginRenderPass on the
  VulkanWorker): renderer members destroyed before the scheduler's worker ran recorded work.
  Engine 0061 drains the worker in `~RendererVulkan`. Do not reorder the renderer's members or
  remove the drain.
- NEXUS exited with the game running inside it (main.go): saves cut off, shader cache boot marker
  left. `Emulator.StopAndWait` before exit.
- Keyboard dead while a controller was connected: AutoMapController gave player 1 to the
  controller. Engine 0062: player 1 follows the last device used.
- One Xbox controller listed twice (XInput + WGI). Engine 0062 `UseNexusPadHints`; NEXUS
  `dedupePads` (controllers.go).
- GameBanana showed the 1998 Ocarina of Time's mods for the Switch 2 remake (same name):
  `gbKnownGames` and the "(Switch 2)" lookup (gamebanana.go).

## Independent engine (engine/nexus): the application's settings and user were ignored (23 Dec 2026)
1. **Problem:** docked mode, language, region and the profile chosen in NEXUS had no effect; every game saw the
   same built-in user.
2. **Diagnosis:** the session read only the controls from `session.ini`, and the launch request had no user.
3. **Fix:** `horizon::ReadConsoleSettings` reads `[System]`; the request carries `userId` and `userName`
   (`abi/session.cpp`, `app/engine.go`).
4. **Tested:** `test_content` (`ConsoleSettings`), and `independent_engine.py` ("a save for the user who plays"),
   with a guest program only.
5. **Recognise it:** a game's language does not follow NEXUS's, or two profiles share one save.

## Independent engine (engine/nexus): numbers followed the desktop's language (23 Dec 2026)
1. **Problem (found by reading, not reported):** GTK gives the process the user's locale. `printf` then writes `59,9`, so
   the engine's status was not valid JSON, and `strtod` read the request's and the settings' fractions wrongly.
2. **Fix:** `common/number.h` (`std::to_chars`, `std::from_chars`) in `abi/json.h`, `abi/session.cpp`, `input/keyboard.cpp`.
   Do not write or read numbers of an interface with `printf`, `strtod` or `strtof`.
3. **Tested:** all engine tests; the `nexus-window` workflow runs the window with a German locale.
4. **Recognise it:** under Linux only, with a language such as German or French, no frame rate and no loading state.

## Independent engine (engine/nexus): the display queue and GPU submission refused ordinary games (23 Dec 2026)
1. **Problem (found by comparing with Lichii's behaviour, not with a game):** the engine stopped at
   - `QUEUE_BUFFER` with a swap interval above 1, which is how a game asks for 30 pictures a second;
   - `SET_PREALLOCATED_BUFFER` on a slot that was queued or shown, as when a game makes its window anew;
   - `DEQUEUE_BUFFER` without the asynchronous flag when no buffer was free;
   - `SUBMIT_GPFIFO` / `KICKOFF_PB` with flag bit 8 (the commands raise the syncpoint themselves), which libnx sets for every
     submission with a fence;
   - `MAP_BUFFER_EX` with the modify flag (another kind for a part of a mapping).
2. **Why no test saw it:** the tests' clients never used these. Earlier comparisons looked for missing *commands*, not for
   refusals inside commands that exist. Look for `Gap(` and `fail(` when reviewing a service.
3. **Fix:** `horizon/vi.cpp` (each picture stays for its interval; an asynchronous one gives way to a newer one;
   DISCONNECT frees the buffers; DETACH_BUFFER), `horizon/nvdrv.cpp`, `AddressSpace::SetKind`.
4. **Tested:** `test_ipc` (vi 79, nvdrv 106 checks, with libnx's own client code) and `test_gpu`. Not with a commercial game.
5. **Recognise it:** the log ends with "QUEUE_BUFFER with swap interval" or "SUBMIT_GPFIFO flags".

## Independent engine (engine/nexus): draws refused for texture slots that hold nothing (23 Dec 2026)
1. **Problem (found by comparing with Lichii's behaviour, not with a game):** a draw stopped the GPU when a texture that
   its program *names* could not be read: an empty header, an address that is not mapped, a handle past the pool, a
   texture of another kind. Games leave such slots where the program's path does not go.
2. **Fix:** such a texture reads as zeros (`StageInterface::texture_absent`, which arrays of textures had already), a
   storage image as one of no size, a constant buffer in unmapped memory as zeros. Each case is told once
   (`Gpu::TellOnce`). An array's or a cube map's first layer serves a program that samples a plain 2D texture, and
   the other way round, as far as the layers go.
3. **Tested:** `test_vk_renderer` (cases 12, 12d, 22), software Vulkan only.
4. **Recognise it:** the log says "a texture that a program names is read as zeros". If a picture is black or lacks
   something at the same time, that line names the reason.

## Independent engine (engine/nexus): the guard of `nexus_run` stopped a healthy run (23 Dec 2026)
`guest_smp_jit_core-threads_gpu-thread` failed once with "instruction limit reached". 43 more runs ended by themselves
after 43 to 957 million instructions: guest threads that wait for each other spin for as long as the host takes. The
guard is now 20 thousand million with a host thread per core; the test's time limit still catches a hang.

## Independent engine (engine/nexus): draws refused for what a graphics card lacks (23 Dec 2026)
1. **Problem (found by reading):** a draw stopped when the card could not read a vertex format, sample a small texture
   format, or draw smooth lines and the like. The tests' software driver has all of them, so nothing showed it.
2. **Fix:** see "What a Vulkan device may lack" in `docs/stage2/RENDERER.md`.
3. **Tested:** with imitated devices on software Vulkan; not on a card that really lacks them.
4. **Recognise it:** the log says "the Vulkan device has no ..." once, or names the draw it refuses.

## Independent engine (engine/nexus): kernel calls and shaders refused in ordinary forms (23 Dec 2026)
1. **Problem (found by comparing with Lichii's behaviour, not with a game):** `svcSetThreadCoreMask` refused the special
   cores -1, -2 and -3, `svcSignalToAddress` the type "modify by waiting count", and the shader compiler SIN, COS and EX2
   without a range reduction beside them, FMUL with a result scale, a predicated MEMBAR, and writes to outputs of the old
   fixed-function pipeline.
2. **Fix:** `kernel/svc_impl.cpp`, `gpu/shader/translate.cpp` (compiler version 10, so kept shaders are made anew).
3. **Tested:** guest programs `kernel_test` (72 checks) and `smp_test` (20), interpreter and JIT; shader tests.
4. **Recognise it:** the log names the call or the shader instruction as not supported.

## Independent engine (engine/nexus): larger programs and a first whole game (23 Dec 2026)
1. **How it was found:** CI job `nexus-homebrew`, part "apps": QuakespasmNX with the data of LibreQuake (a free game), the homebrew
   menu and the demo of borealis, a user interface library; built with devkitPro's container, not kept or delivered.
2. **Problems and fixes:**
   - *A crash at the start (`argv[0]` null).* Homebrew expects what the console's homebrew loader gives it: a list of settings
     (X0; X1 all ones), its own path on the SD card, a place to return to, room for the name of the next program. `runtime.cpp`,
     `HomebrewEnvironment`; the program's file can be read at that path wherever it is on the computer (`fsp_srv.cpp`,
     `program_path`); a program can start another one from the SD card (`next_homebrew`).
   - *"pixel input attribute 0x300":* OpenGL's fixed attributes (colours, fog, texture coordinates) between programs, IPA's
     state-controlled mode and `SET_SHADE_MODE`. They get the last of Vulkan's 32 locations (`shader_header.h`, `VaryingLocation`).
     Test: `test_vk_renderer`, "fixed attributes".
   - *fsp-srv 201* (OpenDataStorageByProgramId).
3. **To find such things faster:** the report of a fault now has the callers' addresses (`Kernel::CallersOf`).
4. **CI only:** a C test without a declaration built here and not with CI's newer clang; now an error everywhere.

## Independent engine (engine/nexus): "is a debugger attached" was an error (23 Dec 2026)
1. **Problem:** `svcGetInfo` 8 (DebuggerAttached) is asked for with handle 0. NEXUS wanted a process handle and answered
   InvalidHandle, which a program may take for a broken console. The engine's own test had asked in the same wrong way.
2. **How it was found:** libnx's exception entry asks, and gave up.
3. **Fix:** `kernel/svc_impl.cpp`, `GetInfo`, compared with Atmosphere's `kern_svc_info.cpp` type by type; also AddressSpaceSize,
   shadow stacks (none), InvalidCombination for a fifth random number, InvalidEnumValue for types that do not exist.
4. **With it:** a program's own exception handler runs after a fault (`Kernel::EnterUserException`, svc 0x28); before, any fault
   ended the program. **Test:** the guest kernel test (79 checks) in every mode and in AArch32; devkitPro's `exception-handler`.

## Independent engine (engine/nexus): Mesa's OpenGL, deko3d and SDL2 programs (23 Dec 2026)
1. **How it was found:** the CI job `nexus-homebrew` builds all of devkitPro's `switch-examples` with devkitPro's own toolchain and
   runs them. Every program that used the GPU stopped, or drew wrong colours.
2. **Problems and fixes:**
   - SET_OBJECT was refused for classes that a program had not allocated; libnx allocates the 3D class only and binds them all.
     `gpu/command_processor.cpp`.
   - The start values of the 3D class were incomplete: a pixel program read the vertex program's constants, so lit objects came out in
     one flat green. `gpu/start_values.inc`.
   - `SET_SINGLE_CT_WRITE_CONTROL` (one write mask for all targets) was left out. `gpu/vk/renderer.cpp`.
3. **Tested:** all of them run to their end on a software driver; the number of colours of each picture is printed. The pictures were
   not compared with a console's. Regression: `test_gpu_draw`, `test_gpu_cp`, and the job itself.
4. **Found the same day with the same programs:**
   - *Nothing drawn with tessellation* (`deko_examples` 05). A control program stores to its own output vertex without naming
     one (vertex register RZ); NEXUS read RZ as 0, so every thread wrote vertex 0 and all patches had no area. RZ now means the
     thread's own vertex, for control programs only (in a geometry program it is vertex 0). `gpu/shader/translate.cpp`,
     `ControlVertex`. Tests: `test_shader_graphics`, and in `test_vk_renderer` a tessellated triangle that must give the plain
     triangle's picture, which no test did before.
   - *A black window from deko3d programs:* their window buffers name no format in the outer record (0), only in the native
     handle. `horizon/vi.cpp`, `GraphicBuffer::pixel_format`. Test: `test_vi.c`.
   - *Text consoles drawn as half squares:* SET_FILL_VIA_TRIANGLE (each triangle fills the rectangle around it) was left out.
     NEXUS puts a geometry program of its own between the guest's. `gpu/shader/fill_rectangle.cpp`. Test: `test_vk_renderer`.
5. **Recognise it by:** the job fails when a 3D program shows no more than its menu ("NOTHING DRAWN").

## Independent engine (engine/nexus): programs built with the console's homebrew library (23 Dec 2026)
1. **How it was found:** 45 of the example programs of libnx (devkitPro's `switch-examples`, commit 6697868), which NEXUS did not
   write, were built with a libnx compiled by clang and run. At first none got past its start. The project's own guest
   programs had passed, because they avoided what NEXUS lacked.
2. **Problems and fixes:**
   - `CNTPCT_EL0`, the tick counter that programs read for the time, was not implemented (only `CNTVCT_EL0`): almost any game
     would have stopped. `cpu/a64_interp.cpp`, `cpu/a32_interp.cpp`.
   - `svcSetMemoryAttribute` with the permission lock, which libnx's start-up code uses: `kernel/svc_impl.cpp`.
   - An nvmap ALLOC whose alignment was larger than the address's was refused; it is the device's alignment. `horizon/nvdrv.cpp`.
   - The display's buffer event stayed set with no buffer free, so a program waited by spinning. `horizon/vi.cpp` (`NoneFree`).
   - The memory a program lends to the graphics service was never given back, so libnx waited for ever when it closed. `horizon/nvdrv.cpp`.
   - The event that says a library applet may be opened was never set: keyboard, error and web dialogs hung. `horizon/am.cpp`.
   - `vi:m` and `vi:s` (homebrew asks for them first), code memory (`svcCreateCodeMemory`), an NRO's own RomFS and control data were missing.
   - Homebrew that asks for a system service NEXUS lacks is told that it may not use it, as a game would be, instead of being stopped.
3. **Also:** guest memory was filled with zeros by hand, so a game's whole heap (up to 3.4 GB) took room in the computer's memory at
   once; the system's own zeroed memory is used now (`common/host_alloc.h`). `svcQueryMemory` walked every page of the heap; it
   skips 2 MB at a time (`memory/address_space.cpp`).
4. **Tested:** 43 of the 45 run to their normal end (software only). `exception-handler` crashes on purpose (user exception handlers are not
   implemented). `barrier` waits for ever through a mistake of its own (it closes a fifth thread that it did not make).
   `simplegfx_moviemaker` needs the video recorder (missing). Regression checks: `test_vi.c`, `test_nv.c`, `test_services.c`, `guest/kernel_test.c`.

## Independent engine (engine/nexus): archives of newer SDKs and of games delivered with their update (23 Dec 2026)
1. **Problem (found by reading, not reported):** a section with hash kind 5 or 6 or encryption kind 5 or 6, or a sparse one, was
   refused, so such a game could not start.
2. **Fix:** `fs/nca.cpp` (`Raw`, `Decrypted`), `common/sha3.h`.
3. **Tested:** `test_content` with archives made by `tools/mknca.py`; not with a real one.
4. NSZ and XCZ: done the same day (see `docs/stage2/LOADERS.md`).

## Independent engine (engine/nexus): virtual memory of the GPU (23 Dec 2026)
1. **Problem (found by comparing with Lichii's behaviour, not with a game):** `/dev/nvhost-as-gpu` had no `REMAP`, and a sparse
   reservation was treated as an ordinary one. Games that stream textures through virtual memory pools would have
   stopped. Any texture, vertex or index in memory that is not mapped stopped the GPU as well.
2. **Why it was missed:** the earlier review compared the services' commands; the ioctls behind `nvdrv` are commands of
   their own. All devices were now compared number by number: `ALLOC_GPFIFO_EX` and `GET_WAITBASE` were missing too.
3. **Fix:** `AddressSpace::Remap`, `HoleEnd`, `Places`, `ReadZeros` (`gpu/gpu.cpp`), `horizon/nvdrv.cpp`, `gpu/vk/textures.cpp`.
4. **Tested:** `test_gpu` (38 checks), `test_nv.c` (114), `test_vk_renderer` case 10s with and without watched memory;
   software Vulkan only, no game.
5. **Recognise it:** the log named "/dev/nvhost-as-gpu ioctl 0x14" or "is in unmapped GPU memory".

## Independent engine (engine/nexus): shadow maps that are not there (23 Dec 2026)
1. **Problem (found by reading):** a comparing sample of a colour texture read as zeros, so everything would have been in
   shadow. Engines put a small white texture there while shadows are off. With `DEPTH_COMPARE` off in the sampler the draw
   was refused. Several sampler settings that a graphics card lacks refused it too.
2. **Fix:** `StageInterface::texture_compare` (the program compares), and the table in RENDERER.md, "Refused for now".
3. **Tested:** `test_vk_renderer` (b2), software Vulkan only.

## Independent engine (engine/nexus): 32-bit code left to the interpreter (23 Dec 2026)
1. **Problem (measured, no game run):** calls, returns, conditional memory accesses, IT blocks, long multiplications and all floating
   point of 32-bit programs were interpreted, so a 32-bit game would have been many times slower than a 64-bit one.
2. **Fix:** `jit/a32_translate.cpp`, `jit/a32_tr.h`, `jit/a32_translate_fp.cpp`; docs/stage2/JIT.md.
3. **Found on the way:** a fault of a T32 Advanced SIMD load named the A32 form of the instruction (`cpu/a32_thumb.cpp`, `Sub`).
4. **Tested:** `jit_check --a32`, `--t32`, `--a32-fp`, `--t32-fp`, each also with `--a64-host`.

## Independent engine (engine/nexus): Vulkan calls checked by the validation layer (23 Dec 2026)
1. **Problem (found by the layer, no game run):** without a shader cache on disk (homebrew, or the cache switched off) programs were
   compiled for a device that keeps subnormal numbers, whatever the device can do, and without its other particulars (gathering, wide
   lanes). A graphics card's driver may refuse such a program.
2. **Fix:** `Renderer::NewShaderCache` (`gpu/renderer.h`, `gpu/vk/renderer.cpp`), `NeedShaderCache` (`gpu/engines.cpp`).
3. **Also:** a storage image that NEXUS cannot use, and transform feedback that cannot be captured, no longer stop the game (told).
4. **Tested:** `nexus-vulkan-check` has no error left; software Vulkan only.

## Independent engine (engine/nexus): OpenGL's older colours in the last output place (23 Dec 2026)
1. **Problem (found by the validation layer with the example programs, no game run):** colours and texture coordinates of older OpenGL
   took locations up to 31. With the position that is more than the 128 components most graphics cards allow
   (`VUID-RuntimeSpirv-Location-06272`), so a driver may refuse the pipeline. lavapipe did not.
2. **Fix:** `VaryingLocation` (`gpu/shader/shader_header.h`) uses 14 to 28; transform feedback's own outputs start below 116.
   `kShaderCompilerVersion` 15, so older caches are made anew.
3. **Tested:** `test_vk_renderer`, the shader tests, and the example programs under the validation layer; software Vulkan only.

## Independent engine (engine/nexus): the Windows process that did not end (23 Dec 2026)
1. **Problem (found while checking the 0.9.14 package under Wine):** after a game had been played, the process hung for ever when it ended.
   Windows stops all threads before it lets a library clean up, and `Session`'s sound output then waited for one of them
   (`~condition_variable` in GCC's runtime). NEXUS would have stayed in the task manager. Only with the library built by GCC, which the
   packages carry; the automatic Windows tests use Clang.
2. **Fix:** `abi/nexus_engine.cpp`: the session is not destroyed at the end of a Windows process.
3. **Tested:** `test_engine_abi` and `test_engine_abi leave` (quits during a game) under Wine; `engine_abi_leave` in the Windows job.

## Independent engine (engine/nexus): play records (23 Dec 2026)
1. **Problem (found by reading):** `pdm:qry` was missing, so a game that opens it stopped; `am` 110/111 always answered "nothing was played".
2. **Fix:** `horizon/play_log.cpp`, counted by `abi::Session::CountPlay` (not while the game is paused), kept in `independent/play_log.txt`.
3. **Tested:** `test_services.c` (libnx's IPC), and two sessions of a made-up package. That paused time is left out was not tested.

## Independent engine (engine/nexus): event counters among the sockets (23 Dec 2026)
1. **Problem (found by comparing the command lists with Lichii's):** `bsd` 31 (EventFd) was missing, so network code that makes one stopped the game.
2. **Fix:** `horizon/offline_services.cpp`: counters that Read, Write, Poll and Select know. Reading an empty one never waits.
   (The order of the arguments is an interface fact taken from Lichii, GPL-3.0; libnx does not have the command.)
3. **Tested:** `test_services.c`.

## Independent engine (engine/nexus): plug-ins that make code, jit:u (23 Dec 2026)
1. **Problem (found by comparing the services with Lichii's):** `jit:u` was missing; a game that opens it stopped.
2. **Fix:** `horizon/jit_service.cpp`. The interface comes from Lichii (GPL-3.0, commit ec988e1); the code is NEXUS's own.
3. **Tested:** `test_services.c` with `guest/jit_plugin.c`: loading and relocations, code made twice at one place, a plug-in that fails, that writes
   outside what it was lent, that calls what is not there. No game's plug-in.

## Mouse camera that does not come back (24 Dec 2026)
1. **Problem (the user's PC, 0.9.14, production engine 0.8.0; from its log):** the game took the mouse when it appeared (196.8 s), lost it at
   223.3 s and never took it again in 19 minutes.
2. **Cause (by reading):** the game's window is inside the NEXUS window. SDL 3.4.20 (`WIN_UpdateFocus`) counts a window as focused only when it is
   the foreground window itself, which an embedded one never is. After the first loss of focus (Alt+Tab, a notification) `SDL_WINDOW_INPUT_FOCUS`
   stays off, and the engine asks for it before it takes the mouse. `KeepEmbeddedFocus` gives the window the keyboard back, not SDL's flag.
   NEXUS itself hands the keyboard to its page at each activation (`app_windows.go`, WM_ACTIVATE), which is what takes it from the game.
3. **Production engine:** not fixed: the fix (SDL's test must accept the root window of an embedded one) changes the engine's build. The user decides.
   Way round it: the game in a window of its own.
4. **Independent engine:** it had the same gap in another form: on Windows nothing gave the game the keyboard back, so keys and mouse waited for a
   click. Fixed in `host/window_win32.cpp` (`Poll`); X11 had `FollowFocus` already.
5. **Tested:** `native_window.py`: the mouse turns the camera, is free while another program is in front, is taken again after, and is free over NEXUS Home.

## Independent engine (engine/nexus): the processor waited for the graphics card after every batch (24 Dec 2026)
1. **Problem (found by reading; not measured on a card):** every batch was submitted and waited for, so a frame took the processor's time and the
   card's time one after the other.
2. **Fix:** `gpu/vk/device.h` (`Kick`, `DeferResult`, eight batches on their way), `VulkanRenderer::Flush`, semaphores in the presenter, two frames at most.
   Still waited for: programs that use guest memory in place, reports of counters, pictures the guest reads. `NEXUS_VK_OVERLAP=0` is the old way.
3. **Tested:** all renderer, residency and presentation tests; the same pictures and checksums from `gpu_bench` both ways; software Vulkan only.

- **What test build 35 showed** (1 Jan 2027, 08:27), and what was changed for test build 36. None of it has been tried with the games since.
  *Ocarina of Time:* the menu at 13 to 130, 53 to 63 while the film plays; **a faint box behind the logo**; a long time from "Starting" into the game; then the world as **contours in blue, magenta and cyan**, with map and signs, at 2 to 10. *Final Fantasy
  Resonance:* 25 to 31 in the world, black for 5 to 10 s at the start, battles at 4 to 20, **a magenta light where one stands still in one area.**
  (1) **The contours were motion vectors.** At 854x480 the game's picture was not found, because its target is 864 wide (whole blocks), and the network's other input was shown in its place. `Compute::ShowScene` takes the last drawn picture as wide as whole blocks; the stretch to
  1920x1080 is the card's (it took the graphics thread about 125 ms a picture) (`test_vk_ampere` 4b). (2) **The box behind the logo:** the BC7 blocks that the card makes of ASTC gave alpha 0 as 1/255, which shows where light is added. Alpha 0 and 255 are
  exact now (`gpu/vk/bc7.comp`, `test_vk_recoder`). (3) **The film did not stutter because of its decoder:** 27 frames were waiting when one came. The graphics thread needed more than 16.7 ms for some pictures of the menu: macros that read a count or a time still to come waited
  for the card (2,064 waits, 7.0 s), and 3 MB of film were copied by the processor. What is to come is worked out instead (`Counters::Overlay`, `Renderer::AsItWillBe`), and the card fetches the film. (4) `SET_CONSTANT_COLOR_RENDERING` was left out
  (told in the report): such draws had whatever colour their program made. Carried out now (`test_vk_renderer` 18b). It may be Final Fantasy's magenta light; **not proven**. If it is there still: `independent/reports/<title>.sheetN.png` shows each target of
  a picture that is bright without green. (5) **All translated code was dropped at once when there were 512 MiB of it** (Final Fantasy, at 95 s, in the heavy area) and made again while the game waited. It is kept in eight parts; only the oldest goes (`SharedCode::Restart`,
  `test_cores`). (6) **A picture that came after its refresh waited for the next one:** 35 ms of work for a picture meant to stay for 33 gave 20 a second. A late picture is shown at once (`horizon/vi.cpp` and `horizon/nx2.cpp`, `ShowLate`). (7) Waits and write-backs that are gone: fills over what the
  card uses, copies in pieces or with changed elements, depth textures made by programs, a launch's third number, indices in several pieces, constants that were drawn (661 ms once, when the world was loaded), and buffers of 256 KiB and more are fetched by the card.
  (8) A draw asks less of the graphics thread: docs/PERFORMANCE.md. (9) The log tells more: the card's time by kind of work, what each program of the card is, and what the threads did while no picture came for 150 ms.
  Not solved: Ocarina of Time's slow way into the world is mostly the disk (about 50 MB/s, 2.4 GB) with about 1 GB of the PC's memory left.
- **What test build 34 showed** (1 Jan 2027, 01:43), and what was changed for test build 35. None of it has been tried with the games since.
  *Ocarina of Time:* up to 120 pictures a second (the mod in its file works), the menu about 50, the film slow at first; after the loading screen 0 to 6, and **the map and the signs are seen, the world is black.** *Final Fantasy Resonance:* the magenta blocks are
  gone, about 30 in most places, 12 to 21 in the heavy one; **bright dots at the left and right edges when moving, and something purple near chests** (not found in the logs: a picture of it is needed).
  (1) **The world was black because NEXUS put a wrong picture over it.** The game draws at 1440x810 or 854x480 and has a neural network make 1920x1080 of it, which NEXUS cannot run. `NetworkStandIn` did not know this form of the last pass (blocks of its own
  size), so `FilmStandIn` took it for a film and showed the newest picture of the output's size. What goes in and comes out tell them apart (formats 0x20 and 0x21): `Compute::ShowScene` shows the game's picture, stretched (`test_vk_ampere` 4b).
  (2) **450 ms a picture: 337 textures (181 MiB) were read and unpacked again in each.** ASTC unpacked to four bytes a texel did not fit into the card's memory, and the oldest went first, which is the one needed next. ASTC becomes BC7 (BC5, BC4 where a header names
  two components or one) on the card itself now: a quarter of the memory or less, and no work for the processor (`gpu/vk/recoder.*`, `astc.comp`, `bc7.comp`; `test_vk_recoder`: the texels in between are `gpu/astc.cpp`'s to the last bit; `NEXUS_VK_RECODE=0` turns it off).
  The textures' budget is what the targets do not need. (3) **A signal to address 0 waited for all of the card's work**, several times a picture, 10.9 s in 157 s: a place without memory counted as everywhere (`VulkanRenderer::UseOver`).
  (4) A macro compares two counts of samples while the card still counts (1,064 waits of 6.6 ms): from the second time on, the numbers of the picture before are used (`CountedBefore`; told in the report). (5) A picture and its smaller levels, some drawn and some written by programs,
  no longer go through the game's memory to be sampled; nor do depths of 32 bits from a colour target. (6) Copies where a picture was drawn, in several pieces of memory, or between kinds of memory stay on the card. (7) A launch's grid that comes in one piece (6 or 8 bytes)
  is left to the card. (8) The game's logo on the home screen stayed away when its first load failed: asked for again. (9) Final Fantasy did not start as the second game in the same NEXUS: its window took 13 s (the PC was short of memory after Ocarina of Time)
  and NEXUS was closed meanwhile. Not changed; (2) should leave more memory free. `test_vk_coherence` has textures with smaller levels and copies between kinds of memory now: 0 wrong in 12,000 rounds.
- **A thread could look at a list that was gone when NEXUS ended** (31 Dec 2026; `ipc_vs_libnx` in the memory-checker run). The list of named threads was a static made after the engine's objects, so it was freed before their threads ended. It is never
  freed now (`common/named_thread.h`). To recognise it: a fault in `NamedThread::~NamedThread` while the program closes.
- **What test build 33 showed** (30 Dec 2026, 23:45), and what was changed for test build 34. None of it has been tried with the games since.
  *Ocarina of Time:* black for 5 to 10 s, the menu at 40 to 60 with a film that stutters, loading at 52 to 60, then the world's sound for the first time, **still no picture, 0 to 4 a second.** The pipelines of build 32 are quick now (4.2 s in all).
  (1) **The world's pictures took 1.8 to 5 s: the tables of memory were made anew 30 to 79 times in each.** The budget for memory shared with the card fell to 400 MiB as soon as the PC had less than 0.8 GiB free, which is less than one picture needs: each
  piece was given back and fetched again, and a program that follows a pointer into a piece just given back reads zeros. That may be the black too; not proven. **Fix:** by age, never what the last 2 s used; the budget is 3/8 of the computer's memory
  (`gpu/vk/global_memory.*`; `test_vk_residency` "little memory left"). (2) F2IP.NTZ (5 programs) and ATOMS.POPC.INC are translated. Left out still: matrix instructions, some programs with handles from memory.
  (3) The menu waited about once a picture for reports, and once to write what the card still used: a semaphore whose value is on its way in the same queue is not waited for (`Renderer::ToCome`, `Syncpoints::ToCome`), constants and small moves go
  through the card. (4) The film has 60 pictures a second and NEXUS managed 35: pictures that no other picture needs are left out when it is late (`Av1Decoder::Hurry`), so the film keeps time. The log tells how many.
  (5) **More than 60 with the mod in the game's file:** the game waits for the screen's refresh, which NEXUS kept at 60. The refresh rate chosen in the app goes to NEXUS's own engine now (30 to 240, `nexus_refresh_rate`, this game only).
  *Final Fantasy Resonance:* 30 in the menu, 25 to 27 in the world, 2 to 8 for moments at a change of area; **magenta blocks where one stands still, which go when one moves.** (6) **Very likely a mistake of build 33:** a copy of a rectangle into a
  volume that programs draw to went to its first slice, whichever slice was meant (`VulkanRenderer::CopyDrawnRect`). Two older mistakes of the same kind were found with it: `SurfaceCache::Supersede` dropped the other slices of a volume when one was
  drawn, and a volume with one level had its blocks read too flat (`gpu/texture.cpp`). Not proven for the game. **How they were found:** `tests/test_vk_coherence.cpp`, new: random clears, programs, copies, writes and reads of the processor over shared
  memory, compared with a simple model. It was wrong in 7 to 20 % of its rounds; now 0 in 8,000. (7) One launch in each picture has its size made by another program, and its numbers were read back (1,132 of 1,540 waits): the card reads them itself now
  (`Compute::Launch`, `vkCmdDispatchIndirect`; `test_vk_ampere`, `test_vk_renderer` 21a3). (8) 658 copies and 460 writes over pictures in the card's hands: moved by the card (`gpu/vk/rect_mover.*`). (9) 409 draws still have their counts read back: the report says why from now on.
  **CI:** the job `shader-vulkan` crashed in build 33: its test tool still built the memory table in its old form (`tools/vk_shader_run.cpp`). The packages were not affected.
- **What test build 32 showed** (30 Dec 2026, 16:01), and what was changed for test build 33. None of it has been tried with the games since.
  *Ocarina of Time:* the menu at 37 to 40, loading at 50 to 60, then about 19 pictures of the world and a black screen for as long as the user waited. The atomic access of build 31 is passed.
  (1) **The black screen: the graphics thread waited 40.0 s for 43 pipelines, the slowest 8.6 s, in the driver's compiler**, and more came after them. Each access through a pointer had a binary search over a table of memory written into it; programs with
  hundreds of accesses became huge. A table of pages now, two loads and no loop (`gpu/vk/global_pages.*`, `spirv.cpp` `PageOf`, `GlobalPointer`; `test_vk_limits`). Shown with the software driver only. The graphics thread also takes whichever of the quick and the good
  pipeline is there first. (2) 75 of the draws left out were to slices of 3D textures (its tables of light), named by an address inside of the volume: `SurfaceCache::SliceOf`; `test_vk_renderer` "slices of a volume".
  (3) File reads held the kernel's lock for 7.6 s: outside of it, large ones by several threads. A thread that only yields lets the computer rest. (4) About 65 ms of each picture of the world were colour and depth targets that went through the processor for the game's
  copies: on the card now (`VulkanRenderer::CopyRect`, `CopyDepth`; "copies of pictures"). (5) CAS, LDADD, CRC32, FRINTA and more ran one by one (85 million): in the recompiler now. **Still left out:** the matrix instructions (the pictures of its two networks are
  stretched instead), F2IP with a mode (3 mesh programs, 2 others: the report tells the mode now), one ATOMS form.
  *Final Fantasy Resonance:* no green tiles (the cause named for build 32 is confirmed), quick loading; 14 to 28 while walking, 14 in battles, drops to 2 at transitions. (6) 3,474 waits (7.0 s) for draws whose counts a compute program makes: `Maxwell3D::TakeFromCard`
  tries the macro on a copy of the engine with numbers it recognises, and the card reads the counts (`vkCmdDrawIndexedIndirect`; "counts on the card"). Whether the game's own macro is of the kind that can be taken so is not known: the log counts both ways, the report says why not.
  (7) 11,122 waits (4.2 s) because program code shares pages with buffers: `SameCode`. (8) The drops at the menu and battles: 1 to 2.5 s of translating the game's code at once. NEXUS writes down which code a title needed (`own/code`, places only, no code) and translates it ahead on
  other threads from the next start on. (9) Per draw: the driver on a thread of its own (`gpu/vk/recorder.*`), small objects without Windows' heap, descriptors read where they lie.
- **What test build 31 showed** (30 Dec 2026, 06:33), and what was changed for test build 32. None of it has been tried with the games since.
  *Ocarina of Time:* the menu at 24 to 60; its loading screen for 70 s; then 19 pictures of the world at 1 to 3 a second, and the end at 169.0 s. The PC did not freeze (imported memory at most 1,625 MiB).
  (1) **The end: at the same instruction and the same address as with build 29** (pc 0x807cce4c, ldadd at 0x2184d975f1), though no memory was refused this time. **The cause named for build 29 (refused memory) was wrong.** The address is odd: an alignment fault on
  the first Switch's processor, allowed within 16 bytes on the Switch 2's (FEAT_LSE2). `AddressSpace::CompareExchange`, `AllowUnalignedAtomics`; `test_memory` "TestUnalignedAtomics".
  (2) **40 of the 70 s of loading were one core at 98 percent in the interpreter:** a thread that sets FPCR (flush to zero) had all of its floating point interpreted with software arithmetic. On the host's unit now (`Jit::FpcrBits`, `GuestFpMode::Set`; `jit_check --simd`).
  (3) 40 waits for the card in each picture of the world: each transfer of a macro (MME_DMA_READ) synchronised. The read waits by itself where it must (`test_vk_ampere` 2c). (4) 25 MiB of depth targets went through the processor in each: by a compute program
  now, with their stencil (`gpu/vk/tiler.comp`; `test_vk_renderer` "depth in place"). (5) A draw with one target that has no memory was left out with all of its targets: only that one is dropped.
  *Final Fantasy Resonance:* 28 to 32 in the dungeon; battles 14 to 16, 4 to 8 at hits; outside of the dungeon 6 to 14 and, **while moving, a green picture in tiles**. (6) **Likely cause of that: a mistake of build 31.** Images over memory with gaps are written
  back by the card since then, but a hold over such a range failed as a whole, so nothing made the processor wait: it read what was there before (`test_vk_renderer` "a hole": 391,680 bytes; it had not looked, because it waited itself). Not proven for the game.
  (7) An image of 32 MiB went through the processor 292 times (9 GiB, 5.3 s). Likely, not proven: the game had given back a part of the memory behind it. The log says why, from now on. (8) Textures that are targets still being drawn to were matched anew for each draw.
  **Also:** `gpu_bench` read its picture before the last draws at times; fixed.
- **NEXUS's window closed at the moment a picture was shown: told as an error** (30 Dec 2026; found by `engine_game_core_threads` in the memory-checker run, seldom; older than build 31). The error of the presenter was looked at before the
  message that the window is gone. `abi/session.cpp` reads the window's messages for up to 250 ms first. Checked by holding that message back: 3 of 3 runs failed without the change, none of 3 with it.
- **Open: NEXUS's Windows window test lost its connection to NEXUS once** (30 Dec 2026, `ea21668`, "The game inside NEXUS's Windows window", between the window's first appearance and the game's start). Not explained. The same engine code passed the
  17 runs after it, and Quake's job in the same kind of window. The test now tells NEXUS's exit code, its crash files and the place in the library (`native_window.py` `ended`, symbols in `nexus-window.yml`), and runs twice each time.
  **Told once more on 30 Dec, 07:59 (`b748144`): NEXUS had not stopped.** The connection of one request of the test (POST /api/library/scan) was reset; the process ran on and its log went on; the rerun passed. Why Windows resets it is not
  known yet (the handler does not read the request's body: looked at next).
- **What test build 30 showed** (30 Dec 2026, 02:49), and what was changed for test build 31. None of it has been tried with the games since.
  *Ocarina of Time:* the menu at 39 to 48, at times 4 to 12; **loading a save froze the whole PC.** **Cause:** one program writes through a pointer whose origin NEXUS does not know; for it all of the game's memory (6.8 GB) was imported for the
  graphics card within about 10 s, and imported memory cannot be paged out: Windows had nothing left. **Fix:** `gpu/vk/global_memory.*` has a budget (a fifth of the computer's memory, 1 to 6 GiB, less when little is free), gives back what was used
  longest ago and never goes over one and a half times the budget; `MemoryGuard` (`abi/session.*`) ends the game with a message when the computer has had no memory left for 5 s.
  **The world:** (1) mesh programs were looked for in the wrong slot (2; it is 3), so "a mesh program without outputs"; F2IP to 8 bits. (2) Materials whose texture handles come from a table in memory were left out: a pool of textures now
  (`gpu/vk/texture_pool.*`; `test_vk_ampere` 2a). Still left out: matrix instructions, some draws to unmapped targets. (3) Films: pictures were written into the game's images under the kernel's lock; a thread of their own does it now, and frames overlap.
  *Final Fantasy Resonance:* **Found:** (1) its save was copied at each of 31 mounts, 5.6 s: copied at the first change only (`HostFileSystem::Own`; `test_save_commit`). (2) Requests to the graphics driver waited up to 1.7 s for the graphics
  thread **under the kernel's lock**, so all cores stood still: outside of it now (`Kernel::Outside`). (3) The description of "a picture that turned black", a diagnosis added in build 28, ran at each battle's fade: only with the switch in Settings now.
  (4) Targets and buffers in several pieces of memory went back through the processor: on the card now. **Not solved:** new pipelines at battle entry (42, 1.5 s) and teleports (3, 2.2 s), the time for each draw, gaps of the start.
  *The shader numbers on the loading screen* (232 of 3,485; "nothing" and then 59 and 400): NEXUS's own engine saved its programs, but the screen told the production engine's cache beside them, and each test build has another shader
  compiler, for which saved programs are made again once. The screen tells the own cache now, and says when it is being updated. Records of 877 of 1,298 pipelines belonged to programs that are not there: not counted as ready.
- **What test build 29 showed** (29 Dec 2026, 23:17), and what was changed for test build 30. None of it has been tried with the games since.
  *Ocarina of Time:* the menu 33 to 60 pictures a second, its film stops now and then; the world's first picture after 2 to 3 minutes, 18 more, then a data abort at 182.8 s (pc 0x807cce4c, an atomic addition at an odd address in the heap).
  **Found in the trail:** from 154.0 s on MapPhysicalMemory was refused 44 times (33 ranges, 39 MiB, 0x10801): the 512 MiB more of build 29 were used up as well. After that a target and a copy were in unmapped GPU memory. **Likely cause of the
  stop** (not proven: nobody can run the game here). A Switch 2 game may now have 3 GiB more; what it hears of its use never exceeds the total (it did: 9,846 of 9,809 MiB). Why it needs more than on a console is **not known**: the trail now
  says how much was mapped and unmapped, at each 256 MiB. **The 7.9 s of "tables of memory" in the world's first picture and the stops of 94 to 108 ms in the menu:** programs 0x1149f3c300 and 0x1149f7d000 write into one of an array of storage
  buffers in constant buffer 4; that counted as writing anywhere, for which all of the game's memory was imported. Such arrays are read out now (`GlobalBases::kTable`, `GlobalWindows::AddTable`; `test_vk_renderer` "one of an array of buffers").
  **Mesh and task programs** (93 of its programs; 20 of them were asked for in the world, all left out) are run now. Still left out there: matrix instructions, texture handles from tables in memory in two pixel programs.
  *Final Fantasy Resonance:* 30 in the menu, 10 to 21 in the world, 8 to 12 in battles, transitions of many seconds, and a lost device at 148.9 s when an area was left (a write to 0x45f7e1000).
  **Found:** (1) A page that held newer bytes of the card made every access of the page wait, also of what lies beside them. The game has programs, constants and small results in the same pages: 13,276 waits of the cores (5.6 s) and 1,945 of the
  graphics thread (3.2 s; 15.8 percent of its looks were in such waits). Now 64 bytes at a time (`MemoryBlock::Track::cells`; `test_memory`). Results up to 64 KiB go to guest memory with the work that made them. (2) The window's messages, controllers and
  the performance text were handled under the kernel's lock every 3 ms; cores 0 and 1 were in its mutex 17 and 14 percent of the time. Outside of it now (`Session::Loop`). (3) Memory in several GPU mappings (the scene's buffers of 32 to 128 MiB, which
  grow) was "somewhere": 73 copies of 2,720 MiB through the processor in transitions, and only the first mapping of a program's buffer was noted as written. Piece by piece now (`vk_renderer_swapped`: the whole renderer test with pages swapped).
  (4) The lost device: not explained; memory that the card may still reach is kept longer, and the message names whose it was. (5) A picture of 7.6 s at 121 s with idle cores: **not explained**; a pause of 1.5 and 4 s now puts into the trail what
  every thread waits for ("pause:").
  **Known and older:** without host memory import (`NEXUS_VK_HOST_IMPORT=0`; no card we know of needs it) four checks of `test_vk_renderer` fail, in build 29 too.
- **What test build 28 showed** (29 Dec 2026, 20:08), and what was changed for test build 29. None of it has been tried with the games since.
  *Ocarina of Time:* the menu with its film, 30 to 40 pictures a second; music that drops out; a load that ended at the turning logo with 0 pictures a second. **It had not stopped:** files and work of the processor until 204 s, then the
  world's first picture, which took until 253 s, and the next one had begun when he closed it. **Likely cause** (its performance log was overwritten by the next game's, so not measured there): six of the world's material programs read
  through pointers that they find in memory; every constant written after such a draw waited for the card. `test_vk_ampere` scene 2b: 101 waits for 100 draws, now under 10. A read through such a pointer now counts for the pointer's page and
  64 KiB behind it (`NEXUS_VK_CAREFUL=1`: as before); its end is also taken from the root table. **A second one, seen in the trail:** at 117.7 s MapPhysicalMemory was refused four times (0x10801, 148 MiB in all): the game was at the memory
  a console gives it, and later drew to and copied from addresses without memory. What NEXUS counts differently is **not known**; a Switch 2 game may now have up to 512 MiB more, which is told once with the numbers (read that in the next trail).
  Also: draws with more than 512 MiB of textures were left out (now sent in several goes: `vk_renderer_pieces`); HSETP2 with a second predicate and I2F of 16-bit halves were refused.
  Still left out there: 87 mesh and 6 task programs, matrix instructions, four programs whose texture handles come from tables in memory.
  *Final Fantasy Resonance:* 1.5 minutes with gaps before the menu, world 10 to 20, 6 to 12 after teleporting, where the picture is no longer black. **Found:** (1) each of the four recompilers made its own copy of the game's code (367 MiB in
  all) and dropped all of it when its 160 MiB were full: that was at 46 to 52 s, where the 1.1 s picture and seven more of the slowest are. Now one copy for all (`jit::SharedCode`; `test_cores`, "OneCodeForAll"), and full code is
  replaced while the cores go on. (2) His disk takes 10 to 13 ms for a read: the first run waited 21 s for files, the second 1 s. Now what a run read of a large file is remembered (places only) and read early in the next run (`FileStorage::Remember`,
  `Engine/independent/reads/`). (3) Images of 16 MiB in the card's memory went back through the processor (190 times, 9 ms each) where guest memory is taken in as several buffers: now in as many copies (`vk_renderer_blocks`).
  (4) Each small read of guest memory by the graphics thread looked for work in its way: `AddressSpace::Focus`. (5) An unmap on the Switch 2 looked through all mappings.
  *The log:* one performance log for each game; the graphics thread's list of places came from addresses found on its stack, old ones among them: it is unwound now (`test_thread_sampler`, on Windows), and covers the last 40 to 80 s, for three cores too.

- **What test build 27 showed** (29 Dec 2026, 17:52), and what was changed for test build 28. None of it has been tried with the games since.
  *Ocarina of Time*, first start: no picture for ever. **Cause:** thread 283 was switched out inside a lock that nn::os holds for a moment (`TryPeekLightMessageQueue`), and thread 260, more urgent and on the same core, waited for that lock
  without calling the kernel. A thread that must not be switched out says so by a counter in its memory (0x100 of its thread-local region; the kernel answers at 0x102, SynchronizePreemptionState). NEXUS did nothing with it.
  Now `Kernel::Pin`, in both schedulers. `guest/smp_test.c`, "not switched out inside its short lock", fails on all five ways to run without it.
  Second start: the menu, 30 to 36 pictures a second, then **a stop on loading a save**: svcBreak called by `nn::codec::video::detail::ShimLibraryGlobal::DestroyVideoDecService`, just after the film decoder's session was closed.
  NEXUS answered a session's Close message with success; the console's kernel says SessionClosed (0xF601), as nobody answers that message. `guest/nx2_test.c`, "a session's end".
  *Its film did not show:* the program that gives the film its colours stores four texels a thread, so half as many threads as texels each way; `NoteWritten` took that for a part of a picture, and the stand-in stretched
  one of the network's own inputs instead, which stays black. `Covers(.., several)`; `test_vk_ampere`, "a film's picture N is shown as". The report names the picture that is stretched.
  *Stops of up to 2 s in its menu:* its threads waited 62 s for 1,231 MiB of files (build 26: 36 s for 1,364). The disk of that computer is slow, and build 27's reading ahead asked for whole megabytes next to every read. Only runs of three
  reads are read ahead now, more the longer they are, after what the game asked for, and reads no longer queue for one file position (`FileStorage`; `test_fs`, "reads here and there"). The log tells what the disk did.
  *Final Fantasy Resonance:* menu 25 to 30, world 14 to 16, battles 8 to 10. **After teleporting the picture turns black whenever the character moves.** What build 26 noted in the same place shows the game's own black cover over a world that is drawn
  (one full-screen square instead of the interface's 87 draws, and a fade in the last pass). **Why the game fades is not known.** A picture that turns black while 150 draws and more are made is now described by itself, four times
  a session at most (`Session::Dark`, `Presenter::brightest`; "picture: black" in the trail).
  *The same place was slow for two reasons that are fixed:* (1) `MendTable` replaced each table of colours by one that changes nothing whenever the processor could not run the geometry program itself, although the card's table was right
  (its greys are grey, to the last bit): a wait for the card and 7 to 13 ms each time, and the place's own colours lost; `GradesColours` decides now. (2) Program 0x419aeff00 "can reach anything": every target went back to memory for it, about
  20 ms a picture. Its pointer is set on some ways through the program only; `Tracer::Entering(.., unset)`; `test_shader_ops`, "a pointer set on one way only", had the same words in its report before.
  *Slow everywhere:* `MyThread` (build 26) found its slot only among the first 64 of the process. NEXUS's process has more before the engine is loaded, so every access to memory of the graphics thread and the services went through emulated
  thread-local storage after all: 21.6 ns instead of 0.4 (Wine, this sandbox). The later 1,024 slots are found now too, 0.7 ns. `test_thread_block` uses up 80 slots first.
- **What test build 26 showed** (29 Dec 2026, 15:40), and what was changed for test build 27. None of it has been tried with the games since.
  *Ocarina of Time*, black. **Cause found and reproduced:** the report said that no draw covers a single sample on the card, not even without culling, depth planes or tests, though the processor finds every corner in the picture. All of them are
  drawn by indices. The Switch 2's class gives an index buffer a size (0x238) where the Switch's gives an end, and this game never sets it; NEXUS took that for "one byte", every index after it for 0, and every triangle for a point. The size is
  not looked at any more (Lichii does not either). `test_vk_ampere`, scene 2, is drawn by such indices: blank before, right after. The suspicion of build 26 (depths from -1 to 1) was wrong.
  Its 6 pictures a second: **NEXUS's own doing.** The film's stand-in worked for the first time and stretched 1920x1080 to 2560x1440 with the processor's code for the 2D engine, 160 ms a picture. `VulkanRenderer::Blit` brings a source that is not
  on the card there itself now (`BlitCall::load`; `test_vk_ampere`, "a film's network", large).
  *Final Fantasy Resonance*: the pictures of 500 to 750 ms every 15 s were the report describing a picture (1,380 waits each). Off now, with a switch in Settings (`describePictures`).
  In battle one program (0x436ae6d00) has a pointer that is one of several; everything went back to memory before each of its uses (719 pictures, 4.6 s). `Tracer::Addresses` follows such pointers (`test_shader_ops`, "two bases meeting"); whether it
  is this program's pattern is not certain, as only its outline is in the report.
  13,568 small pictures were fetched by the game's code (1,662 in build 25): since build 26 signals share a batch, but what they announce was only sent with the last. It goes with each now.
  Pipelines that cannot wait took up to 1,019 ms: made without optimisation first now, the good one takes its place (`Pipelines::TakeBetter`). How much sooner the first is there on NVIDIA's driver is not known; the log tells.
  Files took 6 ms a read (0.2 ms in build 25's second run; the system had them in its cache then): large files are read ahead (`FileStorage`).
- **What test build 25 showed** (29 Dec 2026, 13:11), and what was changed for test build 26. None of it has been tried with the games since.
  *Final Fantasy Resonance*: colours right. **It stopped when teleporting:** a word in one of its lists of graphics commands (0x2000000) is no command, and NEXUS ended the game there. (The user was first told that a display command was
  missing: wrong, the error only surfaced there.) **Where the word comes from is not known.** Now the rest of that one list is left out and told, with its address and what came before it (`RunChannel`; `test_gpu_cp`, "a damaged list").
  *Its speed* (menu 29 to 30 pictures a second, world 2 to 18). The slow pictures had up to 1,430 waits for the card, 230 to 490 ms of them. **Causes found by reading:** every semaphore the game releases sent the work so far to the card by itself, and
  only seven such batches could be on their way; memory that a program wrote once and later ones only read counted as being written until the last reader was done; pictures were sent to the game's memory at every signal, 72 times a
  picture, also when nobody read them any more. Changed: signals close to each other share a batch (`VulkanRenderer::Submit`, `Holds`; `NEXUS_VK_HOLD=0` is the old way), 31 batches in flight, `InPlaceUse::written`, `SendAhead` stops for
  pictures nobody comes for. How much of the slow pictures that explains only the game can tell.
  *Stops for shaders:* programs are translated by other threads now as well, not only pipelines (`ShaderCache::GetOrLater`); most draws may be left out for a moment, and what is drawn once is waited for 24 ms at most in a row (`common/patience.h`).
  Still waited for in full: up to six vertices (what covers a target), programs that write to memory, compute programs.
  *Ocarina of Time*, black: the film is decoded rightly, but the stand-in for its neural network refused it (the network's last pass makes several pixels a thread). It takes the largest picture the pass can make now, and says why when it
  refuses. **The menu: not known.** Every draw that leaves nothing has its corners on the near plane (depth -1 of -1..1); the one kind that has not is black for want of the film. The same state draws rightly on software Vulkan. So the
  report counts what each such draw covers on the card, draws lost ones again with parts of their state off, and where only the depth planes lose them NEXUS brings the depths to 0..1 itself from then on (`LookForLoss`; tested with a
  pretended driver that loses them, `test_vk_renderer`, "a draw that the driver loses").
  A copy over the whole of a drawn picture no longer brings the drawing back first (`Overwritten`; the game lost 2.6 s to some such copies; whether to these is not known).
- **What test build 24 showed** (29 Dec 2026, 02:14), and what was changed for test build 25. None of it has been tried with the games since.
  *Final Fantasy Resonance*, colours turned round, warped. **Probable cause:** the table of colours was still never drawn. Its geometry program bounds the vertex index with S2R INVOCATION_INFO, which NEXUS gave as 0, so it read
  vertex 0 three times: no triangle. (What the register holds: from Lichii.) `test_vk_renderer`, "vertices bounded", fails without the fix; a table that comes out wrong is now also mended when a geometry program draws it.
  *Both*, shaders not loaded. **Cause, NEXUS's own mistake:** the cache file's layout had changed in build 24 without a new number, so every file was "bad entry 0". `test_shader_cache` now watches the layout, older layouts stay readable
  (build 24's too), and a file that cannot be read is kept as `.shaders.unread` and told.
  *Ocarina of Time*, no film: decoded rightly, but the stand-in for the neural network looked only at the picture written last, which was another one. `FilmStandIn` looks through the last eight, by shape and format.
  Its stops of 17 to 31 s: the file being unpacked was read under the kernel's lock and through a `FILE` shared with the writer. `SideFile` has a handle for each, and nothing that waits for a disk is read under that lock.
  Its crawl after 100 s: the thread that looks for endless loops noted 41 million steps; now 4,000.
  *Speed of Final Fantasy Resonance:* a stencil that was drawn and then sampled went back through the processor (368 times, 23 ms each): sampled on the card now. Pictures that the game's own code reads each frame (2,682 times) are copied by the
  work that makes them. Changes of mappings made every processor thread forget all of its addresses: now only what changed.
  Found on the way (`test_jit`, "CoresAndDevices"): a store could be missed when a page began to be watched at the same moment.
  *Ocarina's menu is still missing and the reason is not known.* What the draws have is in the report now (corners, colours, state).
  About 77 of its programs read a texture's handle from a table in memory, and their draws were left out: `draw_value.cpp` works such handles out before the draw (`test_vk_ampere`, scene 2). Whether the menu needs them is not known.
- **What test build 23 showed** (26 Dec 2026, 22:40). *Final Fantasy Resonance*, blue again in the world. **Cause found:** the 32 slices of its table of colours are drawn with a geometry program that lets its triangles
  through (bit 24 of the first word of its header) and only names the slice. The engine took it for an ordinary one that emits nothing, so nothing was drawn, and the table held whatever the card's memory held before: coloured
  noise in build 22, ff000000 now, which is blue in a table of ten bits. The same programs draw the volumes of light in the world. Fixed in `EmitSpirv` (`PassThrough`), tested with slices of a 3D target
  (`test_vk_renderer`, "triangles let through"). Every game that draws into 3D textures this way had it.
  Its speed: two programs whose pointers could not be traced were taken to write anywhere, so all pictures went back to memory before each, about 40 times a picture. **Causes:** an index from a constant buffer beside the pointer; a
  pointer set under the condition that the access has too. `Tracer::Address` finds both (`test_shader_ops`).
  *Ocarina of Time*, black: its film is decoded, then made larger by a neural network (matrix instructions, not there yet). The stand-in knew only the network of the game's own picture. `FilmStandIn` stretches the film; tested in
  `test_vk_ampere`. Its stops: the game is a compressed NUP; reads of less than 64 KiB were done under the lock that all cores need, and could unpack a file of 64 MB first. Unpacking goes on in the background now
  (`fs/unpack.cpp`), and only what is there already is read under the lock. **None of this has been tried with the games yet.**
- **What test build 22 showed** (26 Dec 2026, 16:21). *Final Fantasy Resonance*: the blue is gone and the world is seen, but in extreme colours. The table of colours at 0x503790000 is not made by the graphics card as it should be;
  build 22 replaced it only when it was one single colour. Every such table is compared with the one the processor works out now, and the processor's is used, or one that changes nothing. **Why the card's differs is still not known**; it
  is not the pipelines made in the background (such draws wait). The report has the whole vertex stage of it.
  *Ocarina of Time* took NEXUS down with it. **Cause found and reproduced:** `ConstValue` in the shader analysis followed a register that is shifted into itself in a loop without end, until the stack was full
  (`c8f8741`, with a test). Its films were black for want of an AV1 decoder; NEXUS has its own now (`docs/stage2/VIDEO.md`).
  *Speed:* the thread that feeds the graphics card took about 75 ms for a picture of 320 draws while the card was used to a fifth. **Causes found by measuring a model of such a picture:** each small read went through every picture that
  is newer on the card; each texture's pages were asked for one by one whenever anything changed; any mapping changed anywhere made every texture doubtful (probably the pictures of 200 ms and more); each draw's textures were read twice.
  One full-screen program took 12 to 21 ms on the card because it read its buffers over the bus after a search in a table. All changed (`a4c07ea`, `e3004c0`; docs/PERFORMANCE.md).
  *RAM:* the number on the screen was the whole computer's. The game's own share is shown first now ("5.4 GB (PC 13.8 / 16)"). The room for translated code, one for each core, is smaller on computers with less than 20 GB.
  Found by tests on the way: a raw buffer kept on the card was not given back when only block-shaped data was asked for (30 random runs against a model are equal now); two saves copied within one millisecond took the same folder
  for the older one (`horizon/save_import.cpp`). **None of this has been tried with the games or on a real graphics card.**
- **What test build 21 showed** (26 Dec 2026, 14:00 to 14:05). *Final Fantasy Resonance*: still blue. The new "volume" line names the step: the table of colours at 0x503790000 has the same
  value in every one of its 32,768 texels after it was drawn, though the program had all of its constants. So the constant buffers were not the cause. **Why the graphics card's result is uniform is not known**: the same way
  of drawing is right on software Vulkan. Safety net: a 10-bit table that comes out uniform is worked out on the processor by the shader interpreter (`gpu/vk/table_run.h`), or, if that is uniform too, replaced by one
  that changes no colours, and the report says which, with everything the vertex program was given and gave. The translucency volumes drawn by the same vertex program are still what the card makes of them (all zeros).
  *Ocarina of Time*: everything drawn is exactly zero, and constants of its colour table are infinite. **Found in the source, probable cause:** the display's peak luminance (nx2:vi2, 104) was answered with 0 and the
  brightness of paper white (105) with 80; a console says 300 and 200 for a display without HDR (`horizon/nx2.cpp`). The film stays black (AV1).
  *Speed*: nearly all of the card's time went into shaders writing pictures over the bus into guest memory (65 and 91 ms a picture in Ocarina, 5 to 17 ms a launch in Final Fantasy). Such pictures are now written in the
  card's own memory and moved as whole copies (`gpu/vk/device_pool.h`, `SurfaceCache::Mirror`). *RAM*: 9.2 GB in Ocarina, 5.9 of it kept by the driver: it took in everything mapped. Now only the 32 MiB parts that a
  program reaches; a part a program misses is asked for and the work repeated.
  *Saves*: the save was copied and the game opened 16 files of it and did not find 6; with a black screen nothing of it can be seen. A save that was played on in the NEXUS Engine since the copy is now copied again when the
  one here was not played; when both were, the one here stays, and the report says so. The trail names the files the game looks for ("save: the game opens").
  *Shaders*: each build threw away all saved shaders of the one before. They are compiled again before the start now, with several threads, and the list of pipelines follows them. The NEXUS Engine's collection of the game is
  looked through once for each build, when the processor is idle: `reports/<title>.shaders.txt` says what cannot be translated yet. A start that ended while the driver made pipelines is not repeated.
  **None of this has been tried with the games or on a real graphics card.**
- **What test build 20 showed** (25 Dec 2026, 23:57). *Final Fantasy Resonance*: the same blue world, menus faster (17 to 29 pictures a second, 9 to 11 before), the world 5. The frame
  description shows that the world is drawn rightly up to the last step; there the picture goes through a table of colours (32 x 32 x 32, made once by a program) that gives blue for
  everything. Writing and reading such tables is right in new tests (every block depth, on the device and from memory). Found on the way, and **the likely cause, not proven with the game**: a
  constant buffer bound longer than what is mapped lost **all** its contents, not only its end. Only programs that choose constants with a register reach that far, as those that make such
  tables do, and the report has the notice of it. What is there is read now; the next report also tells what each drawn volume holds and which constants its program had.
  *Ocarina of Time*: the title film runs (black: no AV1 decoder), then the frame's picture goes through a neural network whose instructions (LDSM, HMMA) are not translated, so nothing was
  shown. Its last pass now puts the game's own finished picture there, and says so. Not tried again with either game.
  RAM: up to 5.2 and 5.7 GB. The driver took in whole 256 MiB pieces of a game's heap and keeps what it takes in; now only what the graphics card has mapped.
- **What test build 19 showed** (25 Dec 2026). *Final Fantasy Resonance*: "Continue" works, the save loads and **the game is played**: map, interface and sound, but the world itself is one blue; no device lost, nothing refused in
  the report. 9 to 11 pictures a second in the menu, 4 in the world. *Ocarina of Time*: 18 draws a picture at 56 pictures a second, all black, and no music in the title this time.
  **Ocarina, causes found in the source:** (1) the player of the title film hands its images over before it starts the decoder. NEXUS took "not running" for "at its end" and took them back, so no picture ever came and the film
  stood still (`horizon/nx2_video.inc`; 14 checks in `guest_nx2`). Pictures now also come at their times in the film. The film stays black: there is no AV1 decoder. (2) the graphics driver refused up to 356 MiB of the game's memory
  ("out of device memory" with 250 MiB in use), and programs read zeros there. Most likely the number of allocations: each small block of guest memory was imported by itself, and NVIDIA's driver allows 4096. Small blocks
  now share pieces of 32 MiB (`memory/address_space.cpp`, HostChunk). The allocations of test build 18's end ("no memory" at 254 MiB) fit this too.
  **Final Fantasy, the blue world: cause not known.** The positions of vertex programs are now `Invariant` (a depth pass and the colours after it must agree), which is right in any case. New: `reports/<title>.scene.txt` describes
  one frame now and then, pass by pass, with averages of the targets (`gpu/vk/scene_log.h`): the first pass that is wrong will be in it.
  **Speed:** the table of buffers, which every access of every shader searches, was in the computer's memory and is now in the graphics card's; signals (semaphores, syncpoints, reports) are given when the graphics card is done
  instead of waiting for it there; a changed mapping waits for nothing; large texel buffers are read in place instead of copied for each draw. The performance log says which thread is busy and why the renderer waited.
  **Not yet run with the games.**
- **What test build 18 showed** (25 Dec 2026). *Final Fantasy Resonance*: the opening film and **the main menu** (107 s, 11 to 13 pictures a second); after "Continue" the graphics card is lost in another compute program.
  *Ocarina of Time*: **its menu runs, with music and the sounds of moving about, on a black screen**; after 96 s Vulkan has no memory left.
  **Causes, found in the source and by a test:** (1) a compute program's texture bindings had 32 places, and the memory table and the image records came right after them. The program that is left out since build 17 has 105
  textures (arrays of handles), so textures took the table's place, and its pointers came from there. A test with 64 textures hangs with the old numbering and passes with the new one, where the textures are last
  (`gpu/engines.cpp`). The second program is most likely the same; its size was not in the report. (2) The Switch 2's page of syncpoints is mapped for the graphics chip but is no memory: the table of all buffers was refused
  because of it, and with it every draw that uses a buffer (`GuestMemory::Registers`). The refused table was made again for every draw, and what the last one used was not given back: that is where the memory went
  (`GuestMemoryView::Rebuild`). (3) A texture handle plus zero was not understood, so two vertex programs of Final Fantasy Resonance were refused (`global_bases.cpp`, `Plus`).
  **Also changed, for speed:** an engine's own access to memory waits for the graphics card only when recorded work touches the same bytes and one of them writes (before: whenever any program used memory in place); and pictures that
  programs write or read as storage images are put in order by the graphics card itself (`gpu/vk/tiler.h`) instead of being read back, rearranged by the processor and uploaded. The list of suspects starts again ("suspects 2").
  **Not yet run with the games.**
- **What test build 17 showed** (25 Dec 2026). *Final Fantasy Resonance*, first start: the graphics card is lost as before, and the compute program at work is noted. Second start: that program is left out, **the game goes on
  and plays its opening film**, for about a second. Then it ended itself ("GPU interrupt wait returned FAILED"): the film player opens `/dev/nvhost-ctrl` a second time and takes event slot 0 or 1, and NEXUS had one set of slots for
  all open files, so it took the slot in which the graphics library waited (EVENT_REGISTER answered Busy 14 times, then EVENT_WAIT_ASYNC BadParameter). **Fixed:** each open file has its own slots (`horizon/nvdrv.cpp`; `test_nv.c`).
  *Ocarina of Time* loads its data to the end (20 s), opens its window and hands over its first picture, then uses a wait of the Switch 2's kernel that compares 64 bits (arbitration type 3; Lichii: WaitIfEqual64). **Fixed**
  (`kernel/svc_impl.cpp`; two checks in `guest_nx2`). **Not yet run with the games.**
  **Still open: why that compute program loses the card.** The faster access to buffers of build 17 did not change it, so time alone is not the cause that was supposed. The note about it is kept in later builds, with what the
  driver said, and the report names the program's size, loops, memory, images and instructions. The report of the start before is kept as well ("….before.txt"): the second start had taken it away.
- **What test build 16 showed** (25 Dec 2026). *Final Fantasy Resonance*: no shader is refused any more (89 programs, 57 pipelines), and the graphics card is lost again, 41 s after
  the start, when the scene after the brightness page has been loaded; the waits before it are those of Windows' limit of 2 s. What the driver said was not in the report: the text went to the first place that noticed.
  **Probable cause, not proven:** time. Each word a shader read or wrote through a pointer searched the table of all buffers (a binary search, about 20 reads for a table of some hundred), and storage images go the same way.
  **Changed:** a program looks each buffer up once and remembers it (`GroupGlobalAccesses`, `spirv.cpp` GlobalPointer); a launch of more than 262,144 threads is a submission of its own; endless loops of compute programs end
  after 262,144 turns. **If it happens again**, the driver's words and the draws at work are in every message, and the shader that was at work is written to `independent/shaders/<title>.suspects` and left out (and
  named) at the next start, until another build. *Ocarina of Time* loads up to its saves: it opens storage that it never asked the console to make, and got "not there". The console makes a game's saves at its start and cache
  and temporary storage by itself (Lichii: `savedata_factory.cpp`). **Fixed** (`horizon/fsp_srv.cpp`; three checks in `guest_nx2`). **Not yet run with the games.**
  Recent NVIDIA drivers have faults of their own that end in a lost device (loops that end by unsigned wrap-around, large local arrays; NVIDIA's developer forum, autumn 2026): to be remembered if the causes here do not hold.
- **What test build 15 showed** (25 Dec 2026). *Final Fantasy Resonance* shows pictures and gets to its brightness page (846 pictures, 53 s); then the graphics card was lost
  (`VK_ERROR_DEVICE_LOST`), which ends the game. The report named instructions as refused that build 15 can translate: **the shaders came from the file that test build 12 to 14 had
  saved.** The file is void when the compiler's version number changes, and nobody had raised the number since 23 December, so none of the shader fixes of builds 13 to 15, nor of the
  wrong instructions found by comparison, reached this game. **Fixed for good:** the version is now a hash of the compiler's source, made at every build (`cmake/shader_version.cmake`).
  **The probable cause of the lost card** is a loop that never ended because a compute program that prepares its data was among the refused ones; not proven. A loop now ends after 65,536
  turns (compute: 1,048,576), and if the card is lost again the report says what the driver knows (`VK_EXT_device_fault`) and which draws had begun and ended
  (`VK_NV_device_diagnostic_checkpoints`). *Ocarina of Time* gets through its sound start and into loading its data; it asks for the volume of a device with an empty name, which NEXUS took for
  something missing (Lichii: `audio_device.cpp`, full volume). **Fixed** (`horizon/audren.cpp`, `test_audren_ipc.c`). **Not yet run with the games.**
- **Shader programs as loops and selections** (25 Dec 2026). Every program was one loop around a table of its blocks, which compilers of graphics cards handle badly (18 ms for a picture of 33 draws in
  *Final Fantasy Resonance* on an RTX 4060; what part of it this was is not measured). `gpu/shader/structure.cpp` writes them as a person would; the table stays for the graphs without such a shape.
  **Tests:** `shader_structure` walks 6,000 random graphs both ways; 600 modules pass `spirv-val`; all renderer tests pass both ways (`NEXUS_SHADER_TABLE=1`).
- **The user's saves on the independent engine** (25 Dec 2026). It has its own saves by design, so *Final Fantasy Resonance* did not find the user's. The save of the NEXUS Engine is now copied once,
  at the game's first start here; the original is only read, and a save that is here already is moved to `independent/save/set aside`, not deleted (`horizon/save_import.cpp`, `save_import`).
- **What test build 14 showed** (25 Dec 2026). *Final Fantasy Resonance* got past the motion sensor and stopped in the graphics commands: the data of one method went on in the next
  entry of the command list, which NEXUS took for a damaged list on the first Switch. It goes on there now (`gpu/command_processor.cpp`; `gpu_cp`). Its refused programs used LDG with size 7 and
  condition codes of FSET, and textures whose handles are chosen or computed; a depth texture was read as an integer (`SampledType`). *Ocarina of Time* stopped at the audio
  renderer's revision REv16, now accepted (`audio/renderer.cpp`, `test_audren.cpp`); three argument offsets of Switch 2 services were wrong as well (`horizon/nx2.cpp`; `nx2_test.c`).
  **Not yet run with the games.**
- **Shaders that were translated wrongly without a word** (25 Dec 2026, found by comparison, no game named). Tens of thousands of random instructions were run through NEXUS's translator and through the
  Lichii shader compiler as a reference, on software Vulkan, and the results compared; nothing was copied. Wrong in NEXUS and **fixed**: LOP3 with an immediate read zero for its third
  operand; the half-precision instructions took a constant for two halves (it is one 32-bit float); LOP and LOP3 without a condition left their predicate as it was (it is
  cleared); PSETP's second result; the order of level, offset and sample in TLD; neg and abs of I2F, I2I and Ampere's FSEL; Ampere's HFMA2 with swapped halves. Refused before, translated now:
  .BREV, the condition codes of many instructions and of R2P/P2R, FMZ for halves, computed constant-buffer numbers. **Tests:** `shader_ops`, `shader_textures`. Remaining differences are NaN payloads, the sign of zero, denormals and the last bit.
- **What test build 13 showed** (25 Dec 2026). The names of functions in the report told both causes. *Final Fantasy Resonance*: `nn::hid::GetSixAxisSensorStates` reads the 16 newest
  samples and begins again whenever a storage's sampling number is odd; NEXUS stored the state's own number, so every other one was. The storage has twice the
  number, and one more while it changes (`horizon/hid.cpp`; `test_hid.c`). libnx only compares the number before and after, so its tests had not shown it.
  *Ocarina of Time*: `nn::syncpt::sdk::InitializeEx` signals the first event of nx2:gsv 204, which NEXUS had handed out for waiting only (Lichii: `nx2_gsv.h`,
  "attaches that handle as writable"). `horizon/nx2.cpp`; `guest_nx2`. **Not yet run with the games.**
- **What test build 12 showed** (24 Dec 2026). *Ocarina of Time* gets through its start and the graphics system's; it stopped at svc 0x80, SetGpuMemoryAttribute, because the
  program's list of allowed calls was read for the first console's 128 numbers only, and the call was missing. **Fixed** (`loader/npdm.cpp`, `kernel/svc_impl.cpp`; `guest_switch2`). Attributes can
  now be set over parts that differ, as the console allows. *Final Fantasy Resonance* shows 70 (black) pictures; then its main thread stays in a loop of five cache lines of the SDK and calls
  nothing. **The cause is not known.** The report now names functions by what the modules export, lists each kind of request once with its time, tells refused system calls, and looks at a thread that calls nothing for 3 s: its
  instructions are noted, and after 8 s the interpreter runs it for a while, should the recompiler be what keeps it there ("loop:").
- **What test build 11 showed** (24 Dec 2026). *Ocarina of Time*: the noted instructions ("steps:") show a mutex in the new heap that is tried 170 times and never
  taken; the function that names its owner reads a word of the thread's local region and gets 0. The console's newer kernels leave the thread's own
  handle there, at 0x110 (Lichii: `k_process.cpp`, `svc_thread.cpp`), and the Switch 2's SDK relies on it. **Fixed** in `Kernel::CreateThread`; also the thread's processor
  time at 0x108. **Test:** `guest_switch2` compares the handles of four threads. *Final Fantasy Resonance*: the fix for the pool of 0x21000 bytes was right; it
  now queues a first picture and asked the window for its history of buffers (transaction 17), which was missing (`horizon/vi.cpp`, `test_vi.c`). **Also:** `DC ZVA`, of which
  large memsets are made, went through the interpreter one block at a time: 1 GiB took 1.6 to 2.1 s, now 0.3 to 0.4 s (2-core build machine); Ocarina clears
  about 7 GB at its start. **Not yet run with the games.**
- **What test build 10 showed** (24 Dec 2026, both games ended themselves again). *Final Fantasy Resonance* loads in 5.7 s now (34 s before) and opens the
  graphics driver. The trail shows its memory pools being made: two calls of the driver, the memory marked as uncached, more calls. The last pool, of
  0x21000 bytes, had its mark taken back after three calls, and the program gave up. It is the only one whose size is no multiple of a big page.
  **Probable cause** (the driver's own answers were not in the trail): NEXUS refused to map more of an nvmap object than its size, while the console's
  driver rounds an object up to its alignment (Lichii: `nvmap.cpp`, `aligned_size`). `NvMapObject::Extent`; `ipc_vs_libnx`. Also: `/dev/nvhost-ctrl-gpu` has its two events.
  *Ocarina of Time* gets its heap and ends itself directly after it, with no system call between. **The cause is not known.** Changed for the next run:
  a Switch 2 game's memory regions lie in the order and places Lichii gives them, and the instructions after the heap are run by the interpreter and noted, so that the
  report shows what was compared (`Thread::steps`, "steps:" in the trail). Every refusal of the graphics driver is in the trail now. **Not yet run with the games.**
- **What test build 9b showed** (24 Dec 2026, both games ended themselves). *Ocarina of Time*: `SetHeapSize(0x1ACC00000)` failed with 0xCA01, because the
  first console's limit of 4 GiB was applied to a Switch 2 game (`kernel/svc_impl.cpp`; now the size of its heap region; `guest_switch2` asks for the
  same size). *Final Fantasy Resonance*: `/dev/nvhost-ctrl-gpu` 0x13 (VSMS_MAPPING: which cluster each shader processor is in) was missing (`horizon/nvdrv.cpp`;
  `guest_nx2`). Its loading took 28 s where the production engine takes 3: Poll came back at once whatever its timeout, so a network thread asked
  thousands of times; and reads from 16 KiB on went through another thread (now from 64 KiB on). Whether that was all of it, build 10's trail says: it lists the
  requests that took longest and where the program spent its time. **Not yet run with the games.**
- **Five faults on the way of a Switch 2 game, found before a game met them** (24 Dec 2026, after build 9), by a program that uses the console's driver as
  Ocarina does in the production engine's log: the driver's session was refused without Initialize; an address space with flags 5 was a bad value; a queue
  that waits for a word that the program writes was never looked at again; words behind such a wait could be old ones, read ahead; a compute launch could
  not be told from another address space's. And one by comparing with Mesa's simulator: the condition of a macro instruction was the wrong way round.
  **Tests:** `guest_nx2`, `vk_ampere`. **Not yet run with a game.**
- **Final Fantasy Resonance ended itself when its network thread began** (24 Dec 2026, test build 9; 2162-0001, 3.6 s after its start). The memory fix
  below worked: it reads its data and starts its threads. **Cause:** `bsd:s` RegisterClient answered with the process number (81), as libnx's source names
  that word; the console's SDK takes the first word for an error number, so its socket library gave up at the start and the first EventFd ended the game.
  The trail showed it: RegisterClient, then every session to bsd closed, no StartMonitoring. **Fix:** `horizon/offline_services.cpp` answers 0; command 36
  (newer SDKs) likewise. General: every game that starts Nintendo's socket library. **Test:** `tests/test_services.c`. **Not yet run with the game.**
- **Ocarina of Time (Switch 2) stopped at its first request** (same build): `appletOE` command 10 opens the application proxy for newer SDKs. Added, and
  six processor cores for Switch 2 programs (their metadata allows cores 0 to 5). **Test:** `guest_nx2`, `guest_switch2`.
- **Final Fantasy Resonance gave up with svcBreak** (24 Dec 2026, test builds 7 and 8). The report of build 8 named it: `MapPhysicalMemory` of 0x5ef000
  bytes failed with 0xCE01 (out of resource) while Unreal Engine 5 read `FFRS-Switch.utoc`; it then asked for its system resource (20 MiB, 19.4 of it
  used) and ended itself in `NintendoPlatformMemory.cpp`. **Cause:** `kernel/svc_impl.cpp` counted what svcMapPhysicalMemory maps against the program's
  system resource. That resource only holds the kernel's records (page tables); the memory comes from the program's own. The guest test had the same
  mistake built in. **Fix:** the limit is the program's memory; svcGetInfo 7, 16, 17, 21 and 22 say what the console's kernel says. General: every game with
  a system resource. **Second fault found by it:** each 4 KiB page took a host allocation of 64 KiB; small pieces now share 2 MiB. **Test:**
  `guest/kernel_test.c`: twice the resource is mapped; 1536 single pages in no order, given back and taken again. **Not yet run with the game.**
- **Half-precision numbers with FPCR.FZ16 set** (24 Dec 2026; found by comparing with QEMU, no game of the first Switch can set it): a denormal
  input raised the "input denormal" flag, which half precision never does, and conversions between precisions flushed it. `cpu/softfloat.cpp`; the
  project's own Python model of the arithmetic had the same mistake and is corrected too. Test: `a64_v82_vs_qemu_*`.
- **`9dea9f8` did not compile with Microsoft's C++ library** (24 Dec 2026): `gpu/vk/device.cpp` used `std::clamp` without `<algorithm>`, which GCC's library brings along.
  The hand-made Windows packages are built with GCC and did not show it; the CI's Windows jobs did.
