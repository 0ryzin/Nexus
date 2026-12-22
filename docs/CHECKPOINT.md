# NEXUS development checkpoint

Read this first when resuming (CLAUDE.md points here). Then check the repository itself (`git log`, CI) before trusting
any line here. Updated at each milestone and before stopping.

## Programme objective

**NEXUS 0.9.14, the private testing milestone for the independent engine.** The user's brief of
22 Dec 2026 is summarised here. A user opens NEXUS, picks a game from the existing library, sees
the existing preparation and shader-loading screen, and plays the game **inside the NEXUS
window**. The game must run on the independent engine throughout:
- the NEXUS CPU (JIT on x86-64 Windows and Linux; an AArch64 JIT for ARM64 Linux);
- xenOS services, including the AudioRenderer;
- the Vulkan renderer;
- a full controller system (Xbox, DualShock, DualSense, Pro Controller, Joy-Con, Steam Deck,
  generic devices), with the keyboard kept.

The production engine stays installed, stays the default, and is the fallback. Its saves and keys
are never overwritten. No public release, no tag, no change to `main` without explicit permission.
**The build is not to be prepared until every mandatory item below is done and integrated.**

## Current phase

Phase 2 of 9: mandatory GPU functionality (the brief's priority 1).

## Latest verified commit

`a07d88e` on `engine-dev` (cube and 1D arrays; local tests 210/210 renderer checks, CI pending).
The previous all-green CI state is `8290898`.
- CI all green for code commit `8290898`: core, ASan/UBSan, TSan, windows (clang-cl), arm64,
  shader-vulkan with Xvfb, shader-reference and shader-samples.
- `nexus-linux-app` (the Go app) passes on `b37ae33`.

## Completed (verified)

| Item | Evidence |
|---|---|
| Renderer: draws, clears, compute, textures (incl. depth and stencil, cube arrays, 1D arrays), surface cache, texture cache, batching, front face, depth clip range and clamp, depth-only draws, instancing, constant attributes, points, lines (incl. smooth), quads and polygons, 2D copies (point and bilinear) | `test_vk_renderer` 196 checks, `test_gpu_cp`; lavapipe only |
| Presentation in a host window | `test_vk_present`; `NEXUS_IPC_WINDOW=1 test_ipc` |
| Audio core, sinks (PulseAudio/PipeWire, ALSA, WASAPI), `audout:u` | `test_audio`, `test_audout.c`; no real sound hardware tried |
| Engine library `nexus_engine` (ABI v2), session thread, keyboard input, real-time pacing | `test_engine_abi` (CI under Xvfb) |
| App: setting `emulator.independentEngine`, `Engine/independent` packaging (Windows, Linux) | `nexus-linux-app` CI; full packaging not run yet (`main`/`build/**` only) |

## Outstanding (mandatory for 0.9.14), in working order

1. **GPU:** (cube arrays and 1D arrays: done, `a07d88e`.) Texture buffers (needs the shader compiler's buffer
   images); multisampling (MSAA targets, resolve, multisampled textures); partial, integer and
   layered clears; layered rendering; then the remaining items in RENDERER.md "Review",
   individually.
2. **AudioRenderer** (`audren:u`): work buffer size, open, `RequestUpdate` with behaviour,
   memory pools, voices (PCM16, PCM8, float, ADPCM; wave buffers, loops, pitch and resampling),
   mixes, splitters, sinks (device and circular buffer), effects (at least aux, delay, reverb,
   biquad, or each refused with its name), performance, and the system event. Also `audctl` and
   `auddev`.
3. **xenOS:** a service inventory (`docs/stage2/SERVICES.md`). Then the missing services games
   open at start-up: `pl:u` (shared fonts), `acc:u0`/`acc:u1` status, `ns`, `aoc:u`, `pctl`,
   `friends`, `nifm`, `prepo`, `bcat`, `ssl`, `set:sys`, `hwopus`, `caps`, `mii`, `ldn`, `erpt`,
   `fatal`. Also the missing SVCs (0x03, 0x22, 0x2C/2D, 0x30-0x33, 0x40-0x45 sessions, 0x50-0x52
   shared and transfer memory, and the rest).
4. **Input:** a shared controller abstraction and back ends.
   - Windows: XInput, plus raw HID for DualShock, DualSense, Pro Controller and Joy-Con.
   - Linux: evdev with hot-plug through inotify on /dev/input; hidraw for rumble and motion where
     possible; Steam Deck controls through Steam Input's virtual pad or hidraw.
   - Features: dead zones, bindings, profiles, player assignment, rumble, motion.
   - App: connect to the existing controller settings (`nexus_engine_controllers`,
     `nexus_engine_set_controllers`).
5. **Presentation inside NEXUS:**
   - Embed into the NEXUS window (`ownerWindow`/`embed` in the start request; Win32 child
     window; X11 reparenting into the NEXUS window).
   - Honour `revealOnRequest`, `nexus_engine_reveal`, fullscreen and resize.
   - Report the loading stage: the shader preparation screen (`loadStage`/`loadDone`/
     `loadTotal`), using the independent shader cache.
6. **CPU:**
   - x86-64 Linux uses the JIT already (the session defaults to it; `guest_kernel_jit` passes on
     Linux CI). This still needs a check that System V, W^X and invalidation are covered by tests.
   - An AArch64 host JIT back end for ARM64 Linux, with differential tests against the
     interpreter.
   - Profiling and optimisation, with figures from software and from hardware kept apart.
7. Cross-platform integration checks.
8. Coordinated automated validation; the readiness checklist (brief section 10, items 1-13).
9. The private 0.9.14 build as drafts, with install and update notes and known issues.

## Known problems and risks

- **No real game has been run on the independent engine.** Many services are missing, so a
  commercial game will stop at start-up with a named gap.
- **All GPU validation is on lavapipe**, a software driver. No real GPU has run any of it.
- **No real sound device has been tried.** WASAPI and Win32 have only been compiled by CI, never
  run.
- **The app has never been run with the independent engine.** The development workspace cannot
  build the Go app (no module downloads); only CI builds it.
- **The game currently opens its own window.** The brief forbids that for 0.9.14 (item 5).
- **ARM64 Linux runs the interpreter.** No AArch64 JIT exists yet.

## Blockers

None needs a user decision. External limits:
- no GPU, sound or controller hardware in the development workspace;
- no Windows machine to run on;
- no Steam Deck.

All of these need the user's own testing session; until then CI and software drivers are the
validation.

## Failed tests

None at `8290898`.

## ETA (realistic ranges, in working sessions of the current length)

| Phase | Sessions |
|---|---|
| GPU mandatory items | 3–5 |
| AudioRenderer | 3–4 |
| xenOS services and inventory | 6–10 |
| Input system | 3–5 |
| Embedded presentation and shader loading | 2–3 |
| AArch64 JIT | 4–6 |
| Validation and build | 2 |
| **Total** | **23–35** |

The total is higher than the previous report's 10–13 because the brief now requires a full
controller system, embedding, the AArch64 JIT and a complete GPU feature set.

## Next exact actions

1. **Texture buffers.** On Maxwell a buffer fetch is an ordinary 1D `TLD`, and the texture
   header (TIC type `ONE_D_BUFFER`, 6) decides at run time that it reads a buffer. So:
   - (a) In `gpu/texture.cpp`, decode the buffer header's 32-bit width. deko3d puts
     `width_minus_one` and `width_minus_one_16_31` in `texture_image_control_block.h`; read the
     bit positions from there.
   - (b) Pass "buffer" per texture handle into compilation, as `StageInterface::texture_kind`
     already does for integer versus float. The kind comes from the TIC in
     `gpu/engines.cpp`/`renderer.cpp`; bump the shader cache format.
   - (c) In `gpu/shader/spirv.cpp`, a `Dim Buffer` image as `OpImageFetch`, and on the Vulkan
     side a `UNIFORM_TEXEL_BUFFER` with a buffer view over the guest bytes (copied, or the
     in-place global view).
   - (d) Test: `TLD.LZ 1D` against a buffer TIC in `test_vk_renderer`; and a mutation check.
2. **Multisampling:**
   - MSAA colour and depth targets (`SET_ANTI_ALIAS_ENABLE`, the surface's sample count, the
     sample layout in guest memory);
   - resolves (2D engine copies from MSAA surfaces and the `RESOLVE` path);
   - multisampled textures (`TLD.MS`).
3. Partial, integer and layered clears; layered rendering. Then the AudioRenderer.
