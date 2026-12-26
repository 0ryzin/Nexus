# Switch 2 games in the independent engine

What a Nintendo Switch 2 game needs, how the production engine (Lichii) meets each need, and what the
independent engine has. Lichii's source was read for facts only (names, numbers, order of events); no code
is taken from it. Two sources of evidence are used and named: **log** is the production engine's own log of
Ocarina of Time (0400486024DEC000) reaching its title on the user's PC on 24 December 2026, and **source** is
Lichii build 316.

## Where it stands (keep this table honest)

| Level | State | Evidence |
|---|---|---|
| Original Switch games | supported in part; see `docs/COMPATIBILITY.md` | tests, and the games named there |
| Switch 2: format recognised | yes: packages, metadata, title; the app is told `system: switch2` | `test_content`, `guest_switch2` |
| Switch 2: executable loaded | yes: modules, metadata, 12 GiB memory arrangement | `guest_switch2` (a program of our own), Ocarina loads on the user's PC |
| Switch 2: processor | the instructions of the Cortex-A78C, checked against QEMU | `a64_v82_vs_qemu_*` |
| Switch 2: system | `nx2:*` (sessions, syncpoints, GPU memory, native memory and images, the display's frames), the driver for its channels, sound services; the movie decoder answers with black pictures | `guest_nx2`: a program of our own makes two queues, draws, copies and shows a frame |
| Switch 2: graphics | its GPU classes C797, C7C0, C7B5 and channel C56F, its macro processor and most of its shader instructions | `vk_ampere`, `shader_ampere`, `guest_nx2`; software Vulkan, programs of our own; **no game's shader has been seen** |
| Switch 2: a game runs | **no.** None has shown a picture on this engine | |

A Switch 2 game is started as one, and ends with a message that says such games do not run yet, what was
missing, and that the NEXUS Engine runs them. It is never run as a game of the first Switch, and NEXUS never
changes the engine by itself.

## Comparison

| Area | What the console and its games need | Lichii | Independent engine |
|---|---|---|---|
| Title | program numbers begin with 04; the first Switch's with 01 | reads the number and the layout of the metadata's ACID | the number (`Npdm::switch2`, `GameContent::switch2`) |
| Package | NSP, XCI, NUP as before; main.npdm has a longer ACID | parses the ACID in both layouts | uses ACI0, which is the same in both; the ACID is not needed |
| Modules | rtld, main, subsdk, sdk: NSO, as before | same loader | same loader |
| Processor | Cortex-A78C: Armv8.2, atomics (LSE), pointer authentication, half precision, dot product, SQRDMLAH, LDAPR | dynarmic, extended | interpreter and recompiler; the new ones go through the interpreter except branches and ordered loads and stores. Pointers are not signed: every check holds |
| Counter | CNTFRQ 31.25 MHz (log) | host clock at that rate | the kernel's 19.2 MHz count, shown at 31.25 MHz |
| Memory | 12 GiB; heaps over 8 GiB | 12 GiB arrangement, application pool 9809 MiB, heap region 16 GiB (source) | the same total and heap region |
| Kernel | svcGetInfo 29 to 33 (log: 29, 30, 31, 32, 33 are asked) | half the alias region, 0, 0, one page; their meaning is inferred from use | the same answers, for Switch 2 programs only |
| am | IApplicationProxy 40, IApplicationFunctions 320 and 321, ISelfController 2000 (hands out the graphics system) and 2400, graphics scale (log) | replies, partly placeholders | the same commands, for Switch 2 programs only |
| Graphics system | `nx2:gsv` (log: 4, 101, 111 native memory, 115, 202, 204, 305, 315, 423, 429 native image, 434, 497, 1402), `nx2:syncpt` (1, 21, 22), `nx2:gpu` (11, 12, 21, 22, 33, 41, 202, 203, 214, 216), `nx2:vi2` (1, 3, 5, 11, 31, 32, 51, 101, 111, 201, 251, 261, 301): a new way to make, map and show pictures beside nvdrv and vi | about 5800 lines | begun (`horizon/nx2.cpp`): a game gets as far as asking for the graphics chip's characteristics. **In work** |
| nvdrv | `/dev/nvhost-tsg-gpu`; chip 0x17E in the characteristics; an address space (flags 5) to 0xC100000000 with a page for syncpoints; engine information; the session needs no Initialize (log, source) | extended | the same (`horizon/nvdrv.cpp`) |
| GPU engines | 3D C797, compute C7C0, copy C7B5, channel C56F (log). Mostly Maxwell's methods, with new ones: programs by address, buffers by size, root tables, 64-bit report semaphores, launch descriptions of version 3 that schedule each other, macros of 96-bit instructions | translated to its Maxwell engines, with native parts | `gpu/engines.cpp`, `gpu/ampere_compute.inc`, `gpu/mme_turing.h`, `gpu/command_processor.cpp` |
| Shaders | Ampere's instruction set: 128-bit instructions, uniform registers, bindless handles, constant buffers by descriptor; unlike Maxwell's 64-bit ones | lowers them to Maxwell instructions | a reader and translator of its own into the engine's shader language (`gpu/shader/ampere_*.cpp`). Refused by name: tensor and ray instructions, 64-bit atomics, clamped levels |
| Sound | `aud:u`, `auddmg:u`, `audsmx:u` (log) | extended | the same (`horizon/nx2_audio.cpp`); nothing is recorded: silence |
| Input | mouse version, vibration in a mode (log, source) | extended | the same; commands nobody has published are acknowledged and named |
| Movies | AV1 through `nx2:gsv` 902 to 1002 (log) | dav1d on the processor | the service (`horizon/nx2_video.inc`) with NEXUS's own decoders for AV1, VP9 and H.264 (`video/movie.h`, `VIDEO.md`); VP8 and H.265 stay black and the report says so. Not yet seen with a game |
| DLSS | the console's DLSS library calls tensor operations in compute shaders (source) | cooperative matrices, or the host's DLSS | missing |

## Order of work

1. Processor, counter, memory, kernel queries, identification: **done 24 December 2026**.
2. am, `nx2:gsv`, `nx2:syncpt`, `nx2:gpu`, `nx2:vi2` and the device nodes, up to the first submitted command list. Each
   command is implemented or stops the game with its name; nothing answers "success" for work that was not done.
3. Engines C797, C7C0 and C7B5: clears and copies first (a guest program of our own as the test), then draws.
4. The shader instruction set, tested as Maxwell's was: decoder against NVIDIA's own disassembly where that is available,
   results against software.
5. Sound, input and movies.
6. Speed: recompile the atomics (each is a call into the interpreter now).

A game runs only when every step from 2 to 4 is there, so there will be no picture before that.

## Tests

- `tools/a64_qemu_check.py` (`a64_v82_vs_qemu_interp`, `_jit`): 6000 random programs of 138 kinds each, all registers, flags,
  vectors and memory compared with QEMU's `max` processor. One instruction form is left out because QEMU's own result breaks the
  architecture's rule (FCVTZS Hd, Hn, #fbits, bits 16 to 31).
- `guest/switch2_test.c` (`guest_switch2*`): a program for the Switch 2 on three cores. `guest_switch2_as_switch`: the same program
  numbered as one of the first Switch finds none of it, so games of that console see no difference.
- No commercial Switch 2 game has run on this engine; the log above is of the production engine.

## Shaders, macros and engines: where the knowledge is from

- Methods, launch descriptions and program headers: NVIDIA's `open-gpu-doc` (MIT; `gpu/third_party/open-gpu-doc`).
- Encodings of the shader instructions: Mesa's NAK (`sm70_encode.rs`, MIT), read as documentation. Encodings and meaning of the macro
  instructions: Mesa's `mme_tu104` (MIT).
- What the console and its driver do with them (root tables as constant buffers 24 to 31, semaphores in the second of two pages, launches that wait
  for each other, the inline-upload class on subchannel 2, methods cut by a call): Lichii's source and notes (GPL-3.0), as facts. No code was taken.
- Checked outside this tree: 200,000 random macro programs give the same methods in NEXUS's macro processor and in Mesa's simulator.

## What the first runs may still show

The programs that test this are ours, and written from the same documents as the engine. A game will ask for things that are not there; each one is
named in the report. For a Switch 2 game, a draw or launch that NEXUS cannot do is left out and named, instead of stopping the game.
