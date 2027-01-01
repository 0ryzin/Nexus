# How other Switch emulators get their speed, and what NEXUS does

Written 26 December 2026. Sources are what the projects say about themselves (progress reports, release notes, manuals) and
press reports; the links are at the end. **No code of theirs was read or used for what is listed here as done.** Ideas and
facts are free to use, code is not ours: everything in `engine/nexus` is written from hardware documentation, public
specifications and measurements.

| Idea | Where it is known from | What it gained them | What NEXUS does, in its own way | State |
|---|---|---|---|---|
| Keep the buffers of programs in the graphics card's memory | yuzu, buffer cache (rewritten January 2021 and April 2023) | "up to 87 %, 50 % on average" (their figures, April 2023) | Buffers with a known size share the "mirrors" that storage images already had: one owner for every byte, given back only when somebody looks (`SurfaceCache::Mirror`, `VulkanRenderer::ChooseBuffers`). Each program is **told** where its buffers are in a small record, so it does not search an address table (`SpirvResult::global_hints`) | done in test build 23 |
| Know which memory changed, without looking at it | Ryujinx, MemoryTracking; yuzu, memory tracker | not told | Pages are watched, with one number for each 64 of them, so a texture of 22 MiB is checked in some ninety steps instead of 5,600; mappings that change elsewhere do not count (`ChangedRanges`); coarse maps of what is newer on the card (`Footprint`) | done in test build 23 |
| Collect textures that are not used any more | yuzu, "Texture Reaper" (June 2021); Eden 0.2.0 | less video memory | The driver's own budget decides how much is kept, looked at twice a second | done earlier |
| Copies by the console's DMA engine on the card | yuzu, "Accelerate DMA" (February 2023) | no trips through system memory | Copies whose data is on the card stay there: the 2D engine's, textures', and since test build 23 plain bytes of the DMA engine (`VulkanRenderer::CopyBytes`), but only when the processor would have to wait otherwise | done in test build 23; copies into blocks still go through memory |
| Translated processor code kept on the disk | Ryujinx, PPTC (June 2020) | loading times down by up to 70 % (their figure) | nothing yet: each start translates again | open |
| Translated code shared by all cores | Ryujinx family | less memory | Each of the four cores has its own (535 MiB in all after two minutes of Final Fantasy Resonance); the space is smaller on computers with less memory since test build 23 | open, the largest saving of memory that is left |
| Guest memory mapped straight into the host's address space ("fastmem", "host mapped") | yuzu (June 2021), Ryujinx | "considerable" | A page table in software with a cache of pages in the generated code | open; the processor side is not what games wait for now |
| Pipelines made in the background, drawing without them until they are there | yuzu, Eden | fewer stops | Only for scenery that comes again in the next picture; what is drawn once always waits for its pipeline | done earlier |
| Films of the Switch 2 | Lichii: FFmpeg with libdav1d | | NEXUS's own AV1, VP9 and H.264 decoders (`video/`), written from the specifications | done in test build 23 |
| One game at a time | Fritchii (Ocarina of Time) | that game | Not done: a change must be right for the hardware, not for a title | |

Lichii's notes on the Switch 2's services stay the source for facts about interfaces (`LICHII.md`, `docs/stage2/`), with the
commit for each.

## What was compared for test build 24

- **Registers of the 3D engine:** every one that Lichii's Vulkan path uses is used here too. The mask of attributes that a geometry program lets through (0x1240) was the last that was missing; with it the pass-through programs.
- **Instructions of the Switch's shaders:** those that Lichii refuses (integer IMAD and IMUL, FCHK, SUATOM.CAS, some video instructions and more) are mostly translated here. What NEXUS still refuses is told by name in the report.
- **Compared by lists of names and numbers only;** nothing was copied. What such lists do not show: flags inside headers and descriptors, which is where this one hid.

## What was compared for test build 25

Eden's published list of fixes (its pull request builds, 28 Dec 2026) was read as a list of what games need; no code was opened. Of about ninety entries NEXUS had most already: the 32-bit compare-and-swap that *Final Fantasy Resonance* uses,
quads and strips, colours in BGRA vertices, ASTC and ETC2 by the specification, the new atomic instructions, device numbers used again, the console's counters. Missing here, and added:

