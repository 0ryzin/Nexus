# NEXUS 0.9.11 research notes: PC ports, XeSS, frame generation, 3D Mii

These are findings, designs and decisions, written down so the next step is clear. Each section ends with
what was **implemented**, what is **a design only** and what is **deferred**. Nothing here was run on a GPU
or with a real game by the author (the build sandbox has neither); anything that needs that is marked.

## 1. PC ports and what transfers to an emulator

Sources read (web, December 2026): Zelda 64: Recompiled (Majora's Mask static recompilation, N64: Recompiled
tool), Ship of Harkinian (Ocarina of Time decompilation port), NX2navi (a static recompilation of the Switch 2
Ocarina of Time as a native Windows/Vulkan program, reported at up to 240 FPS with DLSS/FSR 3.1/HDR), the Cemu
Wii U emulator guides and changelogs for Breath of the Wild, and Ryujinx/Yuzu reports for Breath of the Wild and
Tears of the Kingdom.
**"Longshot" could not be found as a named project** in these sources; the Ocarina of Time ports above are what
was studied. The 90–105 FPS on a GTX 1080 figure was not found in a source and is not used anywhere.

**The main difference.** A recompiled/decompiled port turns the game's own code into native PC code and replaces
the console's graphics library with a PC renderer, so it has no CPU emulation, no GPU command translation and
no shader translation: the game's draw calls are drawn directly. An emulator must run the console CPU (JIT),
emulate the console GPU's command stream and translate its shaders at run time. Native-port FPS figures are
therefore not a target an emulator reaches; the achievable lever is the *overhead* of those three layers and
how well frames are paced.

**What the emulator guides and changelogs say works** (and what NEXUS already does / adds):

