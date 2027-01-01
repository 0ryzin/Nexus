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

**The user's instruction of 23 Dec 2026, 20:27, about delivery:** no GitHub release, draft, tag or uploaded binary. Complete
packages for Windows x86-64, Linux x86-64 and Linux ARM64 are made outside GitHub, as ZIP files, and handed to the user directly
(`app/tools/release/private_package.py`). Source code goes on being committed to `engine-dev`. Before packaging: validation
finished, all build and test jobs green.

## Current phase

**Engine optimisation and compatibility (the user's briefs of 24 Dec 2026, 00:56 and 01:13).** Only the engine: no updater, installer, NEXUS Native,
ports, new interface features or release work. Order: (1) the two games that stopped (docs/REGRESSION_HISTORY.md, docs/COMPATIBILITY.md),
(2) which engine runs, said plainly, (3) mouse camera, (4) a new baseline on the independent engine (`independent_performance.txt`), then processor,
graphics, memory and shader work by what it shows. The hour of numbers from 00:32 is of the **production** engine. Do not replace the production engine
or change the default without the user's approval.

**The 0.9.14 packages were handed to the user on 23 Dec 2026**, made from `787bd0a` with every CI job green (the Android emulator job
after one rerun: its emulator had not started NEXUS in time; nothing in the app had changed). Next: what the user finds on a PC and a Steam Deck.
How the packages are made, and what was checked: `docs/stage2/PACKAGING.md`.

**In work: test build 36** (see "What test build 35 showed"; read first in the next logs: "the graphics card's time, by the program at work" with its kinds of other work, "where the thread ... the times without a picture for 150 ms", `<title>.sheet1.png`, "brought into the graphics card's memory for programs", and whether the world of Ocarina of Time is seen. Next: the card's own 83 ms in Ocarina of Time's world, the game's loading work in Final Fantasy's stops, AV1.)

**Current test build: 35** (packages from `f96b281`, handed over on 1 Jan 2027, 04:39, with all 21 CI jobs green; see "What test build 34 showed"; read first in the next logs: "the game smooths its picture" and whether the world is seen; "textures read" and "the graphics thread without work" in the slow pictures; "a copy of what a program of the graphics card makes is made by the processor". Next: pictures of Final Fantasy's dots and purple effect; matrix instructions; less work for each draw.) Before it: 34 (packages from `d043184`, handed over on 31 Dec 2026, 03:22, with all 21 CI jobs green; see "What test build 33 showed"; read first in the next logs: "tables of memory" in a picture of Ocarina of Time's world, and whether anything is seen; "left out to keep up" at the film; the reason beside "draws whose counts only the card knows"; whether the magenta blocks are gone. Next: matrix instructions, the rest of the programs with handles from memory, the graphics thread in two at `Maxwell3D::Draw`, AV1.) Before it: 33 (packages from `0b267e8`, handed over on 30 Dec 2026, 21:58, at the user's word **before CI had run**: its jobs had been in GitHub's queue since 19:48; look at them first; see "What test build 32 showed"; read first in the next logs: "pipelines made without optimisation first" and how long the slowest pipeline took in Ocarina of Time; "draws whose counts only the card knows N, read here M" and the reason in the report; "game code translated" in the second start against the first; the threads "graphics" and "recorder"; "the first:" of what is still written back. Next: matrix instructions, F2IP's mode, the graphics thread in two at `Maxwell3D::Draw`, AV1.) Before it: 32 (packages from `b748144`, handed over on 30 Dec 2026, 08:15; see "What test build 31 showed"; read first in the next logs: whether Ocarina of Time passes 169 s, "instructions run one by one", "in the N pictures with 600 draws", the graphics thread's places for "the pictures with much to draw", and the reasons in brackets under "written back to the game's memory". Next: the graphics thread in two (commands and state; recording), indirect draws without the processor, pipelines at battle entry, AV1.) Before it: 31 (packages from `17b335e`, handed over on 30 Dec 2026, 06:25; see "What test build 30 showed"; read first in the next logs: "PC free" and "parts given back for others, at most" in the performance logs (the hard limit for pinned memory: his PC froze in build 30), "textures by handles from memory", "a mesh program without outputs" (gone?), "the graphics card's time"; the films' line with KiB per frame. Next: a timeline of the busy pictures, draws at 26 us or less in Final Fantasy Resonance, pipelines at battle entry and teleports, AV1.) Before it: 30 (see "What test build 29 showed"; read first in the next logs: "refused", "memory: the game has mapped", "pause:" in the trails; "the kernel's lock: held for" and the reasons under "written back to the game's memory" in the
performance logs; whether "all of it because of a program that writes anywhere" is gone. Next: per-draw work of the graphics thread, mesh and task programs, AV1.) Before it: 29 (see "What test build 28 showed"; read first in the next logs: "the game uses more memory than a console gives it" with its numbers in Ocarina of Time's trail; `independent_performance_<title>.txt` for each game: the slowest
pictures with "game code translated" and the milliseconds of "mappings changed", "were read at the start", and where the graphics thread and cores 0 to 2 were (unwound now). Next: mesh and task programs, matrix instructions, AV1 twice as fast, the card's lists of commands without the processor.) Before it: 28 (see "What test build 27 showed"; read first in the next logs: the `== frame N, after the picture turned black` parts of `<title>.scene.txt` with "picture: black" in the trail; "the film that is stretched is at"; "the disk, since the
program began"; "the game asked for each of its frames to stay". Next: mesh and task programs (87 and 6 of Ocarina of Time's 3,227; facts in `docs/research/ENGINE_IDEAS.md`), the matrix instructions, indirect draws without the processor, AV1 twice as fast.) Before it: 27 (see "What test build 26 showed"; pictures are described only with the switch in Settings; read first in the next `independent/reports/<title>.scene.txt`: "on the card: N samples covered" and "LOST"; in the `.txt`: "a list of commands is damaged"; in the log: "batches N, signals that shared one", "the first:" after each wait. Next: indirect draws without the processor, the matrix instructions, AV1 twice as fast or by the card; read first in the next log: "written back to the game's memory through the processor", the waits with their milliseconds, "a pass of a neural network over" and "the film is stretched" in the trail; next: draws whose counts programs make without waiting for them, texture handles that Ocarina of Time reads from tables in memory (`0400486024dec000.shaders.txt`), code shared by the cores). Before it: 23 (`cfd45fd`; see "What test build 22 showed"; read first: "what the engine did, per picture", the slowest pictures and the graphics thread's functions at the end of `independent_performance.txt`; "a movie", "through a pointer whose origin" and "table of colours" in the trail). Before it: 22 (`62adda0`; see "What test build 21 showed"; it had: "a volume of one colour" with "vertex 1:" and "draw 0x..: constants" in `<title>.scene.txt`, `<title>.shaders.txt`, "save:" and "shaders:" in the trail, the memory columns and "asked for late" in `independent_performance.txt`). Before it: 21 (`0a921bf`; see "What test build 20 showed"). Before it: 20 (`b859c60`; see "What test build 19 showed"). Before it: 19 (`3c2a2b0`; see "What test build 18 showed"). Before it: 18 (`462bba5`; see "What test build 17 showed"). Before it: 17 (`2db0974`; see "What test build 16 showed"). Before it: 16 (`1190c06`; see "What test build 15 showed"). Before it: 15 (`667edd8`; see "What test build 14 showed"). Before it: 14 (`2153392`; see "What test build 13 showed"). Before it: 13 (`4843d7a`; see "What test build 12 showed"; for Final Fantasy Resonance read the "loop:" and "steps:" lines and the function names). Before it: 12 (`9494f9d`; both causes that build 11 showed are fixed: see "What test build 11 showed"). Before it: 11 (`4d58954`, 24 Dec 2026; docs/REGRESSION_HISTORY.md, "What test build 10 showed"). Final Fantasy Resonance: the probable cause of its end
is fixed. Ocarina of Time: the cause is not known; build 11's trail notes the instructions after the heap ("steps:"). After the user's next run read
`independent/reports/<title>.trail.txt` for both games. The user asked (24 Dec, 21:36) not to be sent builds that do not bring the games further.

**Brief of 24 Dec 2026, 17:34:** (1) Switch 2 games on the independent engine, in stages (`docs/stage2/SWITCH2.md`; step 1 done, step 2 next: am and
`nx2:*`), (2) the svcBreak of Final Fantasy Resonance, (3) the matrix `docs/stage2/MATRIX.md` kept current, hourly reports.

## Latest verified commit

The head of `engine-dev` (this file is updated in the same commit as the work it describes).
Every push goes through a full local run (release and ASan+UBSan, all tests). CI: `9338de3` has every
job green, `arm64` included. (`101cf9b`: all checks pass, but two jobs failed because the harness wanted system calls that
nobody needs in real time; changed since.)

## Completed (verified)

| Item | Evidence |
|---|---|
| **Programs NEXUS did not write** (23 Dec): devkitPro's switch-examples, built with their own toolchain; every 3D one draws, three programs end otherwise for known reasons | CI job `nexus-homebrew`, `tests/homebrew/expected.txt`; pictures not compared with a console's |
| **A whole game** (23 Dec): QuakespasmNX with LibreQuake's data runs for the job's four minutes, with buttons pressed; also the homebrew menu and borealis' demo | CI job `nexus-homebrew`, part `apps`; judged by numbers about its pictures, which nobody has looked at; software Vulkan |
| **The same game in the application** (23 Dec): started from the library, played for minutes inside NEXUS's own windows (Windows: WebView2; Linux: GTK) with keys through the user's bindings, paused under NEXUS Home and continued | `app/tools/uitest/native_app.py`, workflow `nexus-homebrew`; software Vulkan |
| All eight file formats through the application: NSP, XCI, NRO, NSZ, XCZ, NUP, NCA, NSO (23 Dec) | `app/tools/uitest/independent_formats.sh`; made-up packages, compressed only with NEXUS's own test encoder |
| Renderer: draws, clears, compute, textures (incl. depth and stencil, cube arrays, 1D arrays), surface cache, texture cache, batching, front face, depth clip range and clamp, depth-only draws, instancing, constant attributes, points, lines (incl. smooth), quads and polygons, 2D copies (point and bilinear) | `test_vk_renderer` 196 checks, `test_gpu_cp`; lavapipe only |
| Draw state (23 Dec): vertex id and base vertex, restart at any index in any topology, provoking vertex, depth bias, polygon mode, depth bounds, clip planes, second blend source, read-only depth, conservative rasterisation; textures: coordinates in texels, min/max filters, own border colours, all clamp modes but one, header level bias and clamp, 4- and 5-bit formats, register offsets; viewport swizzles, output saturation, mirrored viewports; arrays of textures, texture and sampler handles kept apart, SHFL, lane masks and ballots; vertex programs A and B; ZF32_X24S8 targets, X formats; 2D copies and resolves on the device; ASTC unpacked where the device has none | `test_vk_renderer` 433 checks on llvmpipe (1,809 on SwiftShader) in both kinds of memory, 3,200 random texture programs without a difference; lavapipe only; window clip rectangles not tested |
| Start values, lower-left origin, positions in pixels, DRAW_TEXTURE, targets off or shared, separate topology, doubles in shaders, unknown registers told (23 Dec) | `test_vk_renderer` 480 checks, `test_shader_ops` 419, 6,000 random programs with doubles without a difference; sources: docs/research/GPU_FACTS.md; lavapipe only |
| Pipelines of earlier runs made before the start (23 Dec) | `vk_renderer_prebuilt`, `test_disk_cache` 24 checks; lavapipe only |
| Services found by comparing with Lichii: several programs per game, inline keyboard, save records, volumes, alarms and others (23 Dec) | `test_services.c` 168, `test_fsp.c`, `test_engine_game` 64 checks |
| ETC2, 64-thread subgroups, memory kinds in copies, robust access (23 Dec) | `test_vk_renderer` 501 checks, ETC2 against SwiftShader |
| NEXUS's settings and user reach the engine: docked, language, region, user, V-Sync, aspect, scaling filter, anisotropy, speed limit (23 Dec) | `test_content`, `test_vk_present` 58 checks, `independent_engine.py` 14 checks |
| The same flow in NEXUS's own window, Windows (WebView2, SwiftShader) and Linux amd64 and arm64 (GTK, lavapipe) | `app/tools/uitest/native_window.py`, `nexus-window` workflow: all three passed at `dfe5621` (software Vulkan) |
| Address spaces of 36 bits and of 32 bits without the alias region | `guest_exefs_36`, `guest_exefs_noalias` |
| Going on past gaps (`emulator.independentKeepGoing`, `independent/reports`) | `test_engine_game` 58, `test_gpu_cp` 64 checks, `TestLastMissingReport` |
| Texture buffers, multisampling and resolves, layered and multi-viewport rendering, all clears, storage images | `test_vk_renderer` 242 checks; `tests/deko3d` 30 checks with the real deko3d library; lavapipe only |
| Shader compiler: all common instructions, functions, jump tables, storage images, handles in registers | `test_shader_ops` 392 checks; random programs, lavapipe against the IR interpreter: 0 differ |
| Presentation in a host window | `test_vk_present`; `NEXUS_IPC_WINDOW=1 test_ipc` |
| Audio core, sinks (PulseAudio/PipeWire, ALSA, WASAPI), `audout:u` | `test_audio`, `test_audout.c`; no real sound hardware tried |
| AudioRenderer (`audren:u`): voices, mixes, splitters, all nine effects, sinks, output devices; the output device is reopened when lost | `test_audren` 229 checks, `test_audren_ipc.c` 43 checks with libnx's audio driver; no game or real speakers |
| xenOS services a game opens at start-up: network (airplane mode), friends, reports, add-on content, fonts, run-time modules, library applets, set:sys, more of am and acc | `test_services.c` 106 checks through libnx's IPC client; no game |
| Content: updates (BKTR), compressed NCAs, add-ons, control data, firmware fonts | `test_content` 71 checks, `guest_content_update`; synthetic packages only |
| `hwopus` (libopus 1.5.2, vendored), `mii:u`/`mii:e`, `irs` | `test_opus.c` 49 checks, `test_services.c` 133; no game |
| Controllers: eight players, SDL 3 (Xbox, DualShock, DualSense, Pro, Joy-Con, Deck, generic), layouts, dead zones, motion, vibration, hot-plug; keyboard and mouse from the application's settings | `test_pads` 33, `test_keyboard` 38, `test_hid.c` 96 checks; SDL virtual controllers only, no real one |
| The game inside the NEXUS window (`embed`, reveal, resize, NEXUS Home paused or in the background, shortcuts, screenshots, status) | `test_window` 22, `test_engine_game` 35 checks on X11 (Xvfb, lavapipe) with a guest program; Win32 only compiled; the Linux app's GTK side only compiled |
| Shader and pipeline cache on disk per game (`<data>/independent/shaders`), written every 30 s and at the end, read at start with `loadStage`/`loadDone`/`loadTotal` | `test_disk_cache` 18 checks (next start, damaged files, another device); lavapipe only |
| **The real application with the real engine**, from the library to playing inside the window, dialogs, Home and close | `app/tools/uitest/independent_engine.py` 27 checks, with sound, a virtual controller and unchanged production data (Xvfb, lavapipe, guest program); `GOPROXY=direct` builds the app here |
| The console's keyboard and error message shown by NEXUS | `test_engine_game` 49, `game_dialog.py` 15 checks, `TestConsoleKeyboard` |
| Floating point and SIMD on the host's unit | `jit_check --simd`: 3.4 million random instructions on x86-64, 1.7 million on the simulated ARM64 host |
| Render targets stay on the device: guest memory watches and holds pages, targets are copied to textures without passing through it; draws share render passes and buffers | `test_vk_residency` (random work against plain memory, 34 seeds, no difference), `test_vk_renderer` in both kinds of memory, `test_memory`, `test_jit`; lavapipe only |
| Long runs (23 Dec): 400,000 random GPU operations with the same results as plain memory and flat memory use; the guest game in a window for 15 minutes | `test_vk_residency 400000 78` (once), `vk_residency_long` in ctest; lavapipe only |
| The GPU on its own thread (default when NEXUS runs a game) | `ipc_vs_libnx_gpu_thread`, `vk_residency_thread`, ThreadSanitizer on both with no report in NEXUS code; the real application 13 checks; lavapipe only |
| A host thread per emulated core (default with four host processors or more) | `smp_test` 19 checks and the kernel test in both schedulers, `test_cores`, the engine tests and the real application with it; ThreadSanitizer without a report in NEXUS code; two host processors only |
| 32-bit code (A32, T32) without the interpreter: integer, VFP, Advanced SIMD, IT blocks, computed branches (23 Dec) | `jit_check --a32`, `--t32`, `--a32-fp`, `--t32-fp` on x86-64 and in the simulated ARM64 host; `jit_bench` a32_function 57 times the interpreter; no 32-bit game run |
| Quake for 45 minutes inside NEXUS on Windows, Linux amd64 and arm64 (23 Dec) | side branch `homebrew-3d-1831`: pictures kept changing, memory level; software Vulkan |
| ARM64 host back end of the recompiler | encoder against LLVM (90,000 forms), `test_jit --a64-host`, `jit_check --a64-host` (200,000 random programs), on the ARM64 CI runner's processor |
| Films (23 Dec): H.264 and VP9 decoders of NEXUS's own, the console's decoder and scaler devices | `test_video` 44 checks: byte for byte ffmpeg's and libvpx's output, also through the console's structures and command lists; `test_nv.c` with libnx's channel code; no game |
| SVCs: memory attributes, physical memory, resource limits, thread activity and context, transfer memory, user-buffer requests, code memory, the program's own exception handler | guest program, 79 checks in every mode |
| Engine library `nexus_engine` (ABI v2), session thread, keyboard input, real-time pacing | `test_engine_abi` (CI under Xvfb) |
| App: setting `emulator.independentEngine`, `Engine/independent` packaging (Windows, Linux) | `nexus-linux-app` CI; full packaging not run yet (`main`/`build/**` only) |

## Outstanding (mandatory for 0.9.14), in working order

1. **GPU:** in this order:
   - more deko3d tests: multisampled draw and resolve, blits, textures, compute, storage images;
   - performance: (2D copies, render-target textures, showing frames, instances, meshes: done);
   - the rest of RENDERER.md "Review" one by one.
2. **AudioRenderer:** done, except `audctl` (system volumes; few games use it) and manual execution mode.
3. **xenOS:** the inventory is in `docs/stage2/SERVICES.md`. Still missing:
   - films: VP8 and H.265 (rare), interlaced H.264, `/dev/nvhost-nvjpg` (docs/stage2/VIDEO.md; H.264 and VP9 are done);
   - `mii`: the console's own default characters (NEXUS has its own; the conversions are done);
   - rare SVCs: 0x23, 0x40-0x44, 0x50.
4. **Input:** done (per-controller dead zones, calibration, triggers and vibration since 23 Dec: `test_pads` 48 checks,
   `pad_feel.py` 8 checks), except: keyboard bindings made in an "input profile" of the production engine for controllers.
5. **Presentation inside NEXUS:** done for Windows and X11, and run in the application's own windows by CI (WebView2,
   GTK on x86-64 and ARM64; see Completed). Still to do: a Wayland desktop without XWayland.
