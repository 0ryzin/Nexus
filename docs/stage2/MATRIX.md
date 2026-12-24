# What the independent engine has, against the production engine

Kept up to date as parts are added. "Verified" says by what: **T** automated tests, **Q** compared with an independent
implementation (QEMU, LLVM), **H** open-source homebrew on CI, **G** a commercial game on the user's PC. No mark: nothing yet.
The production engine (Lichii) has every row. Its source is read for facts, never copied.

| Area | Implemented | Partial | Missing | Verified |
|---|---|---|---|---|
| Processor, first Switch | A64, A32, T32, SIMD, crypto; interpreter and recompiler | | | T Q H G |
| Processor, Switch 2 | atomics, pointer authentication, LDAPR, SQRDMLAH, dot product, half precision | through the interpreter, so slower | | T Q |
| Kernel: memory, threads, synchronisation, IPC | what games of the first Switch call | debug and device calls refuse with the console's error | | T H G |
| Kernel, Switch 2 | counter, memory sizes, svcGetInfo 29 to 33 | their meaning is inferred | | T |
| Program life (am, applets) | start, focus, messages, launch parameters, keyboard and error applets | library applets of the system are answered by NEXUS's own dialogs | Switch 2 commands (320, 321, 2000, 2400) | T H G |
| Files (fsp, saves, add-ons) | RomFS, saves, SD card, add-on content, updates | | | T H G |
| Accounts, time, settings, ns, pctl, nifm, friends | what games asked for so far | online functions answer "not connected" | | T H G |
| Sound | audren (DSP in software), audout, audin, opus | | the Switch 2 client | T H G |
| Input | players, keyboard, mouse, touch, motion, vibration, amiibo from the user's own files | | the Switch 2 additions | T H G |
| nvdrv, vi | nvmap, address spaces, channels, video decoding, layers | | `nvhost-tsg-gpu`, chip 0x17E | T H G |
| `nx2:*` (the Switch 2's graphics system) | | sessions, syncpoint events, display events, memory and image numbers | GPU memory, showing pictures, decoder | |
| 3D, compute, copy: Maxwell classes | draws, tessellation, geometry shaders, compute, copies, queries | see `RENDERER.md` | | T H G |
| 3D, compute, copy: Ampere classes | | | all | |
| Shaders, Maxwell | decoder, analysis, SPIR-V | a few instructions Lichii refuses too | | T Q H G |
| Shaders, Ampere | | | all | |
| Films | VP9, H.264, VP8 | | AV1 through the Switch 2's system | T |
| Several processes, system applets as programs | several programs of one game | | the system's own applets | T |

## The user's two games (24 December 2026)

| | Final Fantasy Resonance | Ocarina of Time (Switch 2) |
|---|---|---|
| Stops with | `svcBreak` reason 0: the game gives up; the break is its way to say so | a message: Switch 2 games do not run yet |
| Cause | `MapPhysicalMemory` refused memory that was there (build 8's report) | the console's graphics system and GPU are missing |
| Component | kernel: the program's memory counted against its system resource | am, `nx2:*`, GPU classes, shader compiler |
| State | fixed, with a test of its own; to be tried with the game in build 9 | `SWITCH2.md`: step 2 begun |
| General or special | general: games with a system resource, Unreal Engine 5's above all | general: every Switch 2 game |
| Production engine | reaches the title | reaches the title |
