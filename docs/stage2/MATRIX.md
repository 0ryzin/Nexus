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
| Sound | audren (DSP in software), audout, audin, opus; the Switch 2's streams | | recording | T H G |
| Input | players, keyboard, mouse, touch, motion, vibration, amiibo from the user's own files; the Switch 2's vibration | | | T H G |
| nvdrv, vi | nvmap, address spaces, channels, video decoding, layers; the Switch 2's channel groups and chip | | | T H G |
| `nx2:*` (the Switch 2's graphics system) | sessions, syncpoints, GPU memory, images, the display's frames | movies come out black | AV1, GameChat, camera | T |
| 3D, compute, copy: Maxwell classes | draws, tessellation, geometry shaders, compute, copies, queries | see `RENDERER.md` | | T H G |
| 3D, compute, copy: Ampere classes | draws, macros, compute launches, copies, semaphores | | mesh programs, tensor operations | T |
| Shaders, Maxwell | decoder, analysis, SPIR-V | a few instructions Lichii refuses too | | T Q H G |
| Shaders, Ampere | arithmetic, memory, textures, images, control flow | never seen a game's | tensor, ray and mesh instructions, 64-bit atomics | T |
| Films | VP9, H.264, VP8 | | AV1 through the Switch 2's system | T |
| Several processes, system applets as programs | several programs of one game | | the system's own applets | T |

## The user's two games (24 December 2026)

| | Final Fantasy Resonance | Ocarina of Time (Switch 2) |
|---|---|---|
| Stopped with (build 9) | 2162-0001 after 3.6 s | the first request of a Switch 2 game, `appletOE` 10 |
| Cause | an error number where there was none (`bsd:s` RegisterClient) | the console's graphics system and GPU were missing |
| Component | network sockets | am, `nx2:*`, driver, GPU classes, shader compiler |
| State | fixed, with a test; to be tried with build 10 | written and tested with programs of our own; to be tried with build 10 |
| General or special | general: every game that starts Nintendo's socket library | general: every Switch 2 game |
| Production engine | reaches the title | reaches the title |