| Technique | Evidence | NEXUS 0.9.11 |
|---|---|---|
| Vulkan with asynchronous shader compilation (pop-in instead of a stall) | Cemu guide | Already in (`adv.async_shaders`) |
| Disk shader cache + driver pipeline cache reuse between runs | Cemu, Ryujinx | Already in; 0.9.9–0.9.10 made the cache folder and reuse visible |
| Multi-core CPU emulation | Cemu "triple core", Yuzu | Already in (`adv.multicore`) |
| Smaller GPU command buffers and a "fast flush" for games with heavy GPU synchronisation (up to 11 % in Ryujinx for BotW) | Ryujinx report | Engine-internal change; **not done** (needs the engine's Vulkan backend work and GPU measurements) |
| Resolution scaling + FSR instead of native high resolution | Yuzu/Ryujinx guides | Already in (scale, FSR 1/3, 720p–4K mapping) |
| Presenting on its own thread to even out frame delivery | Present-thread option in the engine | **Added 0.9.11** as a real setting: *Present frames on a separate thread* (`Renderer/async_presentation`, Vulkan only, default off) |
| Hardware tiers (GTX 1080 / RTX 4060 / RTX 4080) | – | `optimize.go` already plans Performance / Balanced / Quality / High / Ultra by GPU tier |

**Honest limits.** The extra setting is a real engine option (`vk_present_manager.cpp` reads it) but its effect
on frame-time variance has **not been measured** by the author: that needs a PC with a game running. The
performance monitor records average FPS, frame times, CPU, GPU and memory so you can compare with the setting
on and off. No FPS gain is claimed.

## 2. Intel XeSS

Facts (Intel's XeSS 2 SDK on GitHub, Intel's developer guide, press coverage):

- XeSS Super Resolution works on Intel Arc and, through a DP4a path, on other GPUs that support Shader Model 6.4
  (a GTX 1080 supports DP4a; Intel recommends hardware DP4a). The SDK has a Vulkan 1.1 interface for XeSS-SR.
- The SDK is distributed as **closed-source binaries** (`libxess.dll`) with a licence that grants no rights to
  modify; the 3.0 SDK was reported as Windows binaries only. XeSS frame generation and XeLL are DirectX 12
  only. So: **no Linux XeSS, and no XeSS frame generation in a Vulkan renderer.**
- XeSS-SR is a *temporal* upscaler: every frame it needs the game's **motion vectors**, **depth**, and the
  camera **jitter** it applied. A Switch game does not provide those in a form the emulator can pass: the
  emulated GPU only sees the game's own draw calls. Without them XeSS-SR cannot work as designed, which is why
  engine-level upscalers for emulators are spatial (FSR 1) or driver-level.

**Decision: deferred, not faked.** NEXUS 0.9.11 adds no XeSS setting, because a toggle that cannot produce XeSS
output would be a setting with no effect. What would be needed: (1) a licence review of redistributing
`libxess.dll` (NEXUS would load the user's own copy, like Lossless.dll, rather than bundle it), (2) a decision
how to obtain usable motion vectors from emulated games (per-game heuristics or a purely spatial use of the
network, which Intel does not document as supported), (3) engine renderer work and a GPU to measure on.
Existing upscaling (FSR 1, FSR 3 filter, and the engine's DLSS/FSR 4 replacement options) is unchanged.

## 3. Frame generation

**Lichii's built-in frame generation (removed from NEXUS's interface).** NEXUS offered three methods:
"Lichii Optical Flow" (engine type `fsr3`), Lossless Scaling (the user's own `Lossless.dll`, type `lsfg`) and
NVIDIA Smooth Motion (driver level, `nvsm`). You reported the first did not work as intended. In 0.9.11:

- the option is removed from the settings and from the list of methods this PC can use;
- a saved setting that still points at it (or at no method) is switched off at launch and a line is written to
  the log; Lossless Scaling and Smooth Motion keep working;
- the engine's own code is **not deleted**: `video_core/frame_gen` also hosts the Lossless loader, other
  engine features read the same settings, and the cause of the fault was not found without running a game.
  Removing it from the engine is a separate, riskier change.

**DLSS Frame Generation.** Distinct from DLSS Super Resolution. It is accessed through NVIDIA's Streamline SDK
(DLSS-G), which needs RTX 40/50 hardware, the game to supply motion vectors, depth and HUD-less colour, and it
hooks the swap chain; NVIDIA's documentation lists DirectX 12 as required, with Vulkan listed as partial/"coming".
It has no source release. Direct integration in an emulator is therefore **not available**. The driver-level
alternative, **NVIDIA Smooth Motion**, now works with Vulkan x64 applications on RTX 50 (RTX 40 announced for
later), which is why NEXUS keeps it as a method.

**Intel XeSS-FG** needs XeLL and DirectX 12 and XMX hardware: not applicable to the Vulkan renderer.

**A NEXUS-owned generator: viable as a prototype, not built in this update.** Design:
1. Capture the presented frame N and N-1 (the renderer's final colour image, before the HUD cannot be separated).
2. Estimate motion on the GPU (block matching or Lucas–Kanade optical flow, compute shader) at half resolution.
3. Warp both frames to the midpoint with occlusion handling, blend, and fall back to the real frame where the
   flow confidence is low (fast motion, text, scene cuts).
4. Present real frame N-1 late, interpolated frame at the midpoint, so the cost is one frame of added latency.
5. Pace output with the presentation thread; never advance the game clock.
What it needs: engine Vulkan changes (a compute pass + a present hook), a GPU and a capture setup to look at
artefacts, and latency measurement (e.g. a photodiode or high-speed camera; the performance monitor's FPS cannot
measure it). A learned model is not planned: it would need training data (captured game frame triples), GPU
training hours and a licence for the data, none of which exist. **Nothing of this is implemented**; the UI says
a NEXUS-owned method is in development rather than offering a control.

## 4. 3D Mii

What exists: NEXUS reads and writes the Switch Mii database (CoreData/StoreData, with the engine's CRCs and
range checks), keeps a collection per user, and offers a basic 2D editor with NEXUS's own simplified drawing
plus access to the firmware Mii Maker applet (not a NEXUS feature, and labelled so).

A real 3D viewer needs the *shape and texture resources* the console ships in its firmware (the Mii resource
archive: face, hair, nose, mouth, glasses, body shapes and textures). Those are Nintendo's copyrighted assets:
NEXUS must not bundle them. Possible routes:
- **Local firmware read** (the user's own firmware, parsed at run time, never copied into a package): requires
  reverse-engineering the resource container and shape format, writing a renderer for it (WebGL), and tests
  against real firmware. The author has no firmware in the build sandbox, so none of this could be verified;
- **Original assets**: an independently created compatible character set (our own heads, hair, features) driven
  by the same CoreData fields. Needs artwork and a model-building effort; legally cleanest, but it would not look
  like Nintendo's Miis.

**Decision: deferred.** 0.9.11 does not add a 3D viewer and does not describe any existing feature as one. The
firmware Mii Maker stays labelled as the firmware's own application.

## 5. Remote multiplayer: infrastructure and costs

See [MULTIPLAYER.md](MULTIPLAYER.md). Summary: LAN needs nothing. Direct internet play needs a forwarded UDP port
on the host's router or a VPN (free). A relay (the engine's `lichii-room` on a VPS) is the only option that
works behind carrier-grade NAT; a small VPS is a few dollars a month plus someone to keep it updated and
secured, and its operator can see the traffic's metadata. STUN is optional and only reveals the public address;
TURN (relaying through a third party) is not used.

## Sources

- https://github.com/intel/xess and https://www.intel.com/content/www/us/en/developer/articles/technical/xess-sr-developer-guide.html
- https://www.tomshardware.com/pc-components/gpus/intel-finally-releases-the-xess-2-0-sdk-for-developers-technology-still-gated-by-closed-source-barriers
- https://www.tomshardware.com/pc-components/gpu-drivers/intel-shares-xess-3-0-sdk-for-game-devs-with-3x-and-4x-mfg-modes-but-it-still-hasnt-followed-through-on-its-open-source-promise
- https://developer.nvidia.com/rtx/streamline/get-started and https://github.com/NVIDIAGameWorks/Streamline/blob/main/docs/ProgrammingGuideDLSS_G.md
- https://www.khronos.org/news/permalink/nvidia-adds-vulkan-support-to-smooth-motion-frame-generation-a-boost-for-many-games-and-emulators
- https://github.com/Mr-Wiseguy/Zelda64Recomp, https://www.tweaktown.com/news/114555/zelda-ocarina-of-time-switch-2-remake-now-runs-as-a-native-windows-game-at-up-to-240-fps/index.html
- https://cemu.cfw.guide/optimizing-cemu, https://wccftech.com/ryujinx-latest-performance-improvements-pokemon/
