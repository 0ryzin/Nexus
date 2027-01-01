# NEXUS application performance (0.4.0)

## How it was measured

- **Setup.**
  - NEXUS ran with the stand-in engine (`NEXUS_FAKE_ENGINE=1`) and a portable data folder.
  - The interface ran in Chrome through Playwright, with the startup animation off.
  - Each figure is the median of 5 runs.
  - Two libraries were used: the normal test library (8 entries) and a large one (408 entries).
- **Scripts.** `app/tools/perf/ui_timings.py` and `app/tools/perf/idle_cpu.py`.
- **Limits.**
  - The engine and games are not part of these numbers.
  - The test machine is a Linux container, not a Windows PC with WebView2. The absolute times will differ on a user's PC, but the before/after comparison is like for like.

## Results

### Startup and navigation

| | 0.3.0 | 0.4.0 |
|---|---|---|
| NEXUS server ready after start | 10 ms | 10–14 ms |
| Interface loaded with data (8 games) | 248 ms | 260–304 ms |
| Interface loaded with data (408 games) | — | 333 ms |
| `/api/state` response | 4 ms | 3–5 ms |
| Open Home | 23 ms | 23–29 ms |
| Open Library (8 / 408 games) | 22 ms / — | 21 ms / 71 ms |
| Open System Settings | 51 ms | 42–73 ms |
| Open Media | 60 ms | 38–62 ms |
| Memory: NEXUS process | 19.2 MB | 19.1–19.3 MB |
| Memory: interface JavaScript heap | 2.6 MB | 2.6 MB |

Startup and navigation were already fast and stay the same within measurement noise. With the
startup animation on, the interface waits for the animation (about 4 s, a user setting): that is
by design, not loading time.

### Idle CPU while NEXUS is open (408-game library)

| Screen | 0.3.0 | 0.4.0 |
|---|---|---|
| Home | 5.3 % of a core, 60 style recalculations/s | **0.3–0.4 %**, 1/s |
| Library | 12.3 % of a core, 20 recalculations/s | **0.3–0.4 %**, 0/s |
| Settings | 1.6 % | 0.2 % |
| NEXUS server (Go), idle | 0 | 0 |

This matters most while a game runs in the background behind NEXUS Home.

## What was changed

1. **The focus highlight animated `box-shadow` and `border-color`.** Every frame was repainted on
   the main thread for as long as a tile had focus, which is always on Home and in the Library.
   It now breathes with `opacity` only, which the GPU compositor handles without a repaint.
2. **Controller polling ran every frame even with no controller connected.**
   - Now it runs every frame only while a controller is connected.
   - Otherwise it checks four times a second, and the browser's `gamepadconnected` event switches back to every frame immediately.
3. **The running-game dot and the recording indicator** pulsed with `box-shadow`. They now use `opacity`.
4. **The loading bar** moved with `left`, which forces a layout on every frame while a game is loading, exactly when the CPU is busy compiling shaders. It now moves with `transform`.

## 0.9.3 against 0.9.2, measured (24 Nov; Linux, headless Chrome, stand-in engine)

