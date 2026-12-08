# NEXUS 0.9.12 research notes: the three recompilation projects, XeSS, frame-rate limits

Nothing here was measured on a GPU or with a game by the author: the build sandbox has neither.

## 1. The three projects, read from their source (December 2026)

Cloned and read (code and docs, not only READMEs); nothing copied into NEXUS.

| Project | What it is | Renderer |
|---|---|---|
| **Longshot** (madebyjordan/longshot, archived; now on git.magicbean.dev) | Fork of Hookshot: a static recompilation of the Switch 2 Ocarina of Time. Game code is lifted to C (`nx2/`), a host layer replaces Horizon (`host/`: threads, SVCs, memory, fs, hid, vi, NVN2) | Vulkan back end with Eden's shader recompiler (`gpu/vk`) |
| **Savage Wind Recomp** (revivedx/savagewindrecomp) | Static recompilation of Breath of the Wild 1.9.0 to x86-64 (Windows/Linux), built from LAS Recomp | NVN translated to Vulkan in its runtime (`runtime/nvn/vulkan`) |
| **TotK Recomp** (valentderah/totk-pc-recomp) | Static recompilation of Tears of the Kingdom (1.1.0 / 1.2.1 / 1.4.3) | Maxwell command replay to Vulkan (`docs/maxwell.md`) |

**The architectural difference.** All three turn one game's code into native code and replace the
OS with a host layer; they know that one game (its threads, frame pacer, heaps, draw structure)
and can patch it at known addresses. NEXUS runs any game through CPU emulation (JIT), GPU command
emulation and shader translation, with no knowledge of the game. Techniques that depend on knowing
the game (Longshot's per-game frame-pacer hooks, Savage Wind's job-pool rescheduling at 1.9.0
addresses, TotK's per-object motion vectors from known draws) do not transfer as such.

**What does transfer, and what NEXUS did with it:**

1. **Measurement before change.** TotK's performance guide: a frame is held by the longest of the
   replay, the game threads, the GPU and present/pacing; a cut on a chain that is not the longest
   shows as "no change"; every change needs a switch and counterbalanced A B B A runs on a fixed
   scene, timed in game seconds, reported with spread; numbers from one run, one order or another
   build are rejected. Savage Wind measures fixed routes with average FPS, p99 frame time
   ("1% low" = 1000 / p99), hitches over 34 ms, per-thread CPU time and memory.
   **Implemented:** NEXUS's benchmark recorder (Settings › Performance monitor › Benchmark,
   `benchmark.go`) with exactly these numbers from the engine's per-frame present log, a warm-up,
   sustained runs only (60 s minimum), saved JSON + per-frame CSV, and A B B A guidance.
2. **More threads are not free.** Longshot (6-core 7600X: "the CPU saturates first; extra helper
   threads have lowered fps before") and Savage Wind (job pool and OS scheduling: within noise on
   6 cores, -2 % on 4 cores) both found extra threads compete with the game on 4–6 core CPUs.
   NEXUS's engine already runs shader workers at low priority and exposes a worker limit
   ("Background, reduced" shader compilation). No default was changed without a measurement.
3. **Frame pacing with a display queue model.** Longshot found that pacing every frame one
   interval after the previous present (a two-buffer model) snapped slow frames to 33/50/67 ms
   steps (stutter), while modelling the console's three-texture queue let a slow frame show as soon
   as it was ready. In an emulator the game's own buffer queue and the emulated vsync already play
   this role; changing the vsync model changes game speed in games tied to it, which the 0.9.12
   prompt rules out. **Not changed**; recorded as a candidate to test with the benchmark (a
   switch, A B B A) on a PC with a game.
4. **Shader stutter.** All three precompile or cache pipelines; "stutter the first time a place is
   seen" is normal until the cache is warm. NEXUS already prepares shaders before play and keeps
   per-game caches (docs/SHADERS.md).

## 2. Present frames on a separate thread

The option (`adv.async_present` → `Renderer/async_presentation`, Vulkan) was added in 0.9.11.
**It has not been measured**: that needs a PC, a game and the benchmark above. To measure: same
game, same scene, 2-minute runs, order off / on / on / off, compare 1% low, p99 and hitches per
minute; repeat on the Steam Deck. Its default stays off until such numbers exist.

## 3. Frame-rate limits

- **Switch 2 games:** `graphics.fps_limit` (engine `nx2_frame_rate_limit`, 30–240, presets 30, 60,
  90, 120 … 240) is the game's own VSync event rate: games with a real-time step keep their speed;
  others are limited by it. 240 is the engine's maximum ("uncapped" in practice).
- **Switch 1 games** run at their own rate (usually 30 or 60), paced by the emulated 60 Hz vsync.
  A cap below the game's rate would slow games that step per frame, and lifting the cap (speed
  limit off) speeds the game up; both are excluded by "do not accelerate game logic". A
  display-side cap (presenting fewer frames) would not reduce the work. **No Switch 1 frame cap
  was added.**

## 4. XeSS: a new route exists, not built

0.9.11 deferred XeSS because an emulator has no motion vectors or jitter. Savage Wind's
`docs/motion-vectors-spike.md` and `docs/XESS.md` show a route that does not need knowledge of the
game: match each draw of a frame with the same draw of the previous frame by a key (shader code
addresses, vertex/index buffer addresses, counts), run a second copy of the vertex shader with the
previous frame's constant buffers to get each vertex's previous position, and write the
difference as the motion vector; jitter is added to the projection the upscaler sees. In an
emulator this would be a renderer change (vertex shader duplication in the shader recompiler,
draw matching in the rasterizer, a velocity target, a jittered viewport, and depth), plus Intel's
`libxess.dll` loaded from the user's copy (Windows only; its licence allows no redistribution
assumption here). It is a large engine project with game-specific failure modes (draws that
change between frames), and it cannot be verified without GPUs and games. **No XeSS option is
shown**; this is the route to evaluate next if XeSS is still wanted.

## 5. 3D Mii (removed again in 0.9.13: NEXUS has no Mii Maker of its own)

**Implemented:** NEXUS draws Miis in 3D from their Switch Mii fields with its own models
(`web/mii3d.js`), in the Mii editor and in "View in 3D". It reads, edits and saves the same
CoreData the games use (unchanged since 0.9.9), so games still draw their real Mii from it.
**Not done:** rendering with Nintendo's own Mii models and textures from the user's firmware.
That needs decrypting the firmware's Mii resource archive with the user's keys and parsing its
shape and texture formats; it would have to run on the user's own PC, and the firmware and keys
the user attached to this session were not opened (they are confidential, and processing them in
a cloud workspace contradicts the user's own rule against sending them to external services).

## 6. Multiplayer

- Room nickname bug (0.9.11) and the "Could not connect" explanation (0.9.12: host unreachable vs
  game port blocked, from the host's echo) are covered by Go tests with the in-memory room and
  loopback sockets. **LAN with two real devices and internet play remain unverified.**
- Internet play needs a forwarded UDP port (24872 by default) on the host's router, or a VPN
  (free); behind carrier-grade NAT only a relay works (a small VPS: a few dollars a month, plus
  upkeep; its operator sees traffic metadata). No relay, STUN or TURN service was added.
