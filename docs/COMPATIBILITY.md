# Game compatibility

NEXUS runs games with the NEXUS Engine = Lichii build 177 (since 0.8 development; build 160 before)
+ NEXUS's host patches. Game fixes in Lichii up to build 177 are therefore in NEXUS; differences in behaviour come from the
NEXUS host (window embedding, hidden start, input, save folder per user) or from settings.

## Switch 1 and Switch 2

| | Switch 1 | Switch 2 |
|---|---|---|
| Memory layout | 4 GB unless the user chooses more | the engine forces 12 GB for Switch 2 programs (`core.cpp`) |
| Clock | 19.2 MHz counter | 31.25 MHz counter (`Common::WallClock::Switch2CNTFRQ`) |
| GPU | Maxwell (NVN) | Ampere-class native macro engine ("native" draws, `native_turing`) |
| Services | standard | additional nx2 services (`nx2_gsv`, `nx2:vi2`) |
| Packages | NSP/XCI | NUP/NSP (NEXUS reads NUP since 0.3.0) |

A fix for one generation says nothing about the other. Test plan: `docs/PERFORMANCE.md` (benchmark
scenes) and the list below.

## The independent engine (engine/nexus)

Only what was seen on a user's computer. A start is not "works".

| Game | Version | NEXUS | System | Result |
|---|---|---|---|---|
| Final Fantasy Resonance (0100606026F12000) | 1.0.0 | 0.9.14 (`787bd0a`) | Windows, RTX 4060 | Stopped after 5 s, no picture: a cloned file system session. Fixed in source, **not tried again** |
| Final Fantasy Resonance (0100606026F12000) | 1.0.0 | 0.9.14 test 7 (`a1bed6a`) | Windows, RTX 4060 | Further (24 Dec, 17:31): loads its modules, opens its files, reads from them; 1.1 s after its start it ends itself (`SetTerminateResult`, `svcBreak`), before its first picture. The production engine shows its title screen. Cause not known yet; the report tells more since the next build. |
| Final Fantasy Resonance (0100606026F12000) | 1.0.0 | 0.9.14 test 8 (`74dcbda`) | Windows, RTX 4060 | The same place (24 Dec, 18:26), and the cause: `MapPhysicalMemory` refused 6 MiB, wrongly (docs/REGRESSION_HISTORY.md). Fixed after build 8; to be tried with build 9 |
| Final Fantasy Resonance (0100606026F12000) | 1.0.0 | 0.9.14 test 9 (`adf4f37`) | Windows, RTX 4060 | Further (24 Dec, 19:40): reads its data and starts its threads; ends itself after 3.6 s with 2162-0001, no picture yet. Cause found (sockets) and fixed after build 9 |
| Final Fantasy Resonance (0100606026F12000) | 1.0.0 | 0.9.14 test 9b (`a0ba5f0`) | Windows, RTX 4060 | Further (24 Dec, 20:56): runs 34 s, loads its data and opens the graphics driver; ends itself because `VSMS_MAPPING` was missing. No picture yet. Loading took about ten times as long as on the production engine. Fixed for build 10 |
| Final Fantasy Resonance (0100606026F12000) | 1.0.0 | 0.9.14 test 10 (`2580bde`) | Windows, RTX 4060 | Further (24 Dec, 21:35): opens the graphics driver 5.7 s after its start (34 s before) and creates its first memory pools; ends itself 0.09 s later, right after one pool was given back. No picture yet. Probable cause fixed for build 11 |
| Final Fantasy Resonance (0100606026F12000) | 1.0.0 | 0.9.14 test 11 (`4d58954`) | Windows, RTX 4060 | Further (24 Dec, 22:30): its memory pools and its window are made, it draws and queues its first picture; ends itself because the window's call 17 (GetBufferHistory) was missing. Whether that picture was seen is not known. Fixed for build 12 |
| Final Fantasy Resonance (0100606026F12000) | 1.0.0 | 0.9.14 test 12 (`9494f9d`) | Windows, RTX 4060 | **Launches and stays on a black screen** (24 Dec, 23:17): 70 pictures in 16 s, sound output open, 5 pipelines, nothing refused; then its main thread computes without end in the SDK (26 s, until the user closed it). Cause not known |
| Final Fantasy Resonance (0100606026F12000) | 1.0.0 | 0.9.14 test 13 (`4843d7a`) | Windows, RTX 4060 | The same (25 Dec, 00:07), and the cause: its main thread read the controller's motion sensor for ever, because NEXUS numbered the samples in a way that the newer SDKs take for "being written". Fixed for build 14 |
| Final Fantasy Resonance (0100606026F12000) | 1.0.0 | 0.9.14 test 14 (`2153392`) | Windows, RTX 4060 | Further (25 Dec): past the motion sensor; stopped by the graphics commands, where a command's data went on in the next entry of the list, with some shaders refused. Fixed for build 15 |
| Final Fantasy Resonance (0100606026F12000) | 1.0.0 | 0.9.14 test 15 (`667edd8`) | Windows, RTX 4060 | **Shows pictures and gets to its brightness page** (25 Dec, 12:41); the graphics card is lost after 53 s. Its shaders were still those saved by earlier builds. Fixed for build 16; about 28 pictures a second at best |
| Final Fantasy Resonance (0100606026F12000) | 1.0.0 | 0.9.14 test 16 (`1190c06`) | Windows, RTX 4060 | The same place (25 Dec, 14:07): pictures, brightness page, the user's save copied; the graphics card is lost after 41 s, when the next scene is drawn. All its shaders are translated. Probable cause changed for build 17 |
| Final Fantasy Resonance (0100606026F12000) | 1.0.0 | 0.9.14 test 17 (`2db0974`) | Windows, RTX 4060 | **Plays the start of its opening film** (25 Dec, 18:14), at the second start: one compute program, in which the graphics card was lost at the first, is left out. Ends itself a second into the film; fixed for build 18 |
| Final Fantasy Resonance (0100606026F12000) | 1.0.0 | 0.9.14 test 18 (`462bba5`) | Windows, RTX 4060 | **Reaches its main menu** (25 Dec, 19:20), 11 to 13 pictures a second, blue screens on the way; after "Continue" the graphics card is lost in a compute program. Causes found and changed for build 19 |
| Final Fantasy Resonance (0100606026F12000) | 1.0.0 | 0.9.14 test 19 (`3c2a2b0`) | Windows, RTX 4060 | **Loads the save and can be played, with map, interface and sound; the world is a plain blue** (25 Dec, 21:06). Slow: 9 to 11 pictures a second in the menu, about 4 in the world. Cause of the blue not known |
| Final Fantasy Resonance (0100606026F12000) | 1.0.0 | 0.9.14 test 20 (`b859c60`) | Windows, RTX 4060 | **In game, not playable** (25 Dec, 23:57): menus at 17 to 29 pictures a second, world at 5, all of it blue under the interface: its table of colours is wrong (docs/REGRESSION_HISTORY.md). Up to 5.2 GB of RAM. A likely cause is fixed in source, **not tried again** |
| FINAL FANTASY RESONANCE (0100606026F12000) | 1.0.0 | 0.9.14 test 21 (`0a921bf`) | Windows, RTX 4060 | Still blue (26 Dec): its table of colours comes out of the graphics card as one colour. World 4 to 5 pictures a second, 5.0 GB. A stand-in for the table is in source, **not tried** |
| Final Fantasy Resonance (0100606026F12000) | 1.0.0 | 0.9.14 test 22 (`62adda0`) | Windows, RTX 4060 | **The blue is gone and the world can be seen, in wildly wrong colours** (26 Dec, 16:21, the user's picture): 7 pictures a second in the world, 16 to 18 in the menu; 5.4 GB of RAM |
| Final Fantasy Resonance (0100606026F12000) | 1.0.0 | 0.9.14 test 23 (`cfd45fd`) | Windows, RTX 4060 | Logos and menu right, 30 pictures a second in the menu; the world is blue and at 8 to 9 (26 Dec, 22:40). Cause of the blue found and changed for build 24, **not tried** |
| Zelda: Ocarina of Time (0400486024DEC000) | v131072 | 0.9.14 test 24 | Windows, RTX 4060 | Menu music, black screen, no film, no menu, freezes of 17 to 31 s, then a crawl (29 Dec, 02:14). Causes of the film, the freezes and the crawl found; the menu's not |
| Final Fantasy Resonance (0100606026F12000) | 1.0.0 | 0.9.14 test 24 | Windows, RTX 4060 | Menu at 28 to 32 fps, world visible at 2 to 12 fps with wrong colours, shaders not loaded from the cache (29 Dec, 02:14). Probable cause of the colours found; not tried since |
| Final Fantasy Resonance (0100606026F12000) | 1.0.0 | 0.9.14 test 25 (`812c48e`) | Windows, RTX 4060 | Colours right; menu 29 to 30 pictures a second, world 2 to 18 with stops (29 Dec, 13:11); **ended when teleporting** (a damaged command list). Changes in source, **not tried** |
| Final Fantasy Resonance (0100606026F12000) | 1.0.0 | 0.9.14 test 26 (`3dd9409`) | Windows, RTX 4060 | Menu 30, world 18 standing still, battles 8 to 12 with stops (29 Dec, 15:40); no crash. Changes in source, **not tried** |
| Final Fantasy Resonance (0100606026F12000) | 1.0.0 | 0.9.14 test 27 (`b764fd1`) | Windows, RTX 4060 | Menu 25 to 30, world 14 to 16, battles 8 to 10 (29 Dec, 17:52). After teleporting the picture is black while the character moves: cause **not known**. Changes in source, **not tried** |
| Final Fantasy Resonance (0100606026F12000) | 1.0.0 | 0.9.14 test 28 (`07336b4`) | Windows, RTX 4060 | Menu a constant 30, world 8 to 22, **no longer black after teleporting**, but 6 to 12 there; long gaps before the menu (29 Dec, 20:08). No crash. Changes in source, **not tried** |
| Final Fantasy Resonance (0100606026F12000) | 1.0.0 | 0.9.14 test 29 (`4aabedf`) | Windows, RTX 4060 | Menu at 30, world 10 to 21 pictures a second, **battles 8 to 12**; slow transitions; the graphics card was lost when an area was left (29 Dec, 23:17). Changes in source, **not tried** |
| Final Fantasy Resonance (0100606026F12000) | 1.0.0 | 0.9.14 test 30 (`90d1db3`) | Windows, RTX 4060 | Menu at 30; world 25 to 30 standing, 16 to 30 moving; after teleporting 22 standing, 8 to 12 moving; **5 s without a picture before the menu and at each battle**, stutters around battles and at talks (30 Dec, 02:49). No crash. Changes in source, **not tried** |
| Final Fantasy Resonance (0100606026F12000) | 1.0.0 | 0.9.14 test 31 (`17b335e`) | Windows, RTX 4060 | Menu 30; dungeon 19 to 32; battles 14 to 16, 4 to 8 at hits; outside of the dungeon 6 to 14 with **green tiles while moving** (new in this build, 30 Dec, 06:33). No crash. Changes in source, **not tried** |
| Final Fantasy Resonance (0100606026F12000) | 1.0.0 | 0.9.14 test 32 (`b748144`) | Windows, RTX 4060 | Loads quickly; **the green tiles are gone**; walking 14 to 28 pictures a second, another area 23 to 30, battles 14, short drops to 2 at the menu, battles and teleports (30 Dec, 16:01). Changes in source, **not tried** |
| Final Fantasy Resonance (0100606026F12000) | 1.0.0 | 0.9.14 test 33 (`0b267e8`) | Windows, RTX 4060 | Menu 30; loading 10 to 15; world 25 to 27 pictures a second steadily; 2 to 8 for moments at a change of area; **magenta blocks where one stands still**, which go when one moves (new in this build, 30 Dec, 23:45). No crash. Changes in source, **not tried** |
| Final Fantasy Resonance (0100606026F12000) | 1.0.0 | 0.9.14 test 34 (`d043184`) | Windows, RTX 4060 | Magenta blocks gone; about 30 in most places, 12 to 21 in a heavy one; loading quicker; **bright dots at the screen's sides when moving, a purple effect near chests** (1 Jan 2027, 01:43). Changes in source, **not tried** |
| Final Fantasy Resonance (0100606026F12000) | 1.0.0 | 0.9.14 test 35 (`f96b281`) | Windows, RTX 4060 | World 25 to 31 pictures a second, battles 4 to 20, black for 5 to 10 s at the start; **a magenta light where one stands still in one area** (1 Jan 2027, 08:27). No crash. Changes in source, **not tried** |
| Zelda: Ocarina of Time (0400486024DEC000) | v131072 | 0.9.14 (`787bd0a`) | Windows, RTX 4060 | Cannot run: a Switch 2 game. The independent engine is for the original Switch |
| Zelda: Ocarina of Time (0400486024DEC000) | v131072 | 0.9.14 test 9 (`adf4f37`) | Windows, RTX 4060 | Starts as a Switch 2 game and stops at its first request to the system, no picture (24 Dec, 19:40). What follows it was written since; to be tried with build 10 |
| Zelda: Ocarina of Time (0400486024DEC000) | v131072 | 0.9.14 test 9b (`a0ba5f0`) | Windows, RTX 4060 | Past the system's first requests (24 Dec, 20:56); ends itself when a heap of 6.7 GiB is refused. No picture yet. Fixed for build 10 |
| Zelda: Ocarina of Time (0400486024DEC000) | v131072 | 0.9.14 test 10 (`2580bde`) | Windows, RTX 4060 | Gets its heap of 6.7 GiB (24 Dec, 21:34) and ends itself at once afterwards, without a call of the system in between. No picture yet. Cause not known |
| Zelda: Ocarina of Time (0400486024DEC000) | v131072 | 0.9.14 test 11 (`4d58954`) | Windows, RTX 4060 | The same place (24 Dec, 22:30), and the cause: no thread had its own handle in its local region, so no mutex of the SDK could be taken. Fixed for build 12 |
| Zelda: Ocarina of Time (0400486024DEC000) | v131072 | 0.9.14 test 12 (`9494f9d`) | Windows, RTX 4060 | Further (24 Dec, 23:17): reads its settings, starts the Switch 2's graphics system and driver; stopped because svc 0x80 (memory for the graphics chip) was not allowed. Fixed for build 13 |
| Zelda: Ocarina of Time (0400486024DEC000) | v131072 | 0.9.14 test 13 (`4843d7a`) | Windows, RTX 4060 | Further (25 Dec, 00:07): sets up its graphics memory and channels, submits its first work and waits for it; ended itself because the event for that wait could not be signalled. Fixed for build 14 |
| Zelda: Ocarina of Time (0400486024DEC000) | v131072 | 0.9.14 test 14 (`2153392`) | Windows, RTX 4060 | Further (25 Dec): its first work on the graphics chip is done; ended itself because the sound service did not know its revision (16). Fixed for build 15 |
| Zelda: Ocarina of Time (0400486024DEC000) | v131072 | 0.9.14 test 15 (`667edd8`) | Windows, RTX 4060 | Further (25 Dec, 12:40): starts its sound and loads its data for 9 s; ends itself at a question about the volume of a sound device. No picture yet. Fixed for build 16 |
| Zelda: Ocarina of Time (0400486024DEC000) | v131072 | 0.9.14 test 16 (`1190c06`) | Windows, RTX 4060 | Further (25 Dec, 14:06): reads the save and 250 MiB of its data; ends itself when storage it expects was not made. No picture yet. Fixed for build 17 |
| Zelda: Ocarina of Time (0400486024DEC000) | v131072 | 0.9.14 test 17 (`2db0974`) | Windows, RTX 4060 | **Loads to the end and hands over its first picture** (25 Dec, 18:13; nothing to see yet); stopped by a wait of the Switch 2's kernel. Fixed for build 18 |
| Zelda: Ocarina of Time (0400486024DEC000) | v131072 | 0.9.14 test 18 (`462bba5`) | Windows, RTX 4060 | **Its menu runs with music and sounds, on a black screen** (25 Dec, 19:18): the draws that use buffers were left out; out of graphics memory after 96 s. Fixed for build 19 |
| Zelda: Ocarina of Time (0400486024DEC000) | v131072 | 0.9.14 test 19 (`3c2a2b0`) | Windows, RTX 4060 | Draws 18 times a picture at 56 pictures a second, all black, no title music (25 Dec, 21:02); no memory error any more. The title film never began, and up to 356 MiB of memory were not given to shaders. Both changed for build 20 |
| Zelda: Ocarina of Time (0400486024DEC000) | v131072 | 0.9.14 test 20 (`b859c60`) | Windows, RTX 4060 | The title film runs, black (25 Dec); then the picture goes through a neural network that NEXUS does not run: black. Up to 5.7 GB of RAM. A stand-in is in source, **not tried** |
| Zelda: Ocarina of Time (0400486024DEC000) | v131072 | 0.9.14 test 21 (`0a921bf`) | Windows, RTX 4060 | Runs, sound, all black (26 Dec): every picture is exactly zero; reads its save; up to 9.2 GB of RAM. Probable cause (the display's brightness told as 0) changed in source, **not tried** |
| Zelda: Ocarina of Time (0400486024DEC000) | v131072 | 0.9.14 test 22 (`62adda0`) | Windows, RTX 4060 | Black screen, then NEXUS itself ended (26 Dec): a mistake in the shader translator. Fixed, and its films are decoded now |
| Zelda: Ocarina of Time (0400486024DEC000) | v131072 | 0.9.14 test 23 (`cfd45fd`) | Windows, RTX 4060 | Runs without a crash, music, black screen, stops of 130 to 400 ms and more (26 Dec, 22:39). The report shows the film being decoded with its right colours; it is lost in the network that enlarges it. Changed for build 24, **not tried** |
| Zelda: Ocarina of Time (0400486024DEC000) | v131072 | 0.9.14 test 25 (`812c48e`) | Windows, RTX 4060 | Runs, menu music, buttons work, black screen (29 Dec, 13:11). The film's stand-in refused its last pass; why the menu's draws leave nothing is not known. Changes in source, **not tried** |
| Zelda: Ocarina of Time (0400486024DEC000) | v131072 | 0.9.14 test 26 (`3dd9409`) | Windows, RTX 4060 | Black screen at 2 to 8 pictures a second (29 Dec, 15:32). Both causes found (index buffers without a size; the film stretched by the processor), changed in source, **not tried** |
| Zelda: Ocarina of Time (0400486024DEC000) | v131072 | 0.9.14 test 27 (`b764fd1`) | Windows, RTX 4060 | **The menu is there**, 30 to 36 pictures a second, without its film (29 Dec, 17:48). The first start hung; loading a save ended the game. All three causes found and changed in source, **not tried** |
| Zelda: Ocarina of Time (0400486024DEC000) | v131072 | 0.9.14 test 28 (`07336b4`) | Windows, RTX 4060 | Menu **with its film**, 30 to 40 pictures a second, music drops out at times; loading a save goes on to the world's first picture, which took 50 s: **not playable** (29 Dec, 20:08). Changes in source, **not tried** |
| Zelda: Ocarina of Time (0400486024DEC000) | v131072 | 0.9.14 test 29 (`4aabedf`) | Windows, RTX 4060 | Menu with its film, 33 to 60 pictures a second with short stops; **the world is reached** after 2 to 3 minutes, 19 pictures of it, then the game stops: it had been refused memory (29 Dec, 23:17). Changes in source, **not tried** |
| Zelda: Ocarina of Time (0400486024DEC000) | v131072 | 0.9.14 test 30 (`90d1db3`) | Windows, RTX 4060 | Menu with its film, 39 to 48 pictures a second, at times 4 to 12, sound glitches then; **loading a save froze the whole PC**, which had to be restarted (30 Dec, 02:49). Do not load a save with this build. Cause found and changed in source, **not tried** |
| Zelda: Ocarina of Time (0400486024DEC000) | v131072 | 0.9.14 test 31 (`17b335e`) | Windows, RTX 4060 | Menu 24 to 60 pictures a second; loading 70 s; 19 pictures of the world at 1 to 3 a second, then the game stops at an atomic access that NEXUS wrongly refused (30 Dec, 06:28). The PC is not affected any more. Changes in source, **not tried** |
| Zelda: Ocarina of Time (0400486024DEC000) | v131072 | 0.9.14 test 32 (`b748144`) | Windows, RTX 4060 | Menu 37 to 40 pictures a second; loading 50 to 60; **the stop of builds 29 to 31 is gone**, but after about 19 pictures of the world the screen stays black: the graphics thread waits for the driver to build programs (30 Dec, 16:01). Cause found and changed in source, **not tried** |
| Zelda: Ocarina of Time (0400486024DEC000) | v131072 | 0.9.14 test 33 (`0b267e8`) | Windows, RTX 4060 | Black for 5 to 10 s, then the menu at 40 to 60, its film and its sound stutter (6 a second at times); loading 52 to 60; **the world's sound is heard, but there is no picture**, 0 to 4 a second (30 Dec, 23:45). Changes in source, **not tried** |
| Zelda: Ocarina of Time (0400486024DEC000) | v131072 | 0.9.14 test 34 (`d043184`) | Windows, RTX 4060 | Up to 120 (mod in the file); menu about 50; **in the game the map and signs are seen, the world is black**, 2 to 6 a second (1 Jan 2027, 01:43). Changes in source, **not tried** |
| Zelda: Ocarina of Time (0400486024DEC000) | v131072 | 0.9.14 test 35 (`f96b281`) | Windows, RTX 4060 | Menu 13 to 130, 53 to 63 while its film plays, a faint box behind the logo; **the world is seen for the first time, as coloured contours**, with map and signs, 2 to 10 a second (1 Jan 2027, 08:27). Causes found and changed in source, **not tried** |

## Local multiplayer (0.9.8, engine patch 0050)

Players 1-8 are mapped to the controllers chosen in NEXUS (Controllers › Players), in order; one
controller per player. During a game NEXUS can change the players (`nexus_engine_set_controllers`)
and players NEXUS no longer assigns leave the game. When a game opens its controller applet (the
Switch's "connect controllers" screen, e.g. Mario Kart multiplayer), the engine records the
players it asks for and NEXUS offers that many slots; the engine's default applet then connects
the mapped players. **Untested with real games and controllers**: Mario Kart 8 Deluxe and Mario
Kart World are the intended checks (two pads, then a third added mid-game; Steam Deck controls
plus an Xbox controller).

## Keyboard and mouse (0.9.8, engine patch 0055)

The mouse camera is the right stick: mouse movement is turned into stick movement by the engine's
mouse driver, scaled by the sensitivity and decaying by the smoothing setting. Games that read the
right stick for the camera (most 3D games) turn with it; games that aim with gyro or have their
own camera rules turn at their own speeds, and some cap how fast the camera turns, so a fast
flick can feel slower than on a PC game. Touch: the free cursor sends touches, so games and menus
that take touch work with clicks. **Untested with real games** (intended checks: a 3D platformer
camera, a shooter with stick aim, a touch menu) and on Wayland (the capture uses SDL's relative
mouse mode; under XWayland it is expected to work, natively on Wayland it depends on the
compositor).

## Known issues

### The Legend of Zelda: Ocarina of Time (Switch 2 edition, 0400486024DEC000) - black screen after loading a save
- **17 Nov, 14:39 session:** the save loaded and the game ran for 8 minutes. Closing it then
  crashed inside the NVIDIA driver through OBS's capture hook (docs/CRASHES.md). Every start had
  rebuilt the shader precache: fixed in engine patch 0028 (docs/PERFORMANCE.md).
- **17 Nov report: NEXUS closes completely after "Load existing save"** (black screen, then no
  NEXUS, no message). Logs read, cause most likely Lichii #2041 (ported as patch 0025), not
  confirmed; crash reporting added so a repeat leaves a dump. Details and what was and was not
  tested: docs/CRASHES.md.
- **Exact report (13 Nov):** the title screen and save selection work; after a save is loaded the
  screen stays black, loading, and gameplay never starts.
- **Leads fixed by moving the engine to Lichii build 177 (not yet confirmed with the game):**
  - #1504: an update's ExeFS was applied over the NUP program, running one version's code against
    the NUP's own (other version's) data. NEXUS passes updates found in the game folders to the
    engine, so an OoT update next to the NUP triggers exactly this; code and data then disagree
    once gameplay data is read after the save loads.
    Checked in the build-177 source: the update lookup goes through the system's content
    provider union, which includes the slot NEXUS registers game-folder updates in
    (`nexus_engine.cpp`, FrontendManual), and the NUP loader builds its RomFS from the NUP's own
    packages, so the fix covers NEXUS's path too. It only applies when the game file is a NUP;
    for an NSP/XCI with an update the mismatch could not happen this way.
  - #1413 (GPU thread waiting on kernel locks for sparse blocks), #1512 (syncpoint waits answered
    before the increments were mirrored), #1590 (vi2 timestamp recorders): waits that never end.
- **Since 17 Nov (engine on build 316):** two more leads are fixed. (1) NEXUS registered only
  update and DLC files in the engine's content provider, not the booted NSP/XCI itself, so a
  game started from an NSP or XCI read an empty NACP (its control data, which includes the save
  data sizes); Lichii fixed the same gap in its CLI (#1935), NEXUS now does too (patch 0022).
  (2) Lichii #1901 answers command 903 that OoT sends after its intro movie. Neither is proven
  to be your black screen until the game is run.
- **NEXUS-side changes (0.8.0):**
  - The optimiser no longer recommends settings for a Switch 2 game that differ from the
    engine's tested configuration: reactive flushing stays **on** (Lichii's desktop default;
    NEXUS used to turn it off for most profiles, and games that wait on GPU read-backs while
    loading are the ones it matters for), video memory stays **conservative**, and resolution
    scaling stays at **1x**. Not proven to be the cause; it removes a difference from the
    configuration the engine is tested with. Settings applied by an older NEXUS stay until the
    optimiser is run again or *Restore* is used.
  - Every Switch 2 session writes one log line with those settings and the update/DLC file
    names passed to the engine (`engine: Switch 2 session ...` in the NEXUS log).
  - A Switch 2 game on a PC with less than about 16 GB of RAM starts with a warning.
- **What to check if it still happens:** the NEXUS log line above, and in the engine log
  (`Engine/log/eden_log.txt`) the warning "ExeFS: Ignoring installed update ... the container
  carries its own program and RomFS" (#1504 working) and the last service calls before the
  stall.

#### Earlier notes (stuck loading, 12-13 Nov)
- **Reported:** NEXUS 0.6.0 stops on the game's loading screen; Lichii build 160 continues.
- **Ruled out by source comparison:**
  - The built-in patches (Max Resolution, Texture Pool x2, Dynamic FPS/FPS Unlock) are in the
    NEXUS Engine unchanged (`patch_manager.cpp`) and apply by build id.
  - Texture Pool x2 fixes a *guard-house* freeze in Castle Town (a null allocation after the
    render targets outgrow the allocator's initial pool when Max Resolution is on), not the
    first loading screen (Lichii #1313).
  - Engine settings: NEXUS seeds the same first-run values as Lichii's frontend and its
    recommended settings (GPU accuracy Low, NVDEC on the GPU, async presentation and shaders);
    Fritchii also tunes OoT with these. Not the difference.
- **Remaining candidates (NEXUS host):** the game window starting hidden and inside the NEXUS
  window (patches 0010-0017), the per-user save folder (`Data Storage/save_directory`), applets
  answered by the engine's default front ends (no Qt dialogs).
- **Next test (needs the game):** start OoT once with *Settings › Playing games › Advanced › Game window ›
  Separate window*; if it still stops, send `System/Engine/log/eden_log.txt` (or the file
  *Open diagnostic log* shows) from the attempt. The log shows the last service calls, shader
  and pipeline activity and whether the cores are still running.

### Fixes in Lichii (and so in NEXUS) worth knowing
See `docs/research/LICHII.md`: OoT guard house (Texture Pool x2), OoT out-of-memory on Windows
(texture collector within the commit limit), OoT ocarina crackle (ADPCM sign), Yoshi and the
Mysterious Book black 3D world (shader forms), The Duskbloods network test (memory, reactive
flushing, 3D clears), Mario Kart World lighting (compute binding size).