6. **CPU:**
   - x86-64 Linux uses the JIT already (the session defaults to it; `guest_kernel_jit` passes on
     Linux CI). This still needs a check that System V, W^X and invalidation are covered by tests.
   - (ARM64 host back end: done, see Completed.)
   - Speed: (linked blocks and better x86-64 code: done, 5x in the integer loops; native floating point
     and SIMD: done, 25x in that loop.) A thread for the GPU, one per emulated core: done. Figures from software and from hardware kept apart.
7. Cross-platform integration checks.
8. Coordinated automated validation; the readiness checklist (brief section 10, items 1-13).
9. The private 0.9.14 packages (ZIP files, not on GitHub), with install notes, known issues and changelog.

## Known problems and risks

- **No real game has been run on the independent engine.** Many services are missing, so a
  commercial game will stop at start-up with a named gap.
- **All GPU validation is on lavapipe**, a software driver. No real GPU has run any of it.
- **No real sound device has been tried.** WASAPI and Win32 have only been compiled by CI, never
  run.
- **Refusals inside services and the renderer:** the review of 23 Dec found several that ordinary games would have met
  (REGRESSION_HISTORY). A first real game may well find more.
- **On a Wayland-only desktop** (no XWayland) the game would open a window of its own; everywhere else it is
  inside NEXUS.