- tessellation without a control program (`PassControlProgram`: one in the console's own machine language, with the levels of the registers),
- the second colour of two-colour blending when the program writes none (black, not what was there before),
- textures whose header names more levels than their size has,
- barriers with a number other than 0, and 64-bit additions without a result.

Not taken over: timing of memory writes (NEXUS follows the order itself), driver workarounds for Qualcomm and AMD (no such device to test on).
Ryubing's 1.4 list: indirect draws' buffers fetched before the pass begins; here their arguments still go through the processor (1,439 times in the last log), which is the next thing to change.

## What was compared for test build 26: which operating system the others run

None of them runs Nintendo's. Ryujinx (and Ryubing after it) and yuzu's family (Eden, Lichii, Fritchii) write the console's kernel and services anew and give games the answers they expect; oboromi does so for the Switch 2, without a game yet.
Real firmware is used for its data (fonts, the Mii library, certificates) and for system applets that a user starts. NEXUS does the same with xenOS, in its own code; the user's firmware gives it fonts and data.

- **Native execution** (Banana Native, nxnative; Android and Apple): the phone's processor speaks the console's language, so the game's code runs as it is, and only the system and the graphics are replaced. Not possible on a PC with an x86 processor;
  NEXUS's ARM64 build could do it later.
- **Translation before the start** (Suyu 0.0.4, NX2navi for this one game): the processor's part is translated once, the graphics as in an emulator. NEXUS translates while the game runs. In the two test games the graphics thread and the waits
  cost more than that; keeping translated code on the disk (as Ryujinx does) stays on the list.
- **Eden** sells the card's time as shorter than it is ("Fast GPU Time") so that games keep their resolution up. NEXUS's games ask for the real time; not taken over.

Taken as ideas for build 26, written from scratch: work for the card collected into larger parcels; shader translation on threads of its own.

## Mesh and task programs: facts for the next step

From NVIDIA's open-gpu-doc (clc797.h) and from Lichii's notes and comments (NX2_NOTES.md row 89; the comments of its emit_spirv_mesh.cpp and lower_to_maxwell.h). Nothing of its code is taken. In NEXUS since test build 30 (`SpirvStage::Task`, `Mesh`; `gpu/shader/spirv.cpp`, "task and mesh programs"; `test_vk_ampere` scene 1b): programs keep what they write as memory in what their threads share, and hand it on
  when all threads have ended. Not tried with a game.

- While SET_MESH_CONTROL (0x114C) is on, the task program is in the vertex slot and the mesh program in the second tessellation slot, number 3 (until test build 30 NEXUS looked in the first one, and drew nothing of any such pair; without a task program: the vertex slot); a geometry program of a header only gives the outputs of a primitive.
  A draw's vertex count is the number of task (or mesh) groups.
- SET_MESH_SHADER_A 0x1150: topology 3:0, most vertices 12:4, most primitives 22:13. SET_MESH_SHADER_B 0x1154: lines of shared memory 16:8, threads 25:20. SET_MESH_INIT_SHADER 0x1158: threads 5:0, lines of local buffer 20:12,
  lines handed to the mesh stage 30:22. A line is 128 bytes.
- ISBERD 0x123 and ISBEWR 0x127: address register 24, offset 40 (24 bits), ISBERD's destination 16, ISBEWR's data 32; bit 75: 32 bits, else 8; bits 76 to 77: 3 the attributes, 0 the map; 78 skewed; 79 the output's side. Addresses are plain bytes.
- Task: word 0 of its input is its group's number; it writes the number of mesh groups at byte 4 and its payload from byte 16. Mesh: word 0 is its number, the payload from byte 16. Vertices in groups of 32, a line for each output component in the
  order of the header's output map, then the primitives' groups in the same way (the geometry header's map); the map: the number of primitives at byte 3 (32 bits), then a byte for each corner from byte 4.
- A task program that ends all its threads never writes the count: it must begin as 0.

## What a real game showed (test build 22, Final Fantasy Resonance, RTX 4060)

The graphics card was used to a fifth, and the thread that feeds it took about 75 ms for a picture of 320 draws. A model of
such a picture (`gpu_bench 6 300 0 8 0 100`: 300 draws with 16 textures each, 120 targets, 100 launches) showed why; see
`docs/PERFORMANCE.md`.

## Sources

- yuzu: [buffer cache rewrite](https://yuzu-mirror.github.io/entry/yuzu-bcr), [June 2021](https://yuzu-mirror.github.io/entry/yuzu-progress-report-jun-2021),
  [February 2023](https://yuzu-mirror.github.io/entry/yuzu-progress-report-feb-2023), [the figures of April 2023](https://wccftech.com/lastest-yuzu-switch-emulator-builds-significantly-boost-performance/amp/)
- Ryujinx: [translation cache](https://wccftech.com/ryujinx-nintendo-switch-emulator-version-1-0-4709-loading-times-70/amp/), [memory modes](https://github.com/jcm93/Ryujinx); Ryubing continues it
- Eden: [0.2.0](https://retro-replay.com/eden-version-0-2-0/), [0.1.0](https://newreleases.io/project/github/eden-emulator/Releases/release/v0.1.0)
- Switch 2: [what runs at all](https://www.tweaktown.com/articles/11712/is-there-a-working-switch-2-emulator-for-pc-heres-what-you-can-play-right-now/index.html) (Lichii, Eglantine), [the older projects](https://tech-insider.org/?p=32349) (Pound, oboromi, Voland), [an overview](https://tecnobits.net/?p=98306) (Hokkaido, Fritchii)
- Systems and native execution: [Ryujinx's HLE](https://mintlify.com/yakushabb/mirror-ryujinx/architecture/hle), [oboromi's services](https://www.mintlify.com/0xNikilite/oboromi/architecture/services), [Banana Native in Hokkaido](https://www.androidauthority.com/switch-2-emulator-native-ports-banana-native-3736425/), [native execution](https://heldgames.com/guides/switch-games-native-apple-android), [Suyu's recompiler](https://heldgames.com/guides/suyu-recompiler-switch-x86), [NX2navi](https://www.tweaktown.com/rss/click/articles/11711/?c=reviews)
- Build 33's comparison: [Lichii build 228](https://github.com/zortos293/Lichii/releases/tag/build-228), [build 177](https://newreleases.io/project/github/zortos293/Lichii/release/build-177), [Fritchii v2](https://github.com/Frizti/Fritchii/releases/tag/frizti-v2), [tomk134's build](https://github.com/tomk134/lichii-custom), [Eden 0.2.0](https://github.com/ZuanCrisp/Eden-Emulator/releases/tag/v0.2.0)
- AV1: the AV1 Bitstream & Decoding Process Specification, Alliance for Open Media

## What was compared for test build 33 (30 Dec 2026; release notes and read-me files only, no code)

| Idea or fact | Where | In NEXUS |
|---|---|---|
| Waits for the card in reading back are what holds the game up in Kokiri Forest: reads that do not stop the graphics thread gave 28 to 33 pictures a second, macros that read memory on the back thread 8 % more | Lichii's releases | Draws whose counts the card makes are not read at all (`TakeFromCard`); copies stay on the card |
| The graphics thread in two is what the fast settings of Lichii and Fritchii stand on | Lichii build 228, Fritchii v2 | The driver's part is on a thread of its own (`gpu/vk/recorder.*`), which changes nothing about the order of memory. The larger split (state and macros; draws) is open |
| All pipelines rebuilt at each start cost ten minutes of slow play; building what is needed when it is needed is better, and a draw may be missing until then, but not a pass that happens once | tomk134's build of Lichii | The same rule since build 26. New: the quick and the good pipeline race, the first one is used |
| Compute programs that were translated anew in play froze the game for 2 to 3 s; the old one goes on until the new one is there | Lichii build 228 | NEXUS has one translation for each program and shape; open where a shape changes in play |
| Two of Ocarina of Time's compute programs hung NVIDIA's cards after minutes; choosing the buffer with a single select ended it. A compiler of Intel's never finished one until each access looked only at the buffers it can reach | Lichii build 228 | Each access through a pointer is two loads from a page table now, without a loop or a choice between buffers |
| A task program's count must begin as 0, or a leftover number starts far too many mesh groups | Lichii build 177 | So since build 30 |
| Memory of the card that spills into the computer's halves the speed for minutes | Lichii build 228 | The budget follows the driver's (`Device::ImageBudget`), looked at twice a second |
| Steady light needs reads of the card's results to wait for the work that writes them | tomk134's build of Lichii | So always |
| Eden dropped the optimiser for SPIR-V: it made shaders slower to build and nothing faster | Eden 0.2.0 | None is used |

Fritchii's own releases page could not be opened from here; what is said of it comes from its "v2" release found by a search, and from Lichii's notes.

## From Lichii's public notes, read again on 30 Dec 2026 (facts and results only; no code)

- One thread that parses commands, runs macros, sets state and records draws was the limit there as well (6.4 us a draw in their measurement). Split in two, with only semaphore acquires and macro reads waiting for the back: 1.46 times the
  draws in their A/B runs. NEXUS has the same limit in Final Fantasy Resonance (docs/PERFORMANCE.md); a split of its own design is the next large step.
- A texture keeps address 0 when the driver does not say that mappings can be modified (characteristics bit 34). NEXUS says so: the game calls nx2:gpu 212 in every log. So this is not why targets of Ocarina of Time have no memory.
- What a macro reads from memory (MME_DMA) was never memory that programs had written, in their measurement. In NEXUS each such read waited for all work; it only waits for work that writes there now.

## Facts used for test build 34 (31 Dec 2026; no code)

- A volume with a single level keeps the depth of its blocks as given; only volumes with levels have it made smaller for the later ones (a comment in Lichii's texture utilities, itself from yuzu).
- F2IP's bit 74 is `.NTZ`, and the conversion is the same with it (a comment in the tests of Lichii's lowering). ATOMS.POPC.INC (operation 0xF8C) adds one for each thread and returns nothing when its target is RZ (a comment in Lichii's lowering).
- Launches whose size is in memory: the order in which deko3d writes a launch descriptor's fields.
- A film's picture may be left out without harm when its `refresh_frame_flags` is 0 (the AV1 specification, 7.20).

## Facts used for test build 35 (1 Jan 2027; no code)

- BC7's modes 5 and 6, BC4 and BC5, and ASTC: the Khronos Data Format Specification. That a desktop card should get ASTC in a block format of its own rather than unpacked is what yuzu and its descendants offer as a setting; the programs here are NEXUS's own.
- Ocarina of Time's network reads the picture before tone mapping through an E5B9G9R9 header; the finished one is the B10G11R11 target of that size that was drawn last (docs/research/LICHII.md).