Same machine, same fixture, builds 08c3bea (0.9.2) and 0.9.3 (d0549ef's source). Compare builds
with these numbers; they are not Windows or Steam Deck numbers.

**Startup** (`tools/perf/startup_timings.py`, median of 5, ms from process start):

| | server | interface ready | library | Home interactive | account |
|---|---|---|---|---|---|
| 0.9.2, animation off | 14 | 120 | 133 | 190 | 1 |
| 0.9.3, animation off | 15 | 113 | 118 | 194 | 1 |
| 0.9.2, animation on | 14 | 115 | 120 | 4475 | 1 |
| 0.9.3, animation on | 14 | 127 | 131 | 4507 | 2 |

No change beyond run-to-run noise.

**Idle cost** (`tools/perf/idle_baseline.py`, 10 s per screen; page main-thread busy % of a core,
script ms/s): Home 0.15 % / 0.59 → 0.15 % / 0.57; Home with a controller 0.56 % / 3.60 →
0.60 % / 3.74; Library with a controller 0.89 % / 3.48 → 0.79 % / 3.39; Settings with a
controller 0.47 % / 2.84 → 0.47 % / 3.21; game in front 0.08 % / 0.50 → 0.08 % / 0.48. Server
CPU 0-0.5 %, memory 21-22 MB in both. The sturdier controller handling (error-proof polling, hat
D-pad, logging of the first presses) costs nothing measurable.

**Account status while pictures upload** (`TestStatusFastWhileArtUploads`: three pictures,
0.7 s per upload request): slowest `Account.Status` 1.964 s in 0.9.2, 1 ms in 0.9.3. This is the
request the account page and the Home account indicator wait for.

## Ocarina of Time loading, measured from the user's logs (17 Nov 2026)

Source: the engine log (`eden_log.txt`) and `nexus.log` of two real sessions on the user's PC.

- **PC:** RTX 4060, driver 621.14, 6.3 GiB VRAM shown to Vulkan.
- **Game and engine:** NEXUS Engine 0.8.0 on build 316.
- **Settings:** resolution setup 3, async shaders on, shader preparation "Always", FSR3 frame
  generation on.

Times are seconds; the Play click is at most 0.2 s before the session starts (`nexus.log`).

| Step | 13:31 session (first after preparing) | 14:39 session |
|---|---|---|
| Shader preparation (convert the game's shaders) | 14.3 s | 0.0 s (already current) |
| Game loading starts (after the session starts) | 2.5 s | 2.0 s |
| Pipelines from the shader cache (1,304) | 75.0 s | 5.8 s |
| **Boot precache of compute programs** | **512.8 s**: 4,141 of 4,671 built, then *Start now* | **81.9 s**: 4,250 of 4,671 built, then *Start now* |
| First frame (title screen), after the session started | 600 s | **99.3 s** |
| Loading the save: from the first unmapped reads to normal frames | — (NEXUS closed; fixed since) | about 12 s (191.7 → 203.6 s); one 8.7 s frame |

### What these show

- **The boot precache was most of the wait, and its work was thrown away.**
  - It builds the game's 4,794 compute programs once to fill the GPU driver's cache.
  - Only a precache that ran to the end was remembered. After *Start now*, the next boot again
    had "4,671 of 4,794 to build", although 4,141 and then 4,250 had already been built.
  - The second run was 6× faster only because the driver's own cache answered.
- **Fix: engine patch 0028.** The programs built are recorded next to the precache file, every
  20 s and when it ends early. The next boot builds only what is left, about 420 programs here.
  - Safety: the same checks as the "done" marker (precache contents, driver, device, cache
    version, settings variant).
  - **Not measured yet:** the expected next boot is roughly 10 s plus the remaining programs,
    instead of 100 s. That is not claimed until a session on that PC shows it.
- **Pipelines from the cache:** 75.0 s the first time (cold driver cache), then 5.8 s. Nothing to
  change.
- **Save load (about 12 s).** In the log:
  - 277 ASTC textures decoded on the GPU (11.9 s of decode time over the window);
  - five graphics pipelines not in the cache, built asynchronously but finishing together after
    5.5–7.9 s;
  - 1.5 s trimming zero pages.
  
  The pipelines reach the cache for the next load. Why their builds waited is not known from the
  log (no stutter trace). Nothing was changed there without a measurement.
- **CPU and RAM:** the engine log records memory, not CPU. About 4.2 GB of guest memory was
  resident after the load, with 2.9–3.1 GB of Windows commit left. NEXUS's own interface process
  was idle.
- **Not measured:** time from selecting a save to control of Link, CPU use per thread. A stutter
  trace (`EDEN_NX2_STUTTER_TRACE=1`) of one save load would show the second.

## 0.8.0 refinement pass: no regression, measured (18 Nov)

Linux, headless Chrome, stand-in engine, `idle_baseline.py` (8 s per screen) and `nav_soak.py`
(30 rounds), build `896280a` (before the pass) against the pass's build. Compare builds with these
numbers; they are not Windows or Steam Deck figures.

| Screen (idle) | Page busy, % of a core (before → after) | NEXUS server CPU % | Server memory MB |
|---|---|---|---|
| Home | 0.12 → 0.11 | 0.0 → 0.0 | 18.7 → 19.1 |
| Home + controller | 0.55 → 0.58 | 0.25 → 0.0 | 18.7 → 19.2 |
| Library + controller | 0.77 → 0.65 | 0.0 → 0.0 | 18.7 → 19.2 |
| Settings + controller | 0.45 → 0.36 | 0.0 → 0.0 | 18.7 → 19.2 |
| Game in front | 0.08 → 0.08 | 0.37 → 0.37 | 20.3 → 20.0 |

After 30 rounds of navigation: DOM nodes 678 → 656, listeners 192 → 171, server 20.4 → 20.0 MB.
The differences are within run-to-run noise; the server uses about 0.4 MB more (cause not measured separately). Nothing in the pass
needed optimising; Steam Deck game performance (Ocarina of Time) is not measured (no Deck here).

## 0.8.0: startup, measured (17 Nov)

**On the user's PC (Windows, from `nexus.log`, before the change; not re-measured after):**

| Start (17 Nov) | core ready | window created | window shown | WebView2 ready | interface loaded |
|---|---|---|---|---|---|
| 13:30 (first after a new download) | 527 ms | 535 ms | ~1.26 s | +2.58 s | 4.16 s |
| 14:50 | | | | +518 ms | 1.15 s |
| 18:02 | 82 ms | 89 ms | 1.64 s | +927 ms | 3.14 s |
| 18:22 | 16 ms | 24 ms | 180 ms | +1.47 s | 1.85 s |
| 22:03 | 16 ms | 23 ms | 753 ms | +870 ms | 1.90 s |

With the startup animation on (the default) Home appears about 4.3 s after the interface loads.
The account synchronisation already ran in the background and did not delay any of these.
From 0.8.0 the log also records *home interactive*, *library available*, *account restored* and
*first background sync finished*, and how long showing the window and bringing it to the front
took (the 0.15–1.6 s between "window created" and "window shown" is not explained yet).

**Interface part, before and after** (`app/tools/perf/startup_timings.py`: Linux build, stand-in
engine, Chrome opened as soon as the server answers; median of 9 starts; ms from process start):

| | before | after |
|---|---|---|
| Server answers | 12 | 11–13 |
| Interface has its data | 76–80 | 70–84 |
| Game list available (animation off) | 183 | 79 |
| Home interactive (animation off) | 235 | 147 |
| Home interactive (animation on) | 4394 | 4407 (the animation) |
| Account restored | 1 | 1 |

Causes and changes: the 14 interface sounds were requested before the game list, and the browser
opens six connections to NEXUS at a time, so the game list waited behind them; without the
animation start-up still waited up to 0.6 s for the sounds and decoded the animation's artwork;
two requests were made only after the animation. Now the first `/api/state` (`?boot=1`) carries
the game list of the user picked automatically, sounds load in the background unless the
animation needs them, and the remaining requests are made at once.

## 0.8.0: Home layouts, idle cost (Linux, headless Chrome, stand-in engine, 17 Nov)

`tools/perf/idle_baseline.py`, 10 s of doing nothing on each screen, 6 games. It measures this
machine and headless Chrome, not WebView2 on Windows, so compare builds with it; do not quote
these as Windows numbers. The GPU cost of the blur cannot be measured headless: *Flat* panels
avoid it.

| Screen | Page main thread (% of a core) | Script ms/s | Layouts/s | JS heap | NEXUS server CPU / RSS |
|---|---|---|---|---|---|
| Home (Classic) | 0.13–0.19 | 0.57–0.67 | 0.0 | 2.5 MB | 0.0 % / 19 MB |
| Home Cards (picture behind, 3 widgets) | 0.23 | 0.63 | 0.1 | 2.1 MB | 0.0 % / 19 MB |
| Home Grid (glass, 4 widgets) | 0.18 | 0.64 | 0.1 | 2.2 MB | 0.0 % / 19 MB |
| Home Grid, flat | 0.14 | 0.56 | 0.0 | 2.4 MB | 0.0 % / 19 MB |
| Home with a controller connected | 0.65 | 3.84 | 0.2 | 2.4 MB | 0.1 % / 19 MB |
| Game in front | 0.09 | 0.57 | 0.0 | 2.1 MB | 0.6 % / 19 MB |

The layouts add no timers or polling. Their small difference is within run-to-run noise.

## 0.8.0: idle interface, measured (Linux, headless Chrome, stand-in engine)

Measured with `tools/perf/idle_baseline.py` on the development machine (Linux, headless Chrome
with Playwright, NEXUS with the stand-in engine, 10 s of doing nothing per screen). This is
**not** your Windows PC or WebView2; use it to compare builds, not as Windows figures. The
"before" build is 4b4daa7 (before this work), "after" is the 0.8.0 development build.

Second run, same script for both builds (10 s per screen):

| Screen | Page main thread (% of a core) | Style recalcs / s | Script ms / s | Server CPU % | Server RSS MB |
|---|---|---|---|---|---|
| Home, no controller | 0.31 → 0.19 | 1.0 → 0.0 | 0.77 → 0.70 | 0.0 → 0.0 | 19.2 → 19.2 |
| Home, controller connected | **4.47 → 0.70** | **60.0 → 0.5** | 7.19 → 4.26 | 0.0 → 0.0 | 19.2 → 19.2 |
| All Software, controller connected | **1.60 → 0.87** | **17.9 → 0.0** | 2.44 → 4.10 | 0.0 → 0.0 | 19.2 → 19.2 |
| Settings, controller connected | **1.83 → 0.50** | 0.0 → 0.0 | 5.97 → 3.34 | 0.0 → 0.0 | 19.3 → 19.2 |
| Home, controller removed | 0.45 → 0.34 | 1.1 → 0.7 | 0.77 → 0.69 | 0.0 → 0.0 | 19.3 → 19.2 |
| A game in front (stand-in engine) | 0.19 → 0.09 | 0.1 → 0.0 | 0.78 → 0.59 | 0.3 → 0.4 | 19.6 → 19.6 |

Run-to-run variance is large for small values: in the first run "Home, controller connected"
was 2.11 → 0.80 % with 59.9 → 1.5 recalculations a second. The consistent result is the
recalculation rate with a controller connected (about 60 a second, one per display frame,
before; about 0-2 after).

- NEXUS server (Go) while idle: 0.0-0.1 % CPU, 19-20 MB resident, both builds.
- Server ready after start: 8-15 ms warm (the first, cold start of the "before" run took 987 ms:
  disk cache); interface loaded with its games: 180-430 ms before, 200-250 ms after.
- **What changed:** with a controller connected the interface polled it on every display frame
  (requestAnimationFrame), which made the page produce a frame on every refresh even when
  nothing moved. It now polls every frame only while the controller is in use (input in the
  last 1.5 s) and 30 times a second otherwise (first press within ~33 ms).
- The performance bar's refresh timer no longer runs while no game is running (Windows only;
  not measurable here).
- The clock is written only when the minute changes (it caused the one recalculation a second
  on Home). While a game is in front, animations behind it are paused (the running light's
  pulse kept running there) and the 15-second system poll waits.
- Not measured yet: Windows/WebView2 idle CPU and GPU, memory after a long session, resource use
  while a game runs or prepares shaders. These need your PC.

## 0.8.0: after closing games, measured (Linux, stand-in engine)

What NEXUS itself keeps after a game closes, with the stand-in engine (17 Nov). The real engine's
own teardown (its threads, GPU memory, Lichii #1932 closing kernel objects at stop) runs in the
engine library and needs a Windows run with a game.

- Goroutines: 2 before, 2 after five launch/close cycles (`TestSessionCleanup`, in CI).
- NEXUS server memory (resident), 20 launch/close cycles: 13.3 MB idle before; 13.9 after the first
  close, 15.7 after 5, 16.6 after 10, 17.0 after 15 and still 17.0 after 20. It levels off (Go's
  allocator and NEXUS's caches settling), no growth per session after that.
- Leak check of the interface (`tools/perf/nav_soak.py`, 60 rounds of 8 screen changes): DOM nodes
  1,070 and event listeners 215 before and after; JS heap +0.19 MB.

## 0.8.0 (engine on Lichii build 177): changes, not measurements

None of these has a before/after measurement yet; they are listed so a measurement can be made
with the method below.
- **Texture-cache host-memory cap on Linux** (engine patch 0020). The cap Lichii applies on
  Windows (cache ≤ device use + commit room − 2 GiB, never under 3 GiB) now also works on Linux,
  where it reads `/proc/meminfo`. Expected effect: on a 16 GB shared-memory device a Switch 2
  game's cache collects before RAM and swap run out instead of the session being killed. Steam
  Deck and ROG Ally X are **not tested**; NEXUS has no Linux release.
- **Optimiser limits for Switch 2 games**: reactive flushing on, conservative video memory,
  resolution scale at most 1x, matching the configuration the engine is tested with. This
  favours stability and memory headroom over sharpness on large GPUs.
- **Engine changes inherited from build 177** (listed in `research/LICHII.md`): x86-64 code
  generation, GPU split and buffer-cache work, memory reuse, Windows commit-limit handling.

## Not changed (checked)

- **No per-frame work in the server.** It has three timers: the engine status (4/s, only while a game runs), the stand-in engine (tests only) and the event-stream keep-alive (every 20 s).
- **Animated wallpapers** already pause while a game runs, while NEXUS is in the background or minimised, and on screens where they are not visible (0.2.0).

## Benchmarking method (0.7.0)

Report a change only with numbers from this method:
1. Same PC, power plan and driver; NEXUS performance monitor on; game and scene fixed (OoT:
   Kokiri Forest standing still, then panning; Castle Town market; a Switch 1 game's first
   area).
2. Warm the shader cache once; then three 60-second runs before and three after the change.
3. Record average fps, 1 % low (from frame times), CPU %, GPU %, RAM and VRAM from the monitor.
4. Write the result in this file with the commit, hardware and settings.

## Handheld plan (Steam Deck, ROG Ally X)
- Steam Deck needs the Linux build first (engine host for Linux exists as `enginehost_dl.go`;
  packaging, Steam Input and SteamOS game mode are not done). No handheld has been measured.
- Candidates once measured: texture-cache ceiling and render-target collection (shared memory),
  resolution 0.75× with FSR, Mailbox or a 40 fps limit on 40 Hz displays, shader cache on
  internal storage.


# NEXUS recompiler (engine/nexus/jit), first version

**Setup.**
- Tool: `tools/jit_bench` (workloads in `tools/gen_jit_bench.py`, assembled by llvm-mc).
- Each workload runs to its end on the interpreter and on the JIT from the same state. The final
  states must match, or the timing is discarded.
- Each figure is the best of 3 runs, 2,000,000 loop iterations.
- Host: the 2-vCPU x86-64 Linux development container (AVX2). These are not Switch, Windows or
  Steam Deck numbers.
- Release build, clang.

| workload | interpreter (guest MIPS) | JIT (guest MIPS) | speed-up | guest instructions | blocks | translation time | interpreted fallbacks |
|---|---|---|---|---|---|---|---|
| integer ALU loop | 81.8 | 643.2 | 7.9x | 20,000,000 | 2 | 0.13 ms | 0% |
| memory loop (LDP/STR/LDR/STRB, post-index) | 64.7 | 206.9 | 3.2x | 18,015,626 | 5 | 0.13 ms | 0% |
| branchy (B.cond, TBZ, CBZ, BL/RET) | 87.6 | 298.4 | 3.4x | 22,000,000 | 9 | 0.11 ms | 0% |
| FP mixed (FADD/FMUL/FCVTZS + integer) | 50.0 | 68.8 | 1.4x | 14,000,000 | 2 | 0.08 ms | 42.9% |

**Code size and cache.**
- Code size: about 100–130 host bytes per guest instruction. Every IR value goes through a stack
  slot in this version.
- Translation rate: 15,000–80,000 blocks/s.
- Cache hit rate: above 99.99% in these loops.

**Why the gains are uneven.**
- **Memory-heavy code:** every access is a helper call.
- **FP code:** FP instructions are interpreted.
- Register allocation, inline memory fast paths and native FP are the next steps.

## Recompiler optimisation round 1 (same host and method)

**Changes, in order.**
1. Inline software TLB for guest loads and stores.
2. Linear-scan register allocation.
3. A direct-mapped block lookup cache.
4. Interpreter fallbacks that use the instruction decoded at translation time.
5. Native FP/SIMD register loads and stores (B/H/S/D, single and pair).

| workload | interpreter (guest MIPS) | JIT before (MIPS) | JIT now (MIPS) | speed-up now |
|---|---|---|---|---|
| integer ALU loop | 78.6 | 643.2 | 659.0 | 8.4x |
| memory loop | 66.4 | 206.9 | 538.8 | 8.1x |
| branchy | 84.9 | 298.4 | 355.9 | 4.2x |
| FP mixed | 51.1 | 68.8 | 91.9 | 1.8x |

**What remains.**
- **Per-block dispatch** (the prologue/epilogue and the return to `Run`) now limits the ALU and
  branchy loops. Block linking is the next step there.
- **FP arithmetic** still runs on the interpreter (from pre-decoded instructions).

## AArch32 recompiler (same host and method)

**Setup.** `jit_bench` now also runs A32 and T32 builds of the ALU, memory and branchy workloads
(`tools/gen_jit_bench.py`, assembled and linked by llvm-mc/ld.lld). Guest instructions per second
are compared with `cpu::A32Interpreter` (dev container, best of 3, 2,000,000 iterations).

| workload | interpreter (MIPS) | JIT (MIPS) | speed-up | fallbacks |
|---|---|---|---|---|
| A32 ALU | 67.0 | 541.2 | 8.1x | 0% |
| T32 ALU | 39.9 | 183.1 | 4.6x | 9.1% (IT) |
| A32 memory | 65.2 | 424.3 | 6.5x | 0% |
| T32 memory | 35.9 | 433.7 | 12.1x | 0% |
| A32 branchy | 64.4 | 168.7 | 2.6x | 8.6% (BX LR) |
| T32 branchy | 37.3 | 182.9 | 4.9x | 8.6% (BX LR) |

The A32 ALU and T32 ALU rows were measured after native UBFX/SBFX; the other four rows come from
the run before that change, which does not affect them.

**Translation cost.** 12k to 34k blocks per second; 87 to 178 host bytes per guest instruction.
T32 code is larger because each Thumb instruction reads PC-relative values as constants and
classification is per instruction.

**Remaining costs.**
- IT blocks and BX/BLX are interpreter fallbacks.
- The T32 interpreter is slower than the A32 one (the decode is longer), so T32 speed-ups look
  better than A32 ones for the same JIT code.

## Recompiler optimisation round 2: linked blocks, fused comparisons (22 Dec 2026)

**Setup.** `jit_bench`, the same method and x86-64 development container (2 vCPUs) as above. These are not Switch,
Windows or Steam Deck numbers, and small loops are the best case.

| workload | interpreter (guest MIPS) | JIT before (MIPS) | JIT now (MIPS) | speed-up now |
|---|---|---|---|---|
| integer ALU loop | 81.4 | 611 | 3145 | 38.6x |
| memory loop | 67.7 | 482 | 2111 | 31.2x |
| branchy | 87.7 | 314 | 2107 | 24.0x |
| FP mixed (43% interpreted) | 52.1 | 88 | 99 | 1.9x |
| A32 ALU | 65.3 | 538 | 2691 | 41.2x |
| A32 memory | 65.3 | 421 | 1045 | 16.0x |
| A32 branchy (BX LR interpreted) | 71.1 | 211 | 329 | 4.6x |

**Floating point and SIMD on the host's unit** (same day, same method): FP mixed went from 99 to **2549 MIPS** (50.3x the
interpreter), with no interpreted instruction left in it.

**A host thread per emulated core** (22 Dec 2026, the same two-processor machine, three runs each, whole process
time). Four threads that only compute (1.44 billion guest instructions): 791-853 ms in turns, 411-510 ms with threads.
Four threads that fight for one mutex 800,000 times: 1.0-1.3 s in turns, 12.4-13.4 s with threads; a hand-over between
two host threads costs about 12 microseconds each way there. Not measured on a machine with four processors or more.

**On a real ARM64 processor** (22 Dec 2026, commit `cc653ef`, GitHub's hosted ARM64 Linux runner, a shared virtual
machine; the job's annotations; one run): ALU 2494, memory 1451, branchy 1137, FP mixed 1779, A32 ALU 1430 guest MIPS.
This is a server processor: not a Switch, a handheld or a game.

**32-bit code without the interpreter** (23 Dec 2026, the two-processor test machine, which was about half as fast that day
as in the table above; before and after measured the same day): A32 branchy went from about 132 to **925 MIPS** and T32
branchy to **870** (15 to 18 times the interpreter), with no interpreted instruction left in them. The function calls and
returns, PUSH/POP and conditional instructions of 32-bit programs were interpreted before.

**32-bit floating point** (same day and machine): a function as compilers and vector libraries make them (saved registers,
scalar and vector arithmetic, a comparison, vector loads and stores) runs at **776 MIPS** as A32 and 843 as T32, 57 and 49 times the interpreter,
which ran all its floating point before.

**What remains:** these loops fit in the caches and translate once, which a game does not.

## Global memory in place (16 Dec 2026, NEXUS's own Vulkan renderer, measured)

- **Setup.** `test_vk_renderer` with `NEXUS_BENCH=1`, run three times. One compute launch of one
  thread whose program reads and writes guest memory at 70–81 MiB into an 80 MiB GPU mapping
  (plus a 1 MiB mapping after it). Each figure is the average of 20 launches.
- **Machine.** Lavapipe (software Vulkan, LLVM 20) on a 2-core Intel Xeon at 2.1 GHz (Linux
  container). These are not GPU-hardware numbers.

| Path | Time per launch |
|---|---|
| In place (`VK_EXT_external_memory_host`; the table cached between launches) | 0.15–0.18 ms |
| Copies of the whole mapping (devices without the extension; 80 MiB up and back) | 55.8–56.6 ms |

- **Comparison.** The copy path is how global memory worked before (then with at most 64 MiB
  copied from the pointer, which made accesses further on wrong), without the cap.
- **What it shows.** Copying costs time in proportion to the mapping size. In place, it costs
  nothing.
- **Not measured.** A discrete GPU reads imported host memory over PCIe, so shader accesses there
  are slower than to video memory. That trade-off has not been measured on hardware.

## Surface cache (16 Dec 2026, NEXUS's own Vulkan renderer, measured)

- **Setup.** `test_vk_renderer` with `NEXUS_BENCH=1`, three runs each.
  - Target: 1280x720 block-linear RGBA8 (blocks of 16 GOBs).
  - Draws: full-screen triangles.
  - Two measurements: 50 draws in one submission (time per draw), and 20 submissions of one
    draw each (time per submission).
- **Machine.** Lavapipe on a 2-core Intel Xeon at 2.1 GHz (Linux container). These are not
  GPU-hardware numbers.

| | Before (per-draw upload, read-back and write-back) | After (surface cache) |
|---|---|---|
| Per draw, 50 draws in one submission | 18.9–19.9 ms | 2.5–3.1 ms |
| Per submission of one draw | 19.1–26.7 ms | 8.4–9.5 ms |

- **Where the time went before** (temporary timers, one run; not committed), per draw:
  - 4.4–6.8 ms creating the images and filling the staging buffer, pixel by pixel;
  - 5.5–5.8 ms in the submission (upload, draw, read-back, wait);
  - 4.4–6.7 ms writing back pixel by pixel.
- **After.** Within a submission, a draw costs its own submission and wait. Each submission's
  end still writes the target back (a synchronisation point), now in 16-byte runs. A clean
  target whose guest bytes did not change is compared, not uploaded.
- **Still per operation:** one submission and wait per draw, and texture uploads. Batching draws
  into one submission is the next step.

## Batching (17 Dec 2026, NEXUS's own Vulkan renderer, measured)

- **Setup.** The surface benchmark above (`test_vk_renderer`, `NEXUS_BENCH=1`; 1280x720
  block-linear RGBA8, full-screen triangles), three runs each, in the same session on the same
  machine (lavapipe, 2-core Xeon at 2.1 GHz). For "before", the batch size was set to 1 in a
  temporary build, which submits and waits once per operation.

| | One submission per operation | Batched |
|---|---|---|
| Per draw, 50 draws in one submission | 2.17–2.29 ms | 1.98–2.16 ms |
| Per submission of one draw | 6.32–6.89 ms | 5.92–7.45 ms |

- **What it shows.** On lavapipe a draw's cost is the CPU rasterising 1280x720 pixels.
  Submission and waiting are a small part, so batching changes little (about 5%, within this
  machine's noise).
- **Not measured.** On GPU hardware, a submission and fence wait per draw costs more relative to
  the draw. That benefit is expected but not measured; nothing has run on hardware yet.
- These figures are lower than the surface-cache figures of 16 Dec 2026 for the same benchmark
  (2.5–3.1 ms). Machine load differs between sessions, which is why "before" was measured again
  here.

## Texture cache (22 Dec 2026, NEXUS's own Vulkan renderer, measured)

- **Setup.** `test_vk_renderer` with `NEXUS_BENCH=1`. A 1024x1024 pitch RGBA8 texture (4 MiB) is
  sampled into a 64x32 target; 20 submissions of one draw each, after a warm-up draw. Lavapipe on
  the 2-core Xeon VM; three runs in one session; cache on and off in the same run
  (`set_texture_cache`).

| | Without the texture cache | With it |
|---|---|---|
| Per draw (one per submission) | 4.41–4.93 ms | 0.98–1.29 ms |

- **What it shows.** Without the cache each draw creates an image, converts 4 MiB into staging
  and uploads it. With it, a draw reads and compares the 4 MiB and reuses the image.
- **Not measured.** GPU hardware, where the upload crosses PCIe and the saving is expected to be
  larger. Nothing has run on hardware yet.

## Render passes kept open, shared buffers (22 Dec 2026, NEXUS's own Vulkan renderer, measured)

`gpu_bench` (tests/gpu_bench.cpp): a 1280x720 frame with a depth target, small textured triangles that each
have their own vertices and texture, a full-screen pass that samples the first target, and the CPU's read of
the picture. Development container, 2 virtual CPUs, llvmpipe: a **software rasteriser**, so these are
processor costs of NEXUS and of llvmpipe, not graphics card figures. The pictures are identical.

| Draws in a frame | Before | After |
|---|---|---|
| 1 | 20.4 ms | 23.5 ms |
| 301 | 74.6 ms | 44.7 ms |
| 1001 | 192.4 ms | 90.2 ms |

(One run each of 10 frames; the 1-draw figures differ by less than the noise between runs of this container.)

## Render targets kept on the device (22 Dec 2026, NEXUS's own Vulkan renderer, measured)

The same `gpu_bench` frame, same container and llvmpipe (**software**, not a graphics card), 20 frames. The first
target is copied to its texture on the device and the depth target is never written back; only the picture that
the CPU reads is (1 write-back a frame instead of 3). Unchanged textures are no longer read and compared.

| Draws in a frame | Before these changes | Shared passes and buffers | Kept on the device | Method lookup by table, pushbuffer read ahead |
|---|---|---|---|---|
| 1 | 20.4 ms | 23.5 ms | 13.0 ms | 9.2 ms |
| 301 | 74.6 ms | 44.7 ms | 30.6 ms | 25.5 ms |
| 1001 | 192.4 ms | 90.2 ms | 58.3 ms | 49.9 ms |

At 1001 draws about three quarters of what is left is waiting for llvmpipe to rasterise (stack samples of the thread).
Runs of this container differ by up to about a third when something else is running.

## Copies into block-linear surfaces (23 Dec 2026, NEXUS's own engine, measured)

The copy engine (texture uploads) read and wrote a block-linear side one byte at a time. It now walks the surface in
the order of its memory (`gpu/surface_copy.h`). A small program, same container, two runs each:

| Copy | Before | After |
|---|---|---|
| 8 MiB, pitch to block-linear (DMA engine) | 119 / 94 ms | 12.4 / 10.8 ms |
| 1280x720, pitch to block-linear (2D engine, through guest memory) | 25.1 / 25.0 ms | 7.9 / 9.2 ms |

## Films (23 Dec 2026, NEXUS's own engine, measured)

ffmpeg's `mandelbrot` picture, 30 pictures, one thread of this container (Release, clang), two runs each:

| Work for one picture | Time |
|---|---|
| H.264 High, 1920x1080 at 8 Mbit/s: decoding | 21.5 / 21.1 ms |
| H.264 High, 1280x720 at 5 Mbit/s: decoding | 9.8 / 9.8 ms |
| VP9, 1280x720 at 4 Mbit/s: decoding | 6.8 / 7.5 ms |
| VIC, 1920x1080, the decoder's NV12 to RGB, with a colour matrix | 20-22 ms, then 9.1 / 9.2 ms with AVX2 |
| VIC, 1920x1080, NV12 to NV12 | 2.5 / 2.5 ms |

Decoding and conversion run on threads of their own, so what counts is the slower of the two. The times of 1080p films
at 60 pictures a second (16.7 ms) are not reached on this container; at 30 they are.

## A Switch 2 game on a real PC, production engine (24 Dec 2026, measured by the engine's own log)

The user's PC (RTX 4060 8 GB, driver 621.47, 16 GB RAM, Windows), NEXUS 0.9.14 with the **production** engine 0.8.0, Ocarina of Time
(0400486024DEC000), 120 FPS chosen for the game, resolution 1x. From `eden_log.txt`, 37,200 frames after the menus:

| | |
|---|---|
| Frames a second, mean | 35.4 |
| Means of 600 frames: lowest, median, highest | 19, 38, 50 |
| Freezes over 100 ms | 43 (the longest 6.2 s) |
| Waiting for the graphics card, mean of 600 frames | 0 to 0.2 ms: the processor side is the limit |
| Pipelines made while playing | 75; the driver took 0.36 s for the median one, 10.5 s for the slowest |
| Draws held back for them | 45.7 s in all |
| Guest memory resident | 7,089 MiB (the console has 12 GiB) |

This says nothing about the independent engine, which does not run Switch 2 games.

## Drawing while the next batch is made (24 Dec 2026, NEXUS's own engine, measured)

`gpu_bench 60 300 0` (301 draws a frame, nobody reads the picture), container with 2 processors, llvmpipe: a **software** device that shares those
two processors, so this shows little of what a graphics card would gain. The last picture is the same.

| Run | Each batch waited for (`NEXUS_VK_OVERLAP=0`) | Overlapped |
|---|---|---|
| 1 | 21.5 ms | 18.9 ms |
| 2 | 21.2 ms | 19.8 ms |
| 3 | 20.4 ms | 18.5 ms |

With the picture read by the processor in every frame: 30.0 and 28.0 ms before, 26.7 and 25.8 ms after.

## The performance log of a session (independent engine, since 24 Dec 2026)

`Engine/log/independent_performance_<title id>.txt`, one for each game since test 29 (the session before: `.old`). A line for every 10 seconds of play:

| Column | What |
|---|---|
| fps, 1%low, worst ms, >50ms | pictures shown; the rate of the slowest hundredth of the frames; the slowest; how many took over 50 ms |
| cpu % | processor time of NEXUS's process, 100 for each processor fully used |
| gpu ms/f | how long the graphics card worked for a frame (its own clock; 0: it has none). Near the frame time: the card is the limit |
| gpu wait % | how much of the time the renderer stood still for the graphics card. High: the card is the limit. Near 0: the processor is |
| draws/frame, programs, pipelines, shaders ms | draws; shader programs translated and pipelines made while playing, and the time that took from the frames |
| RAM, VRAM MiB | of NEXUS's process (without the page's own processes); VRAM where the driver tells (VK_EXT_memory_budget) |
| game (of), driver, buffers, code | since test 21, MiB, parts of the RAM: the game's memory that is really in use (of what it has), what the graphics driver keeps of it, the renderer's own buffers, the recompiler's code. "game" is a look at one page in sixteen |
| at the end | since test 21: for which reads the renderer waited most, and after which program |

## Loading in the independent engine (24 Dec 2026)

`guest/load_test.c`: three threads read 48 MiB from RomFS in pieces of 3 MiB while a thread on each core sleeps 1 ms at a time. For this table the
data went through AES-CTR as a game's does. A virtual machine with 2 cores, other work running; three runs each. Not a game.

| Engine | All read after | Longest time a sleeping thread was away |
|---|---|---|
| before (`fde6508`) | 582 to 615 ms | 76 to 114 ms |
| reads outside of the kernel's lock | 581 to 630 ms | 2 to 11 ms |
| AES instructions | 45 to 111 ms | 15 to 32 ms |
| both | 48 to 50 ms | 8 to 16 ms |

Decryption alone: 87 MiB/s before, 1,300 to 2,000 MiB/s now (one core).

## The renderer's processor time (24 Dec 2026)

`gpu_bench 6 600 0` under callgrind, instructions inside `VulkanRenderer::Draw` (3,606 draws, software Vulkan's own part included): 304 million before,
249 million now. The driver was asked for the properties of a format at every draw, for each vertex attribute and texture (12%), and the pixel
program's header was read again each time (8%). Largest parts left: descriptor sets (lavapipe's own allocation), memory allocation (about 15%),
the shader cache's key (4%).

**Programs of a real size.** The benchmark's programs have some hundred bytes, a game's have kilobytes, and the engine copied and hashed the whole
program at each draw, byte by byte, once or twice for each stage. `gpu_bench` can now fill its programs up (fourth argument, in KiB). One lookup in the
shader cache: 12 KiB 24.1 us before, 1.5 us with a hash of 32 bytes at a time, and next to nothing now that the hash is kept with the code (the code in guest
memory is still compared at each draw). `gpu_bench 40 600 0 12`: 63.9 to 64.9 ms a frame before, 38.9 to 49.9 ms now, on 2 cores with software Vulkan, which
draws most of that time itself.

## Memory of the independent engine (24 Dec 2026)

- **Allocations.** Every texture and render target had an allocation of its own. Drivers allow a limited number (`maxMemoryAllocationCount`, often 4096), so a game
  with thousands of textures would have failed with memory to spare. Images up to 16 MiB now share blocks of 64 MiB (`gpu/vk/image_memory.*`): 3,000 images in
  6 allocations (`test_vk_device`). When the card is full, an image goes to the computer's memory instead of stopping the game.
- **Limits.** Textures were kept up to 512 MiB and render targets up to 1 GiB on every card. Now both together may have what the driver says this process may use, less
  a tenth and less what is not images, 6 GiB at most; looked at twice a second, so they shrink when other programs need the card (`Device::ImageBudget`).
  A card that shares the computer's memory: 1.75 GiB.
- **RAM.** Each texture kept a copy of its bytes to see whether they had changed; 16 bytes stand for them now. 1 GiB of textures: 1 GiB of RAM less.
- **Long sessions** (the guest game, software Vulkan): 30 games started and ended in one process: 104 MiB after the first, 135 after the 20th, 136 after the 30th; threads
  and open files back to what they were each time. 240 s of play: 14,394 frames, 169 to 170 MiB. It draws no 3D: a real game says more.

**Streaming** (`gpu_bench N 50 0 0 16`: 16 new textures of changing sizes and places in every frame): 3,248, 16,048 and 48,048 textures in all; each time 769 kept, 88 MiB of
images in 2 allocations, 278 to 281 MiB of RAM at most.

**Translating a shader** (random programs, one core): 100 instructions 0.6 ms, 300 1.5 ms, 700 3.4 ms, 1,500 7.8 ms, once for each program that no earlier run left in the
cache. The check of the generated code was a fifth of it; it uses tables instead of trees now.

## Films, calls and system calls in the independent engine (24 Dec 2026)

**VP9** (decoded on the processor, one thread; films made with libvpx, 90 pictures each; milliseconds a picture, three runs, other work on the machine):

| Film | Before | Now (`video/pixels.h`: eight samples at a time) |
|---|---|---|
| 1280x720, 6 Mbit/s | 8.7 to 11.4 | 5.8 to 7.0 |
| 1920x1080, 10 Mbit/s | 17.1 to 24.3 | 11.7 to 14.2 |

Instructions for the 720p film: 7.32 thousand million before, 4.49 now. The output is libvpx's, bit for bit, for four films (two of them also with the ARM64 code, emulated) and the
five in `tests/data/video`.

**H.264** (as above, libx264, two B pictures in a row): 1280x720 11.3 to 12.7 ms before, 9.8 to 10.2 now; 1920x1080 24.6 to 25.7 before, 21.6 to 24.7 now; instructions for the 720p
film 9.2 thousand million before, 7.1 now. ffmpeg's output bit for bit for three films, also with the ARM64 code. What is left is mostly the arithmetic decoder, which goes bit by bit.

**Committing a save** (`test_save_commit`, 24 Dec 2026: 201 files, 50 MiB; the emulated system stands still meanwhile): only files that were touched are copied now, the others are
links to the same file. One file changed: 2 ms, everything (as every commit was before): 24 ms; the Windows program under Wine 58 and 260 ms. A commit with nothing changed does nothing.
Reads of 16 KiB and more from files (saves, SD card) go on beside the other threads, as those of the game's own data do. Not measured on a real Windows disk.

**The recompiler on what games do** (`jit_bench`, million guest instructions a second): calls that save registers 1,117, calls through tables 1,004, a lock taken and given
back with exclusives 434. **System calls** (`nexus_run --jit --core-threads`): a yield 0.55 to 0.63 us, signal and reset of an event 0.75 to 1.0, a service call on a domain object 1.2 to 1.9,
two threads waking each other 2.7 to 3.6 there and back on one core and 38 on two (2 host processors: the engine does not spin there).

**Buffers remembered by shaders** (25 Dec 2026, software Vulkan, 2 processors, a temporary test): 524,288 threads with 9 accesses each to global memory. With 400 buffers mapped 42.4 ms before,
11.8 now; with one 15.9 and 6.0. Not measured on a graphics card, where the table and the game's memory are farther away.

## Test build 21 on the user's PC (26 Dec 2026, RTX 4060, 12 threads; before the changes for build 22)

| | Final Fantasy Resonance | Ocarina of Time |
|---|---|---|
| Pictures a second | menus up to 21.7, world 4.7 to 5.0 | not comparable: all black |
| Graphics card, ms a picture | world 95 to 96 | 65 for one launch that writes 1920x1080, 91 for the draw that reads 2560x1440 |
| Waits a picture | 28 | |
| RAM, most | 5.0 GB | 9.2 GB |
| of it the game's own (of what it has) | 2,649 of 2,709 MiB | 7,335 of 11,903 MiB |
| of it kept by the graphics driver | 1,450 MiB | 5,902 MiB |

## Test build 22 on the user's PC (26 Dec 2026, the same computer; before the changes for build 23)

*Final Fantasy Resonance* in the world: 110 to 140 ms a picture, about 320 draws and 200 launches; the thread that feeds the card about 75 ms of processor time, the card 28 to 38 ms (used to 18 %), 28 % of the thread's time
waiting. RAM of NEXUS's process 5,416 MiB at most: the game 2,766, the driver 1,474, translated code 535, buffers 104. The 13.8 GB on the screen were the whole computer's.

**For build 23**, measured with a model of such a picture (`gpu_bench 6 300 0 8 0 100`, software Vulkan, 2 processors): instructions for the whole run 2,176 million before, 826 after (start included); 66.8 ms a picture before, 54
after, nearly all of it now the software graphics card's own. New in the log: what the engine did per picture, the 24 slowest pictures and what was done in each, and where the graphics thread's time went (Windows). **No number with a
game or a graphics card yet.**

**Waits:** about 8 times a picture the processor waited until the card had done **everything**, mostly to read a few bytes that a program had just made. Now it waits only for the batch that makes them, programs whose results it looks at
are sent off at once, and copies of such data are left to the card. The log has the milliseconds for each reason, and says whether it was a list of commands, a launch's description or a copy. Indirect draws still wait.

**AV1** (2 processors, 1920x1080, 8 bits): 14 to 15 ms a picture on one thread, 10 to 12 with helpers; ffmpeg's libdav1d about 5.5 on one thread.

## Test build 23 on the user's PC (26 Dec 2026, the same computer)

*Final Fantasy Resonance*: menu 25 to 26 pictures a second with stops (a picture 33.4 ms in the middle, which is the game's own pace), 6 to 7 waits each; world 7 to 9, 42 to 48 waits a picture, the card 30 to 36 ms. RAM 5,294 MiB at
most (driver 1,488 because of programs taken to write anywhere). *Ocarina of Time*: 16.8 ms in the middle, 119 pictures over 50 ms, the slowest 6.2 s; 1,023 MiB read, for which threads waited 38 s. RAM 5,011 MiB.
Changed for build 24, not measured with a game: see "What test build 23 showed". The zstd decoder unpacks about 540 MB/s here (reference library: 730).

(For build 21's table: the parts overlap, the driver keeps the game's own memory.) New in the log since build 22: "images in the card's memory: used, filled; guest memory for programs: parts asked for late". No numbers with build 22 yet.

### Changed for test build 25 (measured in the sandbox: 2 processors, a software renderer; no game, no graphics card)

| What | Before | After |
|---|---|---|
| Three cores writing and reading shared memory while pages are watched, 4 MiB, a round | 462 ns | 20 ns |
| ... 16 MiB | 373 ns | 24 ns |
| ... 64 MiB | 589 ns | 160 ns |
| AV1, 1920x1080, one thread, three films | 38 / 32 / 37 ms a picture | 26 / 21 / 26 ms |
| AV1, the same, four helpers on two processors | 24.6 / 23.5 / 24.4 ms | 14.7 / 12.7 / 14.6 ms |

For comparison on the same machine: ffmpeg with libdav1d takes about 11 ms a picture with one thread and 7 with two. NEXUS's own decoder is still about twice as slow. (AVX2: transforms eight numbers at a time, prediction and CDEF
sixteen samples; a picture is read by one thread and put together by others.)

What test build 26's log says (RTX 4060). *Final Fantasy Resonance*: 160 s, 1,846 pictures, 34.7 ms in the middle, 822 over 50 ms; world 10 pictures a second on average with the report's own stops in it (standing still 18, by the user's
eye); the graphics thread at work 57 to 63 percent, the cores 20 to 40 each; the card 19 to 21 ms. *Ocarina of Time*: 6 a second, 95 percent of the graphics thread in the film's stand-in. Changed for 27 and not measured on a card: see
"What test build 26 showed"; the card now gets the first part of a picture while the rest is still recorded, when it has nothing to do (`KeepBusy`).

What test build 27's log says (RTX 4060). *Final Fantasy Resonance*: 185 s, 2,159 pictures, 66.4 ms in the middle; world 9 to 10 pictures a second on average at about 1,240 draws and launches, the graphics thread busy for 62 to 69 %, the card for 25 ms a
picture. *Ocarina of Time*'s menu: 107 s, 2,174 pictures, 33.3 ms in the middle, 290 over 50 ms, nearly all of the long ones with a file that took 0.2 to 2 s.

What test build 28's log says (RTX 4060; the one of *Ocarina of Time* was overwritten). *Final Fantasy Resonance*: 141 s, 2,697 pictures, 33.4 ms in the middle, 186 over 50 ms, and 95 s, 1,408 pictures, 33.7 ms, 437 over 50 ms; it asks for two
refreshes a picture (30 a second); 30 at 145 draws, 17 to 20 at 454, 10.9 at 481 (the card 8 to 19 ms a picture, the graphics thread at work 58 to 68 %). RAM at most 5.1 and 5.4 GiB. *Ocarina of Time*'s film: 2,306 pictures decoded at 19.0 ms each, 2,269 late.

### What test build 29's logs say (RTX 4060)

*Final Fantasy Resonance*: 147 s, 1,979 pictures, 33.9 ms in the middle, 671 over 50 ms; world 14 to 20 pictures a second at 240 to 435 draws, 10 to 12 at 1,240 to 1,260 draws (the card 19 to 20 ms, the graphics thread at work 56 to 64 %); RAM at most
5,699 MiB. Of 5,130 looks at the graphics thread, 15.8 % were in a wait for the card because of a shared page; core 0 was in the kernel's mutex in 17 % and asleep in 35 %. *Ocarina of Time*: film 1,555 pictures at 16.9 ms each; the world's first picture 19.9 s, of
which tables of memory 7.9 s and pipelines 6.6 s; RAM at most 7.9 GB.

Changed for test build 30, measured in the sandbox only: 98,600 instructions a draw with 16 textures on the graphics thread before the last changes (`gpu_bench`, frames 4 to 9). What the changes are worth in a game is not known yet.

### What test build 35's logs say (RTX 4060)

*Ocarina of Time*, its 108 pictures with 600 draws and launches or more: 1,484 on average, 438 ms. The graphics thread: the stretch of the picture to 1920x1080 by the processor 28 %, textures made 19 % (12 in each picture, depths above all), drawing 21 %, launches 18 %, waits for the
card 59 ms, write-backs 36 ms (30 MiB), 64 MiB of buffers copied. The card itself was busy for 83 ms of each. *Final Fantasy Resonance*, 1,419 such pictures: 1,203 draws and launches, 62.7 ms (the median of all pictures is 49.8 ms, three refreshes of 60 a second); the graphics thread had nothing
to do for 13.1 ms and waited 5.2 ms. Its translated code came to 493 MiB, and then all of it was dropped. Ocarina of Time read 2,372 MiB in 166 s with 8.2 ms for each read of the disk.

Changed for test build 36, measured here only, never with a game: a draw with 16 textures needs **62,900 instructions** of the graphics thread (`gpu_bench`, frames 20 to 26; **106,800 before**) in one count and 69,700 in a later one; the difference is in this computer's C library (`malloc`), which NEXUS does not use for small objects on Windows. A launch: 31,000. A 1080p film's picture needs 7 % fewer
instructions (`p2`, 120 pictures: 12.94 to 12.00 thousand million); with one thread NEXUS's AV1 decoder takes 1.3 to 1.7 times as long as libdav1d on this computer (which has AVX-512, and libdav1d uses it), with several 1.2 to 1.5 times.

### What test build 34's logs say (RTX 4060)

*Ocarina of Time*: the menu 27 to 78 pictures a second, 100 at the loading screen; the world about 450 ms a picture of 1,184 draws: 104 ms of the graphics card (most of it copies), 337 textures read again (181 MiB), 41 waits (60 ms), 40 % of the graphics thread in `DecodeAstc`.
Film: 1,028 pictures at 6.7 ms, 495 left out, 1,021 late (the game handed the data over late: 1.4 pictures ahead). RAM 9,135 MiB at most, VRAM 5,244 MiB at most. *Final Fantasy Resonance*: 21.3 on average over 103 s; the 215 pictures with 600 draws or more: 64.2 ms each, 1,189 draws, 6.9 waits (5.5 ms);
the graphics thread without work for a fifth of them, the game's cores asleep for about 40 %. Graphics card 8 to 12 ms a picture.

Changed for test build 35, not measured with a game: see "What test build 34 showed". The log tells now how long the graphics thread had nothing to do in each slow picture.

### What test build 33's logs say (RTX 4060)

*Final Fantasy Resonance*: about 25 to 27 pictures a second in the world by the user's eye; a picture of 1,122 draws and launches took 75.7 ms, 34 us of the graphics thread each, which was at work only about half of the time; the game's own cores about 30 ms a picture.
1,540 waits for the card, 1,132 of them for the size of one launch. *Ocarina of Time*: 20 pipelines in 4.2 s; a picture of the world 1.8 to 5 s, with 30 to 79 tables of memory of about 60 ms each. The menu: 4,238 pictures, 4,620 waits for reports and 4,359 to write
what the card used. Its film: 2,019 pictures in 57 s, 1,983 late, 15.3 ms each. A read of the disk 11.7 ms.

Changed for test build 34 in number of waits, not in speed measured anywhere: see "What test build 33 showed". A draw with 16 textures needs 100,300 instructions of the graphics thread (`gpu_bench`; 100,700 before).

### What test build 32's logs say (RTX 4060)

*Final Fantasy Resonance*, its pictures with 600 draws and launches or more: 1,106 on average, 71.8 ms; the graphics thread idle for 20.6 % and waiting for the card for about 12 %; `Maxwell3D::Draw` 48 %, the driver about 10 %, the heap 6 %. Written back through the processor:
lists of commands 3,474 times (7.0 s), program code 11,122 times (4.2 s), a colour target 494 times (1.0 s). *Ocarina of Time*: 142 s, 2,910 pictures, 16.7 ms in the middle; the world's first picture 8.7 s (tables of memory 3.0 s, 518 MiB of textures); 43 pipelines took 40.0 s.
Its film: 11.7 ms a picture, 4.4 of them decoding; 1,087 of 1,094 came late with more than 20 frames waiting: the film goes by the game's pictures a second there, not by the decoder.

### Changed for test build 33 (measured in the sandbox: 2 processors, a software renderer; no game, no graphics card)

| What | Before | After |
|---|---|---|
| Time to build a program that follows 50, 100, 200 pointers (`NEXUS_TEST_BIG=n test_vk_ampere`) | 9.2, 25.0, 124.8 s | 0.39, 0.53, 1.36 s |
| Instructions of a draw with 16 textures on the graphics thread (`gpu_bench` under callgrind) | 127,000 | 100,700 |
| Translated code of a load, of an FADD | 121, 165 bytes | 93, 49 bytes |
| AV1, a 1080p picture of a film of 6 Mbit/s: instructions (callgrind) | 167 million | 119 million |
| ... time with one thread, the least of 7 runs: 6 Mbit/s, 10 Mbit/s, 37 Mbit/s | 15.9, 14.7, 22.4 ms | 12.7, 13.5, 17.5 ms |
| ... libdav1d (ffmpeg, one thread) in the same hour | | 7.8, 8.2, 11.7 ms |
| A small object made and dropped, the Windows build under Wine (`test_small_memory`; not Windows itself) | 52 ns | 6 ns |

NEXUS's AV1 decoder needs about 1.6 times the processor time of dav1d (which uses AVX-512 on that machine). What any of it is worth in a game is not known yet.

### Changed for test build 32 (measured in the sandbox: a software renderer; no game, no graphics card)

| What | Before | After |
|---|---|---|
| Floating point of a thread with FPCR.FZ set, a loop of 7 instructions | 23 million instructions a second | 1,677 million |
| Instructions of a draw with 16 textures on the graphics thread, 2 of 5 of them targets that are drawn to in each frame (`NEXUS_BENCH_SAMPLED=2 gpu_bench`) | 181,000 | 122,000 |
| ... without such textures | 131,700 | 120,300 |
| Waits for the card with 50 transfers of macros between draws (`test_vk_ampere` 2c) | 100 | under 10 |

(The number of 70,000 for build 31 was of `VulkanRenderer::Draw` alone; these are of all of `Maxwell3D::Draw`.) What any of it is worth in a game is not known yet.

### Changed for test build 31 (measured in the sandbox: a software renderer; no game, no graphics card)

| What | Before | After |
|---|---|---|
| Instructions of a draw with 16 textures on the graphics thread (`gpu_bench` under callgrind) | 88,900 | 70,000 |
| AV1, 1080p60 at 37 Mbit/s, one picture: the first (reading) thread | 11.2 ms | 9.1 ms |
| ... all threads together (libdav1d on the same machine: 8.1 ms) | 19.3 ms | 16.5 ms |

From build 30's logs (RTX 4060), *Final Fantasy Resonance*: about 42 us for each draw on the graphics thread at 1,250 draws; 30 pictures a second need 26 or less. *Ocarina of Time*'s film: 19.7 ms a picture.
What the changes are worth in a game is not known yet.

### Changed for test build 29 (measured in the sandbox: a software renderer; no game, no graphics card)

| What | Before | After |
|---|---|---|
| Waits for the card in 100 draws through a pointer in memory with a constant written between (`test_vk_ampere` 2b) | 101 | under 10 |
| Instructions of a draw with 16 textures on the graphics thread (`gpu_bench 6 450 0 16 4 60 20` under callgrind, all of `Maxwell3D::Draw`) | 229,000 | 169,000 |
| ... of them reading guest memory | 400 million in the run | 163 million |
| Translations of 2,048 functions run by four cores (`test_cores`) | one for each core | one for all |

What any of it is worth in a game is not known yet. AV1 is where it was.

### Changed for test build 28 (measured in the sandbox; no game, no graphics card)

What a thread keeps for itself (`common/thread_block.h`), looked up in a Windows process whose first 80 slots are taken (Wine): 21.6 ns in builds 26 and 27, 0.7 ns now; with a free early slot 0.4 to 0.5 ns before and after.
Reads of 64 KiB here and there in a large file: less than 1.5 times the bytes asked for come from the disk (`test_fs`); in build 27 each could bring up to 7 MiB. What either is worth in a game is not known yet.

### Changed for test build 26 (measured in the sandbox: 2 processors, a software renderer; no game, no graphics card)

| What | Before | After |
|---|---|---|
| `gpu_bench 15 1200 0 4 0 60 400`: 1,200 draws, 400 signals a picture | 401 batches, 442 ms a picture | 110 batches, 325 ms |
| ... 300 draws, 100 signals | 101 batches, 162 ms | 30 batches, 157 ms |

AV1 is where it was (15 to 19 ms a picture with one thread, 8 to 9.5 ms for ffmpeg with libdav1d in the same hour): six factors instead of eight in the prediction gained about 1 percent.

What test build 25's log says (RTX 4060). *Final Fantasy Resonance*: 109 s, 1,727 pictures, 33.6 ms in the middle, 463 over 50 ms; world 6.9 to 12.2 pictures a second with 1,217 to 1,272 draws a picture, the card at work for 21 to 26 ms of
each, 13 to 54 waits; 5,304 MiB at most (game 2,813, driver 1,390, code 356). Half of the card's time went to copies and clears. *Ocarina of Time*: 44 pictures a second, 6.9 GB at most.

What test build 24's log of *Final Fantasy Resonance* named (97 s, 1,332 frames): a depth target back through the processor 368 times (8.7 s), images for the game's code 2,682 times (3.3 s), lists of commands 1,439 times (1.5 s). The first two are
changed; the third is not. The report now also says which programs the card's own time goes to.