- **Speed.** The threads were only run on two host processors. The recompiler itself is fast in small
  loops (PERFORMANCE.md); what a commercial game needs is not known.

## Blockers

None needs a user decision. External limits:
- no GPU, sound or controller hardware in the development workspace;
- no Windows machine to run on;
- no Steam Deck.

All of these need the user's own testing session; until then CI and software drivers are the
validation.

## Failed tests

None known. (The `arm64` crash since `6d2a4b2` was a decoder error, fixed in `cc653ef`: REGRESSION_HISTORY.)

## ETA (realistic ranges, in working sessions of the current length)

| Phase | Sessions |
|---|---|
| Review of the remaining refusals | 1–2 |
| Rare services, graphics cases and settings | 1–3 |
| Readiness checklist, soak, private build | 2–4 |
| **Total** | **3–6** |

## Next exact actions

0. (23 Dec, after the packages) The user's test results come first. Since then added: play records, EventFd, `jit:u` (SERVICES.md). They are not in
   the packages of `787bd0a`. The commands compared with Lichii's lists that are left: `set` 7, 9 and 12, and those of the console's own menus.

1. File formats (required by the user on 23 Dec 2026): **all eight done** and started from the library (LOADERS.md). Open: the
   zstd decoder has only read files of NEXUS's own encoder. Its comparison with the reference encoder was blocked by the
   session's safety check: not to be run, nor replaced by something like it, unless the user asks for that test.
2. (Refusals: reviewed on 23 Dec in services, nvdrv's devices, kernel, archives, shader compiler and renderer. What is left is
   listed in RENDERER.md, "Refused for now", and SHADERS.md.) Next: the rare services of SERVICES.md, "Known missing".
3. The readiness checklist in `docs/stage2/READINESS.md`: items 1, 4 and 8 are open; a new soak run.
4. The private packages with `private_package.py`; the user tests them on a PC and a Steam Deck. What they report comes next.
