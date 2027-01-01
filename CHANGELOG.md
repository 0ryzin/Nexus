# Changelog

All notable NEXUS changes will be recorded here.

NEXUS is in preview. **0.9.13** is the latest delivered private test build; **0.9.14**, the first with NEXUS's own independent engine to try, is being prepared; **1.0.0** is a future milestone and has not been released. Version history: [VERSIONING.md](VERSIONING.md).

## Unreleased (after the 0.9.14 packages)

- **Test build 36** (none of it tried with a game yet): *Ocarina of Time*: the world's coloured contours were the game's table of movements, shown in place of its picture: the picture is shown now; the box behind the logo is gone; the title film no longer waits behind the menu's drawing.
  *Final Fantasy Resonance*: a graphics command that was left out is carried out (perhaps the magenta light); translated code is no longer all dropped in the middle of play. Both: 35 to 40 % less work for each draw (counted in a test), many stops for the graphics card gone, and a picture that is late is shown at once
  instead of at the screen's next refresh. NEXUS's AV1 decoder needs 7 % less work.
- **Test build 35** (none of it tried with a game yet): *Ocarina of Time*: the game's own picture is shown where a wrong one covered its world; its textures are kept in a smaller form that the graphics card makes itself, so that they are not unpacked again in every picture;
  many waits for the graphics card are gone, in the menu as well. *Final Fantasy Resonance*: more copies and launches stay on the graphics card. The home screen asks again for a game's logo that did not load.
- **Test build 34** (none of it tried with a game yet): *Final Fantasy Resonance*: the likely cause of the magenta blocks, a mistake of build 33, and two older ones like it; fewer stops for the graphics card in each picture.
  *Ocarina of Time*: the graphics card's view of the game's memory is no longer thrown away and made again within each picture when the PC is short of memory (2 to 5 seconds a picture in build 33, and perhaps the black screen); more of its shaders are translated;
  films leave pictures out instead of falling behind; with a frame-rate mod in the game's file, the refresh rate chosen in the app (30 to 240) now reaches NEXUS's own engine.
- **Test build 33** (none of it tried with a game yet): *Ocarina of Time*'s black screen after loading has a cause: its programs that follow pointers took the graphics driver seconds each to build (40 seconds in all); they are far
  simpler now, in a test 25 to 90 times quicker to build. Its tables of light are drawn. *Final Fantasy Resonance* no longer waits for the graphics card at draws whose number the card itself works out, nor at its programs' code. Copies of drawn
  pictures stay on the card. Files are read by several threads without stopping the game. NEXUS remembers which of a game's code it had to translate and does it before it is needed from the second start on. The driver's part of drawing has a thread
  of its own. AV1 films take about a quarter less work.
- **Test build 32** (none of it tried with a game yet): *Ocarina of Time* no longer stops at an atomic access that the Switch 2 allows; the long calculation of its loading runs on the processor's own floating-point unit (about 70 times faster in a test loop); its world
  waits less for the graphics card and moves its depth pictures there. *Final Fantasy Resonance*: the likely cause of the green tiles of build 31; less work for each object whose textures are being drawn to. The performance log tells about pictures with much to draw by
  themselves.
- **Test build 31** (none of it tried with a game yet): NEXUS can no longer tie up most of the computer's memory for the graphics card (loading a save of *Ocarina of Time* froze a PC with build 30), and ends the game with a message
  if the computer runs out. *Ocarina of Time*: more of its world is drawn (mesh programs, materials from tables); its films hold up the game less and are decoded about 15 percent faster. *Final Fantasy Resonance*: the save is not copied again and
  again, the cores do not wait for the graphics thread, and battles do not begin with a diagnosis of the black picture. The loading screen tells the shaders that NEXUS itself has saved.
- **Test build 30** (none of it tried with a game yet): *Ocarina of Time* gets the memory that it was refused before it stopped, and no longer has all of its memory made ready for the graphics card at once (stops in the menu's film, long
  waits before the world); pieces of its world that are made by mesh programs are drawn. *Final Fantasy Resonance*: the processor and the graphics thread no longer wait for the card because of something else in the same page of memory; the window and the controllers no longer hold up the game; scenes whose
  buffers grow are not copied through the processor. A pause without a picture is explained in the report.
- **Test build 29** (none of it tried with a game yet): the graphics card is no longer waited for at each object whose program finds its data through memory (the likely reason why *Ocarina of Time* seemed to hang at the turning logo), and
  that game gets the last of the memory it asks for. The emulated cores share one translation of the game's code instead of making four. What a game read of its file is read ahead in its next start. Less work of the processor
  for each object. A performance log for each game.
- **Test build 28** (none of it tried with a game yet): *Ocarina of Time* no longer hangs at its first start or stops when a save is loaded, both causes found; its menu's film is shown. *Final Fantasy Resonance* keeps the colours each place
  has, without working them out again for each picture. Memory is found about thirty times faster in NEXUS's Windows process than in builds 26 and 27. Less waiting for slow disks. A picture that turns black is explained in the report.
- **Test build 27** (none of it tried with a game yet): the black screen of *Ocarina of Time* has a cause at last: its triangles all came out as points. Its film is made larger by the graphics card. *Final Fantasy Resonance* no longer
  stops for NEXUS's own report every 15 seconds. Games' files are read ahead.
- **NEXUS's own engine is simply called NEXUS** where the engine's name is shown.
- **Test build 26** (none of it tried with a game yet): *Final Fantasy Resonance* no longer ends at a damaged list of graphics commands; far fewer, larger parcels of work for the graphics card; new shaders are translated and made in the
  background, so that a piece of the scene appears a moment later instead of the game stopping; the film of *Ocarina of Time* is found when its network makes several pixels at a time; draws that a graphics card loses are found and explained in the report.
- **Test build 25 of NEXUS's own engine** (none of it tried with a game yet): shaders of earlier runs are loaded again (build 24 could not read them); *Final Fantasy Resonance*'s table of colours is drawn; the film of *Ocarina of Time* is
  found and shown; long freezes while a file is unpacked are gone; much less waiting for the graphics card and between the processor's cores; textures that a program finds through a table in memory.
- **NEXUS's own AV1 decoder takes a third less time for a picture**, and spreads it over more threads.
- **The performance log says which shaders the graphics card's time goes to.**
- **3D textures that games draw slice by slice are drawn on NEXUS's own engine** (many games made with Unreal Engine; the blue world of *Final Fantasy Resonance*). Not yet tried again with the game.
- **Films that a Switch 2 game enlarges with a neural network are shown**, stretched instead (*Ocarina of Time*'s black screen). Not yet tried again with the game.
- **Compressed games no longer stop the picture while a file is unpacked**: that happens in the background.
- **Fewer pictures copied back to memory**: more of the programs' pointers are understood.
- **Films of Switch 2 games are shown on NEXUS's own engine**: NEXUS has its own AV1 decoder, written from the published specification, and plays VP9 and H.264 there too. Checked with test films; not yet seen with a game.
- **Much less work for each picture on NEXUS's own engine**: looking for changed textures and memory costs about a third of what it did in a test that imitates a large game, and what programs read is kept in the graphics card's
  memory. Not yet measured with a game.
- ***Ocarina of Time* no longer takes NEXUS down with it** at its start (a mistake in the shader translator); not yet tried again.
- **Tables of colours are checked** against the processor's own (*Final Fantasy Resonance*'s wild colours); not yet tried again.
- **The memory shown while playing is the game's own**, with the whole computer's behind it.
- **The performance log names what slow pictures were made of.**
- **Test build 22 of NEXUS's own engine** (none of it tried with a game yet): it tells games how bright the display gets (it said 0, which most likely made *Ocarina of Time* black); a table of
  colours that comes out wrong is worked out another way (*Final Fantasy Resonance*'s blue world); pictures that shaders write stay in the graphics card's memory; the driver keeps only the game
  memory that shaders use.
- **Shaders saved by an earlier build are kept**: NEXUS's own engine compiles them again before the game starts instead of while you play.
- **A save you played on in the NEXUS Engine comes over again** to NEXUS's own engine, unless you played on there as well. Nothing is deleted.
- **Shaders get all of their constants on NEXUS's own engine** when a buffer is only partly there: before, they got none (*Final Fantasy Resonance*'s world was blue, most likely
  because of it). Not yet tried again with the game.
- **The neural anti-aliasing of Switch 2 games no longer leaves the screen black on NEXUS's own engine**: the game's picture is shown without it, and the report says so (*Ocarina of
  Time*). Not yet tried with the game.
- **NEXUS's own engine asks the graphics driver to keep much less of a game's memory**, gives back what only loading needed, and keeps less on computers with little memory. Not yet
  measured with a game; the performance log now says where the memory goes.
- **Vertices and constants that a shader has just made are used at once on NEXUS's own engine**, without waiting for the graphics card.
- **Films of Switch 2 games go on on NEXUS's own engine** instead of standing still at their start (*Ocarina of Time*'s title; still black), and shaders get all of such a game's memory. Not yet tried again with the game.
- **NEXUS's own engine waits for the graphics card far less**, and keeps what shaders look up all the time in the graphics card's own memory. Not yet measured with a game.
- **The report can tell where a picture goes wrong**: `independent/reports/<title>.scene.txt` describes single frames step by step (averages and addresses, nothing of the game).
- **Switch 2 games draw with buffers on NEXUS's own engine** (*Ocarina of Time* had its menu, music and sounds on a black screen, and ran out of graphics memory after a minute and a half). Not
  yet tried again with the game.
- **Large compute shaders no longer mix up their textures and their memory on NEXUS's own engine** (*Final Fantasy Resonance* lost the graphics card after its main menu, most likely because of it; not yet tried again).
- **Pictures that shaders write are kept on the graphics card's side of the work on NEXUS's own engine**, with far fewer waits between processor and graphics card.
- **Films and the picture no longer take each other's place in line on NEXUS's own engine** (*Final Fantasy Resonance* ended itself a second into its opening film), and a wait
  that Switch 2 games use is there (*Ocarina of Time*). Not yet tried again with the games.
- **Shaders reach the console's memory with far fewer steps on NEXUS's own engine**, and large computations go to the graphics card one by one. *Final Fantasy Resonance* probably lost the graphics
  card because of it (not yet tried again).
- **If the graphics card stops in a shader**, NEXUS's own engine leaves that shader out at the next start and says so in the report.
- **Switch 2 games find their saves and storage made for them** on NEXUS's own engine (*Ocarina of Time* stopped there; not yet tried again).
- **Your saves come along to NEXUS's own engine**: the first time a game starts there, its save from the NEXUS Engine is copied. The original is not changed, and a
  save that is there already is kept in a folder of its own. After that each engine keeps its own progress.
- **Fixes to shaders now reach games that were played before** on NEXUS's own engine: saved shaders of an older build are no longer used.
- **Shaders are written with ordinary loops and conditions on NEXUS's own engine**, which graphics cards run better, and a loop that never ends no longer stops the graphics card.
- **Two more places where the first two commercial games stopped on NEXUS's own engine**: graphics commands split over two lists (*Final Fantasy Resonance*) and
  the newest revision of the sound service (*Ocarina of Time*). Not yet tried again with the games.
- **Several shader instructions gave wrong results on NEXUS's own engine** and are right now, found by comparing tens of thousands of instructions with the
  Lichii shader compiler; and more of what shaders do is translated instead of refused.
- **Games that take their memory in many small pieces, as Unreal Engine 5 does, no longer give up at the start on NEXUS's own engine.** *Final
  Fantasy Resonance* stopped there: NEXUS counted the memory a game maps against the few megabytes the kernel keeps for its own records. The same
  games also needed up to 16 times the computer's memory. (Tested with a program of our own; not yet with the game.)
- **Games that read the controller's motion sensor with a newer SDK no longer hang on NEXUS's own engine** (*Final Fantasy Resonance* stayed on a black screen; not yet
  tried again).
- **Switch 2 games can lock their mutexes on NEXUS's own engine**: each thread finds its own handle where the console's kernel leaves it. *Ocarina of Time* ended itself for
  want of it (not yet tried again).
- **Clearing large amounts of memory is about five times as fast on NEXUS's own engine** (1 GiB: 1.6 to 2.1 s before, 0.3 to 0.4 s now, on a machine with 2 cores).
- **Graphics memory whose size is no multiple of a big page** can be mapped as on the console on NEXUS's own engine (*Final Fantasy Resonance* probably stopped
  there; not yet tried with the game). It now loads in 5.7 s instead of 34 s up to that place.
- **Switch 2 games on NEXUS's own engine: the second stage.** After recognising, loading and starting them, NEXUS now has the console's graphics system,
  its graphics chip's commands and shader instructions, and its sound services. Tested with programs of our own on software graphics; **no game has
  shown a picture on it yet**. Films in such games are black for now. What a scene asks for and NEXUS cannot do is left out and named in the report.
- **Games that use Nintendo's network library no longer end themselves at the start on NEXUS's own engine** (*Final Fantasy Resonance*; not yet tried
  with the game).
- **NEXUS says which engine runs a game**: on the loading screen, the running game's card, the performance bar, in Settings and in the logs. After
  changing the engine, games do not start until NEXUS has been closed and opened again; before, they ran on the old engine without a word.
- **Games that open several connections to the file system** no longer stop on NEXUS's own engine (*Final Fantasy Resonance* stopped there; not
  tried again yet).
- **Loading no longer stops the game on NEXUS's own engine.** Reads ran inside the lock that every processor core of the console needs, and the data
  was decrypted without the processor's AES instructions. 48 MiB of encrypted data: 600 ms before, 50 ms now; other threads were held up for 76 to
  114 ms, now 8 to 16 ms (a test program, 2 cores).
- **NEXUS's own engine uses the graphics card's memory by what the card has**, instead of 512 MiB of textures on every card; thousands of textures no longer reach
  the driver's limit of allocations; and textures are not kept a second time in RAM.
- **Films (VP9) take about 40% less of the processor on NEXUS's own engine**; the pictures are the same, bit for bit.
- **When a game gives up on NEXUS's own engine**, the report names the text of the condition that did not hold, the last system calls and the files it read last.
- **NEXUS's own engine on real graphics cards:** pictures that a game reads back go through faster memory, and large scenes no longer run into the driver's limit of about 4,000 allocations.
- **Seven more things that shaders do** (found by comparing with Lichii's shader compiler) no longer stop a game on NEXUS's own engine, among them shadow samples read as a vector and the number of the triangle.
- **Shaders that read one texture in two ways** (a shadow map also as a plain picture, for example) no longer stop a game on NEXUS's own engine.
- **Shaders that take a sine, cosine or power of two inside a short condition** no longer stop a game on NEXUS's own engine.
- **A quick second press of a key** is no longer missed by NEXUS's own engine, above all right after NEXUS Home or a dialog closes.
- **NEXUS's own engine** gives a game the console's error, instead of stopping it, when it reads past the end of a storage of the system.
- **Saving on NEXUS's own engine** copies only the files that changed, so the game stands still for a shorter time, and waits for a virus scanner that has a save file open instead of telling the game that saving failed.
- **A key that is held stays held on NEXUS's own engine (Windows)** when the NEXUS window's page takes the keyboard for a moment.
- **The performance log says how long the graphics card works for a frame.**
- **Drawing takes much less of the processor on NEXUS's own engine.** At every draw it hashed the whole shader programs and asked the driver what formats
  it has. With programs of a game's size: 64 ms a frame before, about 40 ms now (600 draws, a test program, software graphics).
- **NEXUS's own engine follows "Compile shaders in the background while playing"**: a piece of the scene appears a moment later instead of stopping
  the picture. What is drawn only once still waits. Not yet measured with a game.
- **A game that stops on NEXUS's own engine leaves a trail** of what it asked for, beside its report (`Engine/independent/reports`).
- **Games that ask how often and how long they were played get an answer on NEXUS's own engine**; one way of asking stopped the game
  before, the other always said "never". It counts what is played on that engine from now on. Checked with test programs only.
- **Games whose network code wakes itself through an event counter** no longer stop on NEXUS's own engine. Checked with test programs only.
- **Games that translate another console's code** (`jit:u`; *Super Mario 3D All-Stars* is known to use it) find that service on NEXUS's own engine.
  Checked with a plug-in made for the test, not with a game.
- **NEXUS's own engine draws while the graphics card works.** It waited for the card after every batch before. 7 to 12% faster with software
  graphics; not yet measured on a card.
- **The mouse turns the camera again after Alt+Tab** on NEXUS's own engine, without a click. (The production engine loses it in the same way; not
  changed yet.)
- **NEXUS's own engine keeps a performance log** (`Engine/log/independent_performance.txt`): frame rate, slowest frames, processor, waiting for the
  graphics card, shaders, memory.
- **Switch 2 games are refused by NEXUS's own engine with a message that says so**, and NEXUS's log names the engine that runs.

## 0.9.14 (private testing build): NEXUS's own independent engine (engine/nexus)

The independent engine comes beside the NEXUS Engine and is off until you turn it on. No commercial game has been run on it, and
it has not been tried on a real graphics card: see [the testing notes](docs/stage2/TESTING_0.9.14.md).

- **NEXUS's own engine follows the user and the console settings chosen in NEXUS.** Docked or handheld, language, region
  and the profile's name and identity were ignored before; a game's save now belongs to the user who plays.
  V-Sync, aspect ratio, unsmoothed scaling, anisotropic filtering, the speed limit, mono, mute and the user's picture
  work too, and a volume above 100% is limited instead of cut off.
- **Dead zones, calibration, trigger point and vibration strength for each controller** (Controllers, "Sticks and vibration…"), with
  a live picture of what games get. For NEXUS's own engine only. Checked with simulated controllers.
- **Games that show 30 pictures a second no longer stop on NEXUS's own engine**, nor games that make their window anew or
  count their own graphics work, as the console's graphics library does. Found by reading; no game has been run yet.
- **Empty texture slots no longer stop NEXUS's own engine.** What a game leaves unset reads as black, and the log says so once.
- **NEXUS's own engine copes with more graphics cards**: vertex and texture formats a card lacks are converted, and drawing features
  it lacks no longer stop a game. Checked by imitating such cards, not on one.
- **More forms of system calls and shader instructions** that games use in passing are carried out by NEXUS's own engine instead of
  stopping it. Found by reading; checked with test programs only.
- **Games packed with newer development kits, and games delivered together with an update,** can be opened by NEXUS's own engine.
  Checked with made-up archives.
- **The first whole game runs on NEXUS's own engine: Quake** (an open-source version with the free data of LibreQuake), and with it the
  homebrew menu. An automatic test plays it inside the NEXUS window on Windows and Linux, with software graphics; no person has played it yet. Homebrew programs now find their own
  folder and files (`sdmc/switch/<name>/` in the engine's folder) and can start one another. Programs that use OpenGL's older colours
  and texture coordinates draw.
- **32-bit games will run much faster on NEXUS's own engine.** Calls, returns, conditional instructions and long multiplications
  were carried out one by one by the slow path; a test program with many calls is about seven times as fast. Floating-point
  and vector code of 32-bit games runs on the computer's own unit, about fifty times as fast, and so do more of the vector instructions of
  64-bit games. Measured with test loops, not with a game.
- **Large games no longer fill the memory for recompiled code again and again** on NEXUS's own engine: it is four times as large, and adding
  to it no longer interrupts the other emulated cores.
- **Mii characters of the 3DS and Wii U, and Miis that a game keeps, are converted** on NEXUS's own engine instead of stopping the game.
- **Reports of a crash say where in the program it was called from.**
- **Programs that deal with their own crashes can do so on NEXUS's own engine**, and the question whether a debugger watches is answered
  as on the console instead of with an error.
- **Tessellated surfaces are drawn on NEXUS's own engine**; nothing of them was visible before. Text drawn by deko3d's console is
  whole instead of half squares. Checked on a software renderer.
- **OpenGL, deko3d and SDL2 homebrew draws on NEXUS's own engine.** All 3D example programs of the usual toolkit stopped before, and
  lit objects had wrong colours. Checked on a software renderer, not on a graphics card.
- **Homebrew made with the usual toolkit runs on NEXUS's own engine.** The toolkit's own example programs stopped at once before; 43 of 45
  tried now run to their end. The same faults would have stopped nearly every game. Checked on a software renderer.
- **A game no longer takes all of its memory from the computer at the start** on NEXUS's own engine, only what it uses.
- **NEXUS's own engine opens NSP, NSZ, XCI, XCZ, NUP, NCA, NSO and NRO files**, with updates and add-ons, from the NEXUS library.
  Compressed games are unpacked while they load, with the progress on the loading screen. Checked with made-up games only;
  most games in NUP packages are for Switch 2, which this engine does not emulate.
- **The library shows games in single NCA and NSO files** (for both engines; Settings, Game library, turns it off). Archives that are only a
  part of a game are not shown.
- **Games that stream their textures** through the console's virtual graphics memory no longer stop NEXUS's own engine.
  Found by reading; checked with test programs only.
- **Scenes without shadow maps are no longer all in shadow** on NEXUS's own engine, and rare drawing settings that it lacks are left out
  and named in the game's report instead of stopping the game.
- **NEXUS's own engine uses the graphics card, upscaling filter and anti-aliasing chosen in NEXUS**, and the settings pages say which
  settings it does not use yet. Before, a laptop with two graphics cards could have run games on the slower one.
- **Six-channel sound output** (mixed to stereo) in NEXUS's own engine.
- **NEXUS's own engine works in every desktop language.** With a language that writes 59,9 for 59.9, NEXUS's Linux window could
  not read the engine's state.
- **Games on NEXUS's own engine now appear inside the NEXUS window** (Windows and Linux/X11) instead of a
  window of their own, after NEXUS's loading screen. NEXUS Home, F11, screenshots and recording keys work
  as with the production engine. Checked with a small test program on Linux; Windows is built but not
  tried yet, and no real game has run.
- **NEXUS's own engine builds what a game drew with before, before the game starts.** The first picture that needed a new
  combination of shaders and settings made the game wait for the graphics driver; from the second start on, all known
  combinations are built during NEXUS's shader-loading screen, with several threads. Checked with test programs only.
- **Games made with the console's first development kits** (a smaller address space) can be loaded by NEXUS's own engine.
- **NEXUS's own graphics is prepared for real graphics cards.** Texture formats that desktop cards lack, the wider thread
  groups of AMD cards (the Steam Deck has one) and several driver differences are taken care of. Not tried on a card yet.
- **NEXUS's own engine runs games made of several programs,** which start one another, and games that restart
  themselves; it stays the same game in the same window. The on-screen keyboard that games show beside the game, more
  save-data functions and several small console services were added. Checked with test programs only.
- **NEXUS's own engine can go on past what it does not have.** A new option for testing (Settings, NEXUS Engine; off by
  default) lets a game continue where it would have stopped, and lists by name everything that was left out.
- **NEXUS's own graphics starts from the state that games expect.** Games rely on settings that the console's graphics
  driver never writes; NEXUS now begins with them. Pictures counted from the bottom, textures drawn without a shader,
  64-bit numbers in shaders and several rarer drawing modes were added. Checked with test programs only.
- **NEXUS's own engine plays the films in games** (H.264 and VP9, the formats of the console's video decoder). The
  decoders were checked byte for byte against ffmpeg and libvpx with films made for the purpose. No game has played one yet.
- **NEXUS's own graphics does far less work per frame.** A test frame with 1,000 draws takes 58 ms instead of 192 ms
  on a software graphics driver. No graphics card or game has been measured yet.
- **NEXUS's own graphics no longer ignores settings it does not know.** Shadows' depth bias, wireframe drawing, clip
  planes and several others now work, rare ones stop with a clear message, and many texture options were added,
  among them arrays of textures picked by the shader, a common combined depth and stencil format, and texture
  uploads that take about a ninth of the time. ASTC textures, which most desktop graphics cards
  cannot read, are unpacked. Checked with test programs on a software graphics driver.
- **NEXUS's own engine runs the console's four processor cores at the same time** on computers with four or more
  processors. Checked with test programs on a two-processor machine, where independent work took half the time.
- **NEXUS's own engine draws on a separate thread,** so a game's own code no longer waits while a frame is drawn. The
  gain has not been measured with a game.
- **NEXUS's own engine is much faster.** In small test loops, integer code runs about 5 times and floating-point
  code about 25 times as fast as this morning. This is measured on a development computer, not with a game.
- **NEXUS's own engine now recompiles games on ARM64 Linux too**, instead of interpreting them. Checked with
  random programs against NEXUS's interpreter, not with a game.
- **Games on NEXUS's own engine can ask for a text or show an error message in NEXUS's own style**, typed with
  the keyboard or with a controller. The whole path from picking a game to playing inside the window, NEXUS
  Home and closing now has a test with the real app (Linux, a small test program, no graphics card).
- **NEXUS's own engine keeps the shaders it has compiled.** Each game's compiled shaders are saved and
  loaded the next time, and NEXUS's loading screen shows their progress. Damaged files, or files from another
  graphics card or driver, are not used.
- **NEXUS's own engine uses your controllers and your key bindings.** Xbox, PlayStation, Nintendo, Steam
  Deck and other controllers, up to eight players, with motion, vibration and your button layouts from
  NEXUS's settings, and the keyboard and mouse controls you set. Checked with simulated controllers only.
- **NEXUS's own engine decodes Opus audio** (used by many games for voices and music) and answers
  games that ask for Mii characters. Checked with test sounds, not with a game.
- **NEXUS's own engine reads game updates and add-on content.** It applies an update over the game's
  files, lists add-ons for the game, and takes the console's fonts from your own firmware. Checked with
  packages made for testing, not with a real update yet.

- **NEXUS's own graphics now handles most of what Switch shaders do.** Compute work can write to
  images, shaders can pick textures at run time from the game's data, call functions and use
  jump tables, and about 30 more instructions work. Drawing into several layers at once,
  multisampling and all kinds of clears work too. The Switch homebrew graphics library deko3d
  now runs directly against NEXUS's GPU as a test. All of this has only run on a software
  graphics driver so far, not on a graphics card or with a game.
- **NEXUS's engine can now read GPU shader code.** The first part of NEXUS's own shader compiler
  recognises every instruction of the Switch's graphics chip and its operands. It is checked
  against an independent disassembler on hundreds of thousands of instructions. Turning shaders
  into code a PC graphics card runs is the next part.
- **NEXUS's shader compiler now produces Vulkan shaders.** For the first group of instructions
  (floating-point and integer arithmetic, comparisons, moves, branches and loops), NEXUS turns
  Switch shader code into Vulkan's shader format. Thousands of random test programs give the
  same results in a software Vulkan driver as in NEXUS's own reference. This is not yet tested
  on a graphics card, and no game shader runs yet.
- **NEXUS's shader compiler now covers the Switch's graphics pipeline.** Textures (sampling,
  fetching, gathering, shadow comparisons, mipmap levels, offsets), all five shader stages
  (vertex, tessellation, geometry, pixel with depth output), half-precision maths, memory and
  atomics are translated, and every draw compiles its shaders through a cache. Thirteen shaders
  built by a real Switch shader compiler translate. All checks so far ran on a software Vulkan
  driver; nothing has run on a graphics card or with a game yet, and features that are not
  supported stop with a message naming them.
- **NEXUS has started its own Vulkan renderer.** Drawing commands sent to NEXUS's GPU now come
  out as pixels in the game's own graphics memory, where the Switch would put them. This works
  for simple draws: colour, including indexed draws, textures (with mipmaps, compressed formats
  and samplers), clears, depth and stencil testing and blending. Simple 2D surface copies work
  too, shaders can read and write the game's buffers in memory, and compute work runs, including
  compute work that reads textures. Compute work is checked against the graphics card's limits
  before it is sent, and very large grids are split into parts the card accepts. Shaders now
  read and write the game's memory where it is, with no size limit and no copying, on graphics
  drivers that allow it (others still copy, without the old 64 MiB limit). Render targets now
  stay on the graphics card between draws and are written back only when the game may look at
  them: 50 draws to a 1280x720 target went from about 19 ms each to about 3 ms on the software
  driver used for testing. Back-face culling, two-sided stencil and shaders that ask whether a
  triangle faces the viewer now work, following the rules of two independent Switch graphics
  implementations (not yet checked on a Switch). Shaders can read depth textures and use them
  for shadow comparisons. Points (with their size), lines (with their width), line loops,
  quads and polygons are drawn. 2D surface copies can now scale (point sampling) and convert
  between some formats exactly. Drawing work is now sent to the graphics card in batches rather
  than one draw at a time. Anything the renderer cannot draw yet
  stops with a message naming it. Tested only on a software Vulkan driver.
- **Textures now stay on the graphics card between draws.** A texture is uploaded again only
  when its bytes in the game's memory change, including when the game draws into it. On the
  software driver used for testing, a draw that samples a 4 MiB texture went from about 4.6 ms to
  about 1.1 ms.
- **The independent NEXUS engine can be chosen in NEXUS (testing).** NEXUS's own engine is now
  built as an engine library NEXUS loads like its production engine. Settings › NEXUS Engine can
  switch to it when the NEXUS folder includes it. It keeps its own save data, reads your keys,
  and never changes the production engine's saves or settings. The production engine stays the
  default and the fallback. It has not been tried with a game yet.
- **NEXUS's engine has sound output.** Programs that use the Switch's simple audio output now
  play through PulseAudio or PipeWire (including on the Steam Deck), ALSA, or Windows' own audio
  system. Sound is timed by the emulated console's clock. Not yet tried on a machine with real
  speakers.
- **NEXUS's engine now has the system services games open when they start.** These cover accounts,
  add-on content, fonts, on-screen keyboard and error messages, and modules loaded while playing.
  Everything online answers as a Switch in airplane mode, and nothing is sent anywhere. Checked
  with test programs only.
- **The audio renderer most games use now works in NEXUS's engine.** Voices, mixing, effects and
  output devices are there, checked with test programs only. The sound also comes back by itself
  after headphones are unplugged or the sound server restarts; this was tried with a simulated
  device, not a real one.
- **Multisampling (MSAA).** Games can now draw to 2x, 4x and 8x multisampled surfaces, resolve
  them and read their samples in shaders. 4x is tested on the software driver; 2x and 8x need a
  real graphics card to test. Texture arrays (cube and 1D) and texture buffers work too.
- **Smooth lines, stencil textures and smooth scaling copies.** Antialiased lines, shaders reading
  the stencil part of a depth buffer, and scaled surface copies with smoothing (bilinear) now
  work. Antialiased points are still not supported.
- **More kinds of drawing work.** Depth-only passes (as used for shadows), instanced drawing,
  vertex inputs a game leaves unbound, OpenGL's depth range and depth clamping are now drawn
  instead of stopping. A misreading of the depth-clipping registers is fixed; it would have
  stopped draws set up the way the Switch's own graphics library does it.
- **NEXUS's engine can show its frames in a window.** Frames a program hands to the display now
  appear in a window on Linux (X11) and Windows, scaled to fit with black bars. The developer tool
  `nexus_run --window` shows them. Tested on Linux with a virtual X server and a software Vulkan
  driver, where the window's pixels match the frames exactly; the Windows window is built by CI
  but has not been run, and the NEXUS app does not use this engine yet.

- **NEXUS's engine has started on the GPU.** Games can now open the graphics driver and set it up:
  graphics memory, GPU address spaces, synchronisation and command channels. Drawing is not done
  yet: when a game sends its first drawing commands, the engine stops and says so.
- **NEXUS's engine now runs GPU command streams.** Work a game submits to the graphics chip is
  now carried out: memory copies, uploads, synchronisation between the CPU and GPU, and the GPU's
  own small macro programs. Drawing itself still waits for the shader compiler and renderer; when a
  game reaches its first draw, the engine stops and says which command it was.
- **NEXUS's engine now has a display.** Games can open the screen, create their window and hand
  finished frames to it; the screen refreshes 60 times a second and shows each frame in turn.
  Frames drawn by the CPU can already be passed on; frames drawn by the GPU wait for the drawing
  work above.
- **NEXUS's engine loads programs the way games are packaged.** It reads the compressed NSO
  executables and the NPDM metadata (permissions, priorities, memory layout) from a game's ExeFS
  and starts the program from them. NEXUS's test program runs this way as 64-bit, ARM and Thumb
  code.
- **NEXUS's engine opens encrypted game packages (NSP, XCI, NCA) with your own keys file.** It
  decrypts them and starts the program inside, and keeps the game's data (RomFS) ready for the
  file-system services. Keys are only read from your file, never stored or shown. Game updates and
  DLC are not supported yet, and no commercial game has been tried on NEXUS's engine yet.
- **NEXUS's engine has a file system service.** Programs can use an SD card folder, read their game
  data, and keep save data. Saves are only changed when the game commits them, so a crash
  mid-save leaves the last committed save intact. The engine keeps its saves in its own folder,
  apart from the production engine's.
- **NEXUS's engine now provides a controller and the clock to games.** A controller is connected the
  way the console would connect it: handheld Joy-Con, or a Pro Controller when docked. Feeding
  your real controller in is the next step of the app integration. The clock follows your
  computer's (UTC). Games also get their start-up services (language, user account, power mode),
  answered from NEXUS's settings.

- **NEXUS's kernel speaks the full IPC protocol games use.** It now handles service "domains"
  (many service objects over one connection), the newer TIPC protocol and session cloning, and is
  checked against libnx, an independent implementation of the protocol.

- **NEXUS's recompiler now runs 32-bit code too.** ARM and Thumb code is translated to x86-64:
  2.6-12x faster than NEXUS's 32-bit interpreter in the first measurements, with results
  identical to it (random programs, ARM/Thumb switching, self-modifying code and the 32-bit test
  program). Floating point, vector code and some instructions (Thumb IT blocks, BX) still go
  through the interpreter.
- **Recompiler optimisations.** Direct guest-memory access, register allocation and faster block
  lookup: 64-bit code now runs 4-8x faster than the interpreter (memory-heavy code went from 3.2x
  to 8.1x).

- **NEXUS's own recompiler (first version).** 64-bit ARM code can now be translated to x86-64
  machine code instead of being interpreted: 3-8x faster on integer, memory and branch-heavy code
  in the first measurements, with results identical to the interpreter (checked on random
  programs, edge cases, self-modifying code and NEXUS's test program). Floating point still runs
  through the interpreter, and nothing in the NEXUS app uses this yet.
- **First 32-bit program runs on NEXUS's own engine.** The kernel now runs 32-bit processes and
  their system calls; NEXUS's 32-bit test program (as ARM and as Thumb code) passes all its checks
  on the independent CPU and kernel. Commercial games still use the existing engine.
- **CPU: AArch32 Advanced SIMD (NEON).** All vector instructions of the A57's 32-bit mode,
  including structure loads/stores and the AES/SHA instructions, checked against the
  hardware-verified AArch64 vector unit. The kernel cannot run 32-bit programs yet.
- **CPU: AArch32 floating point (VFP).** VFPv4 and the ARMv8 additions, in ARM and Thumb code,
  checked against equivalent instruction sequences on the hardware-verified AArch64 floating point.
- **CPU: AArch32 integer instruction sets (A32 and T32).** `engine/nexus/cpu` now interprets
  32-bit ARM and Thumb/Thumb-2 integer code as the Switch's A57 runs it at EL0: data processing,
  multiplies incl. DSP forms, division, saturation, parallel arithmetic, loads/stores, exclusives,
  IT blocks and ARM/Thumb interworking. Checked against LLVM's decoders, an independent oracle,
  A32-vs-T32 execution on random states and assembled test programs. Advanced SIMD in AArch32 and
  32-bit processes are not done yet, so no 32-bit program runs on NEXUS's engine yet.
- **First guest execution on NEXUS's own engine.** A purpose-built AArch64 test program
  (`engine/nexus/guest`, source included) runs as guest code on the NEXUS CPU interpreter, a new
  NEXUS kernel and NEXUS services through `nexus_run`: processes, threads, a deterministic
  scheduler, 37 SVCs (memory, threads, events, waits, mutexes, condition variables, address
  arbitration, IPC), HIPC/CMIF IPC with `sm:` and `csrng`, and an NRO loader. 41 checks pass in
  the program; ctest enforces them and the SVCs they exercise. Not integrated into the app; no game
  runs on it.
- **Kernel foundation** (`engine/nexus/kernel`, design in `docs/stage2/KERNEL.md`): Horizon result
  codes, a generation-checked handle table, SVC dispatch with the SVC name table and no default
  handler (an unimplemented SVC stops the process instead of answering), the CPU-to-kernel boundary
  (`RunSlice`/`Classify`: SVC, aborts, undefined, not-implemented, BRK, slice end), and the HIPC
  message layout (parse/build). Interfaces only for threads, processes, the scheduler and
  ports/sessions/services. Unit-tested and mutation-checked; no SVC is implemented and no guest
  software runs on it.
- **CPU: Cryptography Extension and FRECPX.** AES, SHA-1, SHA-256 and PMULL .1Q, which the Switch's
  Cortex-A57 has. Earlier notes wrongly said it lacks them. FRECPX is implemented too. Tested with
  FIPS-197/FIPS 180 known answers run as guest code, and against Arm hardware.
- **CPU verification against Arm hardware**: a new CI job on an arm64 runner executes 129
  instructions natively and on the NEXUS interpreter with identical inputs and FPCR and compares
  every result bit and flag (about 30 million executions per run). The reciprocal estimate tables
  and FRSQRTS, previously only partly verified, now match hardware.
- **Fixes**: FCVT to half precision with FPCR.AHP = 1 now keeps a NaN's sign (found on hardware; the
  Python oracle had the same mistake and is fixed). FDIV no longer needs a 128-bit division runtime
  helper, which broke linking with clang-cl on Windows. LDXP/LDAXP reject Rs != 11111. Without
  FEAT_FP16 (the default, as on the A57), half-precision SCVTF/FCVT*/FMOV forms are undefined, like
  the arithmetic.
- **CI**: `nexus-core` now also builds and tests `engine/nexus` on Windows with clang-cl, the
  toolchain of the Windows engine build.
- **CPU: CRC32/CRC32C, exclusive pairs, EL0 cache ops** (`engine/nexus/cpu`): CRC32{B,H,W,X} and
  CRC32C{B,H,W,X}; LDXP/LDAXP/STXP/STLXP; `DC ZVA`, `DC CVAC/CVAU/CIVAC`, `IC IVAU` (with an
  invalidate hook for a future code cache); `MRS CTR_EL0` / `DCZID_EL0` (values from the Cortex-A57
  TRM r1p0; not read from a console). Unit-tested only. Deliberately not implemented because
  the A57 lacks them: LSE atomics, RCpc, pointer authentication, RMIF/SETF.
- **Guest memory manager** (`engine/nexus/memory`): sparse page-granular address spaces (13 to 48
  bit), blocks mapped at several addresses, R/W/X permissions, all-or-nothing map/unmap/protect and
  accesses with a precise first-fault address, region queries, host spans for DMA, write observers,
  writer-preferring locking. Implemented, compiled, unit tested (65,640 checks including a randomized
  comparison with a naive model, and the CPU interpreter running on it), clean under ASan/UBSan and
  TSan. Not integrated.
- **Scalar floating point** (`engine/nexus/cpu/softfloat.*`, decoder and interpreter): half, single
  and double precision with exact Arm behaviour (all rounding modes, NaN propagation and default NaN,
  flush-to-zero, tininess before rounding, FPSR flags), implemented in integer arithmetic. Decoded and
  executed: FADD/FSUB/FMUL/FDIV/FNMUL, FMADD family, FSQRT, FABS/FNEG/FMOV, FMAX/FMIN/FMAXNM/FMINNM,
  FRINT[NPMZAXI], FCMP/FCMPE/FCCMP/FCCMPE, FCSEL, FMOV immediate and general-register forms, FCVT
  between precisions, all FCVT[NPMZA][SU], SCVTF/UCVTF (integer and fixed point), and the SIMD&FP
  loads and stores (B/H/S/D/Q registers). Not yet: FRINT32/64, FJCVTZS, BFCVT.
- NEXUS CPU: Advanced SIMD (NEON) for the Cortex-A57 feature set (FP16 vector arithmetic and later extensions stay Unsupported; the crypto instructions were wrongly listed here as absent from the Switch's CPU and are now implemented, see above); first groups (three-same integer and FP, copy, modified immediate,
  permutes, EXT) with a decoder checked against LLVM and about 17,000 executed instructions per run
  checked against an independent Python oracle; remaining NEON classes still halt as Unsupported.
  Tests: 2.5 million exact-rational oracle vectors and 3 million host-FPU comparisons for the
  arithmetic, about 30,000 executed instructions (words from LLVM) checked in full, decoder versus LLVM
  on 2 million more random words; clean under ASan and UBSan. Not integrated; no game involved.

## 0.9.13 — in development (not released)

Nothing below has been run on real hardware or with a real game by the author.

- **NEXUS's own Mii Maker removed.** The NEXUS Mii editor, its 3D figure and viewer, the 2D face
  drawing and their styles and tests are gone. NEXUS will not have a Mii Maker of its own: Miis are
  made in the Switch's own Mii Maker, from the firmware you added. Settings › Users › a user › Miis
  is now only: open the firmware Mii Maker, import a Mii database, make a Mii the default, delete
  one. Games still get the user's Miis at launch; the Miis you already have are untouched (the
  Mii files and format did not change).
- **"OOT Launch" startup animation removed**, with its sound, script, styles and the "OOT Launch
  background on Home" option. The NEXUS startup animation is unchanged and is the only one.
  Settings › General › Startup animation keeps Length, sound, colour and Preview.
  If you had chosen OOT Launch, the next start keeps your other startup choices, plays the NEXUS
  animation, and rewrites `settings.json` without the two removed keys (the old file is kept once as
  `settings.json.before-oot-removal`). Nothing else in your data is changed.
- Tests: `mii_removed.py`, `startup_animation.py` (new); `oot_menu.py` is now `game_menu_pad.py`
  (the OOT parts removed, the game-menu checks unchanged); `mii_creator.py` and `mii_3d.py` removed
  with the feature; Go `TestStartupAnimationMigration`.

## 0.9.12 — private test build (not published)

Nothing below has been run on real hardware or with a real game by the author.

- **Independent profiles verified**: a two-profile test on an isolated folder (customise A, B keeps
  the default, restart, a new user gets the default) passes (`profile_independence.py`).
- **Cloud sync false conflict (Steam Deck)**: a user's chosen controller and engine input profile
  are no longer synchronised; stale conflicts clear themselves; real ones are kept. Each conflict
  logs its reason.
- **Linux AppImage: GameBanana pictures** load (fetched by NEXUS); the AppImage bundles GLib's TLS
  module so its web view has HTTPS on SteamOS.
- **Game version** shows the installed update's version ("1.0.1 (update; game 1.0.0)").
- **Multiplayer "Could not connect"** says whether the host was unreachable or its game port blocked.
- **Benchmark recorder** (Performance monitor): sustained runs with per-frame times, 1%/0.1% lows,
  hitches, CPU/GPU/RAM; saved as files for A B B A comparisons. No benchmark numbers yet.
- **NEXUS 3D Mii**: Miis drawn in 3D with NEXUS's own models in the editor and "View in 3D".
- **UI test harness** refuses non-portable data folders (the cause of the four "local failures").
- Research: docs/RESEARCH-0.9.12.md (Longshot, Savage Wind, TotK Recomp; XeSS route; frame limits).

## 0.9.11 — private test build (not published)

Nothing below has been run on real hardware or with a real game by the author.

- **Multiplayer "name already used".** Root cause: the engine room only accepts nicknames of 4-20 characters
  from `[ a-zA-Z0-9._-]` and reports anything else as a name clash. NEXUS now converts the profile name to a valid
  one and retries with "Name 2", "Name 3" if it really is taken. Tested with the in-memory room (Go tests). Two real
  PCs on a LAN and remote play are **not verified**.
- **Mouse hover now matches keyboard navigation**: one move sound and one bounce per entered item, no repeat, clean
  return on leaving. Tested in the browser UI tests (`hover.py`).
- **Profiles**: "Play as this user" keeps each user's theme, home layout and backgrounds separate and across restarts
  (tests: `TestProfileCustomisationIsolation`, `profile_switch.py`).
- **Frame generation**: the engine's built-in method was removed from the NEXUS interface; a saved use of it is
  switched off at launch. Lossless Scaling and NVIDIA Smooth Motion are unchanged. A NEXUS-owned generator is a
  design only (see docs/RESEARCH-0.9.11.md).
- **New setting** "Present frames on a separate thread" (Vulkan). No performance claim is made; not measured.
- **Not done in this update**: XeSS (cannot work without game motion vectors; see research notes) and a 3D Mii viewer.

## 0.9.10 — private test build (not released)

Maintenance, feature completion and the first NEXUS Multiplayer. Nothing below has been run on real
hardware or with a real game by the author; each item says what was actually tested.

- **Mouse camera (engine 0067).** Root cause: the engine skipped the `mouse_panning` setting when it
  loaded its config (it is not a saved setting), so the mouse stick never turned on. NEXUS now sets it from
  the keyboard and mouse profile. Tested: Go tests and UI test; **not yet tested in a game**.
- **Mouse buttons and aim layer.** Look button (hold mode) and toggle key are configurable; an optional aim
  layer lets the aim button change what left-click does (default: left = melee/primary, right = aim,
  left while aiming = secondary weapon). Mappings are per profile and per game, never forced.
- **Keyboard and mouse take player 1** when used while a controller is connected (engine 0067).
- **Per-user keyboard and mouse profile**: a user can have their own profile (game profile, then user, then
  global).
- **Shader cache.** The loading screen shows the cache folder and says "used from the cache so far" (the
  count is pipelines used, not pipelines available). Counts are never invented.
- **Saves.** After every game session NEXUS logs whether the save folder was written. This is a diagnostic
  for the reported lost save; the loss itself could not be reproduced and is **not fixed**.
- **Graphics.** A High quality level between Quality and Ultra; the resolution scale setting documents the
  720p/1080p/1440p/4K mapping; the performance monitor can show the frame-generated rate separately
  ("shown FPS") only while frame generation runs. XeSS is not in the engine and was **not added**.
- **Mii Maker.** The firmware's Mii Maker is the primary entry; the basic editor is labelled as such.
- **NEXUS Multiplayer.** A Multiplayer screen: host a session, find sessions on the local network, join with
  an invite code or address, compatibility checks (title ID and version), latency, reconnect. Engine side:
  network room export (patch 0068). Remote play needs port forwarding, a VPN or a relay you run; see
  [docs/MULTIPLAYER.md](docs/MULTIPLAYER.md). **Not tested with real games or two PCs.**
- Repo cleanup: removed unreferenced old release drafts (`docs/releases/drafts`).

## 0.9.9 — private test build (not released)

From the logs and crash reports of real 0.9.8 testing (Windows, RTX 4060) and the Steam Deck:

- **Crash when closing a paused game (engine 0061).** Two of three crash reports: a game closed
  from NEXUS Home while paused crashed in the graphics driver (VulkanWorker, BeginRenderPass).
  The renderer destroyed its passes before running work recorded while the game was paused; it
  now runs that work first.
- **Closing NEXUS during a game** closes the game properly first (up to 20 s). Before, NEXUS
  exited with the game still running inside it: a save being written was cut off and the shader
  cache's boot marker stayed, so the next start built no shaders from the cache ("0 ready").
- **Cancelling during loading** reaches the shader cache load at once (it waited for minutes) and
  the game is not started afterwards (engine 0062).
- **Launching after a close** waits for the engine to finish shutting the last game down instead
  of failing; the log says how long shutting down took and how each session ended (closed by the
  user, cancelled, closed by the game, engine error), with the game's version, the renderer and
  the connected controllers.
- **Keyboard in games (engine 0062).** A connected controller took player 1 and the keyboard did
  nothing. Player 1 now follows the device used last: a game key gives it the keyboard layout, a
  button or stick on the player-1 controller gives it back. A second player's controller never
  takes player 1.
- **Duplicate controllers (engine 0062).** One Xbox controller appeared twice ("Xbox 360
  Controller" and "Xbox Series X Controller", XInput and Windows.Gaming.Input). The engine keeps
  XInput only; NEXUS also drops such a copy an older engine reports. Two real controllers of the
  same model stay two.
- **Save safety.** From Lichii build-457 (cherry-picked, engine 0063-0065): cached file handles
  are closed or reopened when a game replaces a save file (on Linux the writes went to the
  replaced file), buffered save write failures are reported at commit, flush requests are
  honoured. NEXUS backs a game's save up before each session in which it changed (five kept per
  save folder, in Saves › Backups) and announces a second save found outside its game folder.
- **Shaders.** "Start now" also during shader preparation (the game starts, the rest compiles in
  the background); the setting explains both choices; the loading screen shows what the cache
  file really holds.
- **GameBanana.** Mods are found by title ID first: the Ocarina of Time remake (same name as the
  1998 original) gets GameBanana's "(Switch 2)" page; Switch 2 games look for their "(Switch 2)"
  page first and never get a page whose name only partly matches.
- **Controller-first menus.** Menu / Options / + on a game opens its game menu (now with Browse
  Mods); elsewhere the power menu. A + beside the users on Home adds one (the dock's Users button
  is gone). No black title tooltip on game tiles.
- **NEXUS Mii Maker.** Categories as tabs (LB / RB), the Mii always in view; the Switch's own Mii
  Maker stays available from the Miis page.
- **Amiibo.** What is ready and what is missing, at the top of the amiibo page.
- **Multiplayer.** LAN play (local wireless games over the home network, from Lichii) is a
  setting, globally and per game; off by default.
- **Graphics.** An Ultra profile beside Performance, Balanced and Quality (higher only on a
  high-end GPU, at most twice the display, HDR only as the engine's "auto").
- **Performance monitor.** A square shape (one reading per line) beside the strip.

## 0.9.8 — private test build (not released)

- Version history corrected: 0.9.3 is the current private test build, 0.9.8 is in development,
  1.0.0 is a future milestone (VERSIONING.md).
- **Windows: crash at game start fixed (engine).** The shader-cache writer compacted the shader
  file by building a whole new copy in memory; with a 294 MB shared cache and a Switch 2 game
  holding its memory, that failed (std::bad_alloc) and closed NEXUS (20 Nov crash report,
  decoded with the 0.8.1 engine's symbol table). Compaction now streams to the file and is
  skipped, not fatal, when memory is short (engine patch 0049). Not yet run on the PC.

- **Update notices for private builds.** NEXUS reads `LATEST.json` (development branch) besides
  GitHub releases: a newer private test build is announced ("ask the person who gave you NEXUS")
  with no download link, never downloaded or installed, dismissible per version. 0.9.3 itself
  only reads GitHub releases, so 0.9.3 learns of a newer version only from a published release.
- **Build identity:** the NEXUS commit is in About, the start-up log line and RELEASE.json.
- **Packages identified from their content record.** An update NSP was taken for a base game
  (an update's program carries the base game's ID); the package's .cnmt now decides base game,
  update or DLC. Switch 2 IDs (04…) recognised in file names. Only the newest added update
  applies; older ones are switched off and kept; the same update under another name is refused.
- **Games outside the NEXUS folder.** The games folder is now `%USERPROFILE%\Games\NEXUS`
  (Linux and Steam Deck: `~/Games/NEXUS`), changeable in Settings › Game library; the NEXUS
  folder's own Games is still scanned. Games left in an older NEXUS folder are offered once:
  copy them (verified; originals kept; nothing overwritten), use them where they are, or leave
  them.

- **GameBanana browser, full screen.** Cards with each mod's picture, search, more results as
  you scroll; a page per mod with its screenshots, version, category, downloads, description,
  what it requires (with links) and **every file to choose from** (not just the first).
  Installed mods are marked. Controller, keyboard and mouse.
- **RAR and 7z mods install** (GameBanana and Import): unpacked in memory and checked exactly like
  ZIP mods (nothing outside the mod, no links, nothing for another game, nothing overwritten,
  nothing run). 7z: stored, LZMA, LZMA2 and Deflate; encrypted archives and other methods are
  refused with a message. Tested with archives built by the tests, not with real GameBanana
  downloads.
- **Discord Rich Presence on by default** (Settings › General › Discord to turn it off): the
  NEXUS Discord application is built in; "In NEXUS" with the logo on Home, the game's title
  while playing (its cover when NEXUS found it in the online title database, otherwise the
  logo), "Paused" on Home during a game, "stopped unexpectedly" for 20 s after a crash or failed
  start, cleared when NEXUS closes. Reconnects when Discord restarts. Not tested with the real
  Discord app.

- **Profiles:** the profile page no longer counts play sessions; play time per game shows only
  play time and last played. Settings › Users shows the users as icons with a round **+** beside
  them while there are fewer than eight; with eight the + goes and the note says so.
- **Profile icons:** "All console icons" is an evenly spaced grid (icons no longer overlap), and
  the A–F groups made from hexadecimal file names are gone; such icons are named "Console icon".

- **Players (local multiplayer).** Controllers opens on Switch-style player slots with player
  lights: a slot per player plus one to add the next. Choose a controller for each slot with
  the D-pad, keyboard or mouse; one controller plays one player (taking another player's
  controller swaps the two); removing a player moves the later ones up. During a game (Home ›
  **Players** on the paused-game banner) changes reach the game at once, and when the game
  asks for players (as Mario Kart does for multiplayer) NEXUS shows how many and offers no more
  slots than that (engine patch 0050). Controllers connected mid-game can be assigned; they are
  remembered by GUID and position until their serial number can be read, then become one
  entry. Tested with the test engine only, not with real controllers or games.
- **Controllers screen keeps the first button press.** Pressing a button on another controller
  redrew the whole screen and swallowed the press (and could move focus); now only the
  highlight changes.

- **Home pauses the game.** NEXUS Home now stops the emulation where it is (engine pause) and
  Resume continues from there; "Keep the game running (muted)" stays available in Settings ›
  Playing games. Existing installs move from the old default to Pause once.
- **Steam Deck Gaming Mode: one window at a time.** While the game is in front, NEXUS takes its
  own window away; Home, Resume's opposite and the end of the game bring it back. Steam no longer
  shows NEXUS and the game as two windows to switch between, and the next game starts from a
  normal NEXUS. Desktop Mode and other desktops are unchanged. Not yet tried on a Deck.

- **Closing a game is never a crash.** When you close the game (Close game, the quit
  combination) and the engine reports an error while shutting down, NEXUS logs it and returns to
  Home normally: no crash dialog, play time kept, Discord not told "stopped unexpectedly". A game
  that fails to start is still reported.

- **Recording on Linux and the Steam Deck.** NEXUS records the game window with FFmpeg: VA-API
  hardware encoding (AMD including the Steam Deck, Intel), NVENC on NVIDIA, x264 otherwise; the
  sound output through PulseAudio/PipeWire; crash-safe fragmented MP4 like on Windows. The
  engine gives NEXUS the game's X11 window (engine patch 0051; on a Wayland desktop the game
  uses XWayland while recording is on). FFmpeg is not bundled: the system's is used, or one in
  NEXUS's Tools/ffmpeg folder. Tested here by recording a real X11 window under Xvfb with x264;
  VA-API and the Steam Deck are untested.
- **Recording from a controller.** Tap the Share / Capture button for a screenshot, hold it for
  a moment to start or stop a recording (engine patch 0052). On a Steam Deck, which has no
  capture button, R4 does the same by default (Settings › Playing games).
- **Disk space.** A recording does not start with less than 2 GB free, warns at 3 GB and stops,
  saved, at 1 GB.

- **Performance monitor redesign.** Docked at the top or bottom, or a floating box you place
  anywhere on the picture (drag it in Settings' preview, or in the game on Windows; it keeps its
  place through resizes and F11). Detail: compact (frame rate), standard (your readings) or
  detailed (adds average FPS, 1% low and a frame-time graph from the engine's real frame times,
  engine patch 0053). Minimise to the frame rate with a double-click. New readings: docked or
  handheld, resolution, upscaling and enhancements (from what the engine was started with),
  game title, NEXUS version. Unmeasured values stay N/A. The settings preview no longer freezes
  after a change.

- **Steam: NEXUS's small icon.** Steam takes a non-Steam entry's small square icon from the
  entry itself, not from the artwork folder, so a NEXUS entry added by hand had none. Add
  artwork now also fills that empty field for NEXUS's own entries (Steam closed; the list is
  backed up and checked; an icon you chose is kept).
- **Games in Steam.** A game's General settings (Linux, Steam Deck) has Add to Steam: its own
  entry with the game's name and icon, which starts NEXUS straight into the game (`--game`), or
  hands the game to a NEXUS that is already open. Added once; NEXUS's artwork never goes onto a
  game's entry. Moving NEXUS to a new AppImage also updates game entries.
- **Artwork for games known from an update or DLC** is looked up by the base game's Title ID
  (an update's own ID has no game artwork in the databases).

- **Shaders not loaded after a crash.** When a start ends while the engine builds a game's saved
  pipelines, the engine leaves a marker and skips them at the next start (clearing the marker
  once a start gets through). A game that keeps crashing there never used its cache and NEXUS
  did not say why: Shader management and the game's information now show it, and Shader
  management can let the next start load them again.

- **The Switch's own Mii Maker.** A user's Miis page has Open the Mii Maker: the firmware's real
  editor with Miis in 3D (engine patch 0054; it needs the Switch firmware you added to NEXUS).
  It shows that user's Miis, and when it closes, its Miis become that user's (edits, new and
  deleted Miis; the previous collection is backed up). No play time is counted. The field editor
  stays for people without firmware. Not yet tried with real firmware.

- **Amiibo: what it does in games.** An amiibo's menu has What it does in games: the Switch games
  that use it and what it unlocks or saves there (from the open amiibo database, kept for offline
  use), with the games in your library first.

- **Builds for this update: Windows AMD64, Linux AMD64 (AppImage, tar.gz; the Steam Deck uses
  the AppImage).** Linux ARM64 builds are paused; macOS and ARM64 are research only
  (`docs/research/MACOS_ARM64.md`). The tar.gz now has the icon and `add-to-menu.sh`, which adds
  NEXUS to your own applications menu (one file in `~/.local/share/applications`).

- **Discord Rich Presence, finished.** NEXUS talks only to the Discord desktop app on the same
  computer (Rich Presence over its local connection): no bot, no server messages, no account or
  token. It shows "In NEXUS" on Home, the game's title while it runs (with its cover when NEXUS
  knows a public one), "Paused (NEXUS Home)", a short notice if a game stopped unexpectedly,
  switches to a new game at once, and clears when the game ends, when you turn it off and when
  NEXUS exits. Settings › General › Discord keeps the switch, the idle and cover options and the
  application ID (a public number; NEXUS has its own built in). Tested against a stand-in
  Discord; not with the real Discord app.

- **Download selector on release pages.** A release page opens with *Choose your download*:
  Windows AMD64 (ZIP) and Linux AMD64 (AppImage, recommended and for the Steam Deck, or tar.gz),
  each with its own download button, the version and the commit every package was built from.
  `downloads.json` lists every file with its SHA-256. No PGO variants. A page is refused when a
  package is missing or the packages come from different commits. Checked with stand-in
  packages; no release was published.

- **Engine fixes from Lichii and Fritchii (engine patches 0056-0059).** A game saving to a full
  disk is told the save failed, instead of being told it succeeded while the file stayed empty
  (which could lose the previous save); only real user-ID folders count as leftover profiles, so
  a failed scan can no longer remove save folders; a timer event whose owner is gone no longer
  makes the timer spin; a CPU rounding fallback uses the right rounding mode. Credits and original
  commits in `docs/research/UPSTREAM.md`. Built by CI; not yet run with games.

- **Keyboard and mouse, PC-style (Settings › Keyboard & mouse).** W A S D move, the mouse turns
  the camera, the mouse buttons and keys press the Switch buttons (E = A, Space = B, F = X, R = Y,
  Q/C = L/R, right/left click = ZL/ZR, Left Ctrl walks, Left Shift = left stick click, the wheel
  works as a button). Mouse look always on (Esc or Alt frees the cursor, a click takes it back),
  toggled with F8, or while the right button is held; horizontal and vertical sensitivity,
  invert, smoothing. A free cursor touches the screen. Every binding can be changed by pressing
  the key or button (or chosen from a list with a controller); keys used twice or taken by NEXUS
  shortcuts are shown; Restore default controls; named profiles with import and export; a game
  can use a profile of its own (Game Settings › Controls). Keyboard and mouse are Player 1 when no
  controller is, or always with an option (controllers then start at Player 2). The engine
  captures the mouse while the game window has focus and releases it when focus is lost (engine
  patch 0055). The mouse camera drives the right stick, so the turning speed depends on each game.
  **Not yet tried with a game or on the Steam Deck / PC.**

- **Library groups.** All Software has a row of groups: All, Favourites and your own groups (the
  same folders as on Home). New group makes one; a game's Options › Organise adds it to a group,
  moves it or removes it; a group's Options (or right-click) renames or deletes it. Deleting a
  group never removes a game, its saves or its files.
- **Profile icons checked.** Every icon of the bundled pack was looked at in its folder: all are
  in the right franchise; nothing moved.

- **Glass bottom bar.** Settings › Appearance › Glass bottom bar: the bar along the bottom (and
  Home's shortcut bar in Classic) as frosted glass over your background, with a transparency
  slider; never fully clear, labels keep a shadow. Per user, off by default.

## 0.9.3 — private test build

- **Account page and Home account indicator no longer go blank.** They waited for the count of
  unsent changes, which waited behind a running synchronisation (a slow one runs past a minute;
  on 24 Nov the PC's never finished before NEXUS was closed). The count is now worked out in the
  background; pictures are no longer read and hashed on every status request, and no lock is
  held while a picture is sent.
- **Odd Chinese-named folder next to NEXUS.exe (Windows):** it was NEXUS's own WebView2 data path
  passed to Windows damaged (the name decodes to `…sers\tmill\AppData\Roaming…`). The path is
  now kept alive for the whole call and also given through WebView2's own setting; the folder,
  which held only the interface's browser cache, is removed at start (only a folder whose name
  decodes to a path and that holds nothing but WebView2's cache).
- **Controller input in menus is sturdier:** an error while handling one press can no longer stop
  the menus reading the controller until restart; controllers that report the D-pad as a hat
  axis (no standard mapping) navigate; the log records each controller and its first presses.
  The D-pad report on Tom's PC is not yet reproduced.
- **D-pad fallback on Windows:** NEXUS reads the D-pad of XInput (Xbox-type) controllers itself
  while its window is in front and no game is shown. If WebView2 reports the controller but never
  its D-pad, the menus use NEXUS's reading instead (logged once); as soon as WebView2 reports a
  D-pad press, the fallback stops, so no press is acted on twice. Not yet tried on Tom's PC.
- **Save conflicts show which copy is further ahead:** each device's play time and last play for
  that game, and "looks further ahead" when one copy has both more play time and the later save.
  The choice no longer starts on "Keep this device's": the first button is "Decide later", so a
  stray press cannot keep an older save over a more advanced one. (Nothing was ever overwritten
  without a choice; the one not kept is backed up first.)
- **Shader import no longer empties a game's start-up shaders:** importing another device's cache
  also added its lists of the shaders each session used; the engine keeps the 16 newest sessions
  and deleted this device's own lists, so its pipelines stopped being built at start (about 5,000
  to 0). A game that has its own lists keeps them; the archive's shaders are still added. The
  import report gives the game's real shader count before and after. **Undo the last import**
  (Import Shader Data) puts back the data from the backup made before the import.
- **Texture quality now really applies (0.9.2 defect):** 0.9.2's setting was never written for
  the engine (its engine key was missing from NEXUS's list of engine options, so it was dropped
  silently); every game ran with the engine's default (BC3, which is Medium). Now High
  (uncompressed) applies to games not played before 0.9.2, Medium to those that were, as 0.9.2
  intended. High uses more graphics memory; Medium or Low can be chosen per game.
- **Joy-Con Compatibility** (Settings › Emulation › Controls): Enabled (default, as before) or
  Disabled. Disabled turns off only NEXUS's own Joy-Con handling: the engine's Joy-Con driver and
  SDL's direct Joy-Con support, and the menus ignore Joy-Cons read directly, so Joy-Cons managed
  by other software (Steam on the Deck, joycond, a Joy-Con tool on Windows) are not read twice.
  That software is never stopped, changed or looked for. Takes full effect after NEXUS restarts.
  Not tested with real Joy-Cons.
- **Discord Rich Presence** (Settings › General › Discord), off by default: while a game runs,
  "Playing NEXUS" with the game's real title and time played; optionally "In NEXUS" on Home.
  Turning it off clears it at once; it is cleared when a game ends, so games started outside
  NEXUS are still detected by Discord as before. Talks only to the Discord app on this computer
  (Windows named pipe; Linux socket, including Flatpak and Snap Discord on a Steam Deck). Needs a
  Discord application ID (a public number; none is built in yet). Discord shows the
  application's registered name and only uploaded images or public URLs, so local game artwork
  cannot appear. Tested against a stand-in Discord, not the real app.
- **GameBanana mods** (a game's Mods: Installed / Browse GameBanana / Import tabs): search the
  game's mods on gamebanana.com, see a mod's files and install a ZIP file. Installs go through the
  same checks as Import (whole archive checked first: nothing outside the mod, no links, nothing
  for another game, nothing overwritten, the game's own files never changed); downloads only over
  https from GameBanana (redirects too), GameBanana's MD5 checked, size limited, nothing run.
  7z/RAR files: download, extract and Import. Where a mod came from is kept with it
  (`.nexus-source.json`). Reference: SimpleModDownloader by PoloNX (GPL-3.0); NEXUS's own code.
  Tested against a stand-in GameBanana, not the live site (no network here).
- **`Customisations/` folder** in the NEXUS folder (Windows and Linux), kept on updates (an update
  only adds files it lacks). Nothing reads it yet; no Customisation Studio in 0.9.3.

## 0.9.2 — test build (not released)

- **Game artwork sync fixed:** a game's custom pictures are now their own account item, merged
  picture by picture (newer wins, older never replaces newer, replaced ones backed up). Before, a
  waiting conflict about the game's other details held the PC's cover back from the Deck for good.
- **Texture quality** (Graphics, global and per game): High (uncompressed), Medium (BC3), Low (BC1)
  — Lichii's "ASTC Recompression Method". High by default; games already played keep Medium, what
  they ran with. Switch 2 games on the Deck stay at Medium whatever is chosen (engine safety).
- **Ocarina of Time:** *Full resolution* switch (the engine's Max Resolution patch; off = the game's
  own dynamic resolution, for GPU-limited moments on the Deck). Cloth follows the game below 60 fps
  (Lichii #2313).
- **Frame generation:** the built-in method is now Lichii Optical Flow with Lichii's newer
  coarse-to-fine matcher (#1633, #2386); it runs on any Vulkan GPU, the Steam Deck included.
- **Steam Deck artwork:** new NEXUS artwork for Steam (library tile, wide tile, header, logo,
  icon) with NEXUS's Joy-Con emblem and wordmark on the dark-and-red background; NEXUS replaces artwork it put there earlier at every start
  (never the user's own), and can point its Steam entry at a new version's AppImage instead of
  leaving a broken entry or making a second one.
- Research: frame generation (Lichii, Eglantine), graphics quality, Android feasibility.

## 0.8.1 — test build (not released)

- **Deleting a save really deletes it.** Synchronisation used to reinstall the account's copy
  of a deleted save, so games still offered Continue. The deletion now reaches the account;
  other devices ask before deleting their copy. The dialog names the user and game, offers to
  delete the game's device save too, and old copies in the engine's own folder layout are removed.
  Backed up first; refused while that user is playing. Tested automatically; not yet on a Deck.
- **Switch 2 movies (AV1) can be switched off** (Emulation settings › Advanced, also per game),
  to tell whether Ocarina of Time's black screen on the Deck comes from movie decoding. The engine
  log now records each movie's format and decode times (engine patch 0045).
- **Memory message for Switch 2 games:** on a Steam Deck it explains that 12 GB is required and set
  automatically, that it is not 12 GB of RAM, and why the Deck shows ~14 GB, once per game, instead
  of a warning at every start. A real warning remains below 12 GB of RAM.
- **Mii Creator (new):** each user has their own Miis (Settings › Users › a user › Miis): create,
  edit, delete, choose the default; works with a controller. Stored in the Switch's Mii format and
  written to the engine's Mii database when that user starts a game (default first), so games that
  use Miis list them. Byte-identical with the engine's own Mii code (test). Import from a
  MiiDatabase.dat. Not yet confirmed in a real game.
- **Amiibo:** NEXUS no longer creates amiibo (the Amiibo Creator and copying a virtual amiibo are
  gone): import dumps of amiibo you own. Virtual amiibo made by earlier versions keep working and
  can be removed. When a game scans, the playing user's amiibo (and unassigned ones) are listed;
  other users' are one step away.
- **Per-game frame rate (FPS unlock):** game settings › Frame Rate. Only real engine support is
  offered: Ocarina of Time 30–240 with the built-in FPS Unlock (above 60 experimental), Mario
  Kart World and Hyrule Warriors' own modes; other games show why not (a Switch 1 game needs a
  frame-rate mod, which NEXUS never installs). Game default restores the original behaviour.
- **Steam Deck Desktop Mode buttons:** L1/R1 switch tabs, Y opens options, L4 goes Home, no
  double presses with a controller; a tip explains that X is Steam's keyboard there.
- CI: an interface test that waited for ever on "Who's playing?" fixed; each test has a limit.

## 0.8.0 — in development (not released)

- **Linux and Steam Deck (built and tested by CI, not released):** one AMD64 build for every
  AMD64 Linux PC and the Steam Deck, plus ARM64; each as an AppImage (everything inside) and a
  tar.gz (uses the system's WebKitGTK 4.1). Gaming Mode is detected: full screen, no window
  decoration, F11 off. Linux updates are announced, with a link to the release page.
  See docs/LINUX.md. Not yet tested on a Steam Deck. Known issue: Switch 2 games' AV1 movies
  do not play on Linux yet (the Linux engine has no AV1 decoder).
- **Game saves sync between devices (NEXUS Account):** two-way, per game and user, with content
  hashes, versions and the sending device; unchanged saves are not re-sent; a newer save is never
  overwritten; both sides changed = a conflict the user resolves; the replaced save is backed up
  first; received saves are verified before use; works offline and catches up later; never blocks
  start-up or a game. Status in *NEXUS Account › Game saves*. Tested against a simulated GitHub
  (Windows ↔ Deck scenario); not yet tested between two real devices.
- **First start offers** Sign in with a NEXUS account / Create one / Continue with a local profile,
  so no throwaway profile is needed. A temporary local profile can be removed later ("Only on
  this device" or "Remove from account too"); its saves are archived, never deleted, and sync no
  longer brings it back.
- **Typing on the Steam Deck:** text fields open the Steam keyboard (falls back to NEXUS's
  controller keyboard) on a Deck or in Gaming Mode, also when the Deck's controls act as mouse
  and keyboard. *Settings › General › Typing* chooses. Not tested on a Deck.
- **Interface sounds on Linux:** the AppImage now carries the GStreamer plugins Web Audio needs and
  allows autoplay; CI records the start-up sound from a PulseAudio sink. Not tested on a Deck.
- **Steam:** NEXUS offers once to add itself to the app menu, which is what Steam's "Add a
  Non-Steam Game" lists (a downloaded AppImage is not there); then once to add its artwork
  (NEXUS wordmark only) to its Steam shortcut. NEXUS never adds or edits Steam shortcuts.
- **Steam Deck preset for Switch 2 games** (applied once per game on first start when nothing is
  set): 810p, FSR 1, low GPU accuracy, background shaders, 30 fps cap. The 12 GB memory layout is no
  longer refused for Switch 2 games. Not measured on a Deck.
- **Import Shader Data… / Export Shader Data…** in each game's right-click menu: export to a ZIP
  (shader pack + a description naming the game, format and checksums); import from a ZIP (NEXUS
  exports and original NEXUS-engine-family caches, recognised by header; other formats reported
  with the reason, nothing invented) or from another device linked by Device Linking (directly on
  the local network, never through the account). Background job with progress, backup first,
  only new entries added, the source never changed. Background shader compilation can use fewer
  threads ("Reduced", engine patch 0041).
- **Navigation:** Home screen and Themes merged into *Personalisation*; shortcuts to Shaders,
  Performance and Graphics removed from the dock (still in Settings); Home has no "Games" or "Recently played" section any more (Windows and Linux: one
  interface): the tabs above the game row and the Recently played card (Cards/Grid) are gone; the
  game row is newest first and ends with All Software. With favourites or own pages, the first tab
  is "Home". Recent-play data is kept (sorting, profile page). Clicking a profile opens it;
  "Play as" switches. The red expanding selection ring is now a quiet white/black ring.
- Test downloads: each file on its own; the CI bundles that unpacked to `out/` with both Linux
  files are renamed `zz-release-bundle-…-not-a-download`.
- Fixed: deleting a profile could hang NEXUS; Enter in the delete dialog cancelled instead of
  deleting; the name had to match in capitals ("Mins" now deletes "MiNS").
- **Emulated memory (DRAM) for Switch 2 games** now shows "12 GB (set by the engine)" in the
  game's settings: the engine always gives a Switch 2 game 12 GB when it recognises it, whatever
  the setting, so the choice changed nothing (a PC run at "4 GB" and at "12 GB" gave the same
  frame rate). Engine patch 0042 keeps NEXUS's title ID as a fallback for that recognition; the
  user's PC shows it already works, so 0042 is a safety net, not the black-screen fix.
- Controller fixes found by a new controller-only sweep of every Home shortcut and settings
  category at the Deck's 1280×800: Right on a settings category now goes into the panel (it went
  to the search box), and Down past a short panel's last row no longer jumps into the category list.
- **Frame generation shows the truth:** while a game runs, NEXUS shows whether frame generation
  is really running or why not (engine patch 0033). The built-in method is named for what it is,
  NEXUS's optical-flow interpolation on any Vulkan GPU, instead of "AMD FSR 3".
- **NVIDIA Smooth Motion on Linux** as a frame generation method, offered only where the NVIDIA
  driver (575+), an RTX 40/50 card and the driver's layer are found; NEXUS asks the driver for it
  and shows it as requested (the driver does not report back). Not tested on an RTX card.
- Linux: graphics cards and displays are detected (sysfs); DLSS and FSR 4 are Windows-only.
- **Switch 2 Pro Controller over USB (experimental):** SDL 3.4.20 with libusb from Lichii
  build-341 (engine patches 0031/0032). On Linux it needs a udev rule the user installs (shipped,
  never installed by NEXUS). Not tested with the controller.
- **Switch 1 fixes from Lichii build-341** (engine patches 0034-0038): dynarmic invalidation race,
  slope depth bias at higher resolutions, VP9 video, Switch Sports black water.
- **Game menu with a controller on Home:** X (the Search button) on a game opens the same menu
  as a right-click (Options/Y and keyboard X still work); also from the Cards/Grid details panel.
  X elsewhere on Home still opens the Library search.
- **OOT Launch**, a second startup animation (*Settings › General › Startup animation*): red
  power-on, a pixel emblem changing colour, a white shield becoming a green-and-gold "40TH
  ANNIVERSARY" crest over a triangle mosaic, white and gold flashes, then Home, which keeps the
  gold pattern as its background. Drawn by NEXUS with its own synthesised sound; no Nintendo
  artwork, characters, logos or audio. The standard animation stays the default.
- **Restore defaults:** every setting has a small restore button once it differs from its
  default (controller: Options on the setting); *Reset all settings* and *Restore all keybinds*
  ask first and say what is kept. Users, saves, games, keys, firmware, the GitHub connection,
  library folders and per-game settings are never reset.
- **On-screen keyboard** after the Steam Deck's, for every text field: opens when a field is
  chosen with a controller (A, or the Search button), never with the mouse or a physical keyboard.
- **Search in a game's settings**, with *This game* / *Global* labels and *Only this game's*.
- Fixed: typing H, X, Q or E in the settings search (and in e-mail and password fields) went
  Home, opened Options or switched tabs.
- **GitHub stays connected.** NEXUS signed out of GitHub about eight hours after each sign-in:
  GitHub's sign-ins now last eight hours and come with a refresh token that NEXUS threw away.
  NEXUS now keeps it (encrypted with Windows data protection) and renews the sign-in by itself;
  only *Disconnect* or revoking NEXUS on GitHub ends it, never a network problem. Connect once
  more after updating. The account panel shows the connection on its own (Connected, Reconnecting,
  Authentication expired, Temporary connection problem, …) with *Synchronise now*, *Test
  connection*, *Reconnect* and *Disconnect*.
- **Settings regrouped** (General, Personalisation, Games, Controllers, Graphics & performance,
  Accounts & cloud, Advanced, About) with a **search box**, a *Changed* mark on settings that
  differ from the default, and *Advanced* sections for rarely used options. New panels: General,
  Shader management, About NEXUS. No setting or value was removed or reset (docs/SETTINGS.md).
- **Faster start without the startup animation:** Home in 147 ms instead of 235 ms after the
  interface loads (measured, Linux test build); the game list arrives with the first answer.
  The startup log records when Home became usable, the library, the account and the first sync.
- **NEXUS Engine 0.8.0 on Lichii build 177** (was build 160): 87 upstream engine changes, among
  them updates no longer applied over NUP programs (a likely cause of Ocarina of Time staying
  black after a save loads), Switch 2 GPU-service waits that could never end, faster x86-64 code
  generation, GPU split and buffer-cache work, memory reuse and Windows commit-limit handling.
  The NEXUS host patches were re-applied on top; the yuzu project's copyright notices that
  Lichii removed are kept. Not yet tested with games.
- Starting a Switch 2 game on a PC with less than 16 GB of RAM shows a warning (as Lichii #1478 does).
- The optimiser keeps Switch 2 games on the engine's tested settings (reactive flushing on,
  conservative video memory, no scaling above 1x), and each Switch 2 session logs the settings
  and update files it started with.
- Windows: NEXUS no longer sometimes starts without a window; starting it again brings the running
  window forward. The performance bar appears without pressing F11.
- Controller: close a game kept on Home from its Options menu, the Power menu or the Home banner.
  Fixed Home trapping the controller when pressed during the loading screen's fade, and the loading
  screen waiting forever when a game started quickly.
- Shaders are prepared before a game plays (Settings › Game sessions, on by default): NEXUS finds
  the shader programs in the game's own files, and the engine compiles them before the game starts
  (once per game and driver; *Start now* skips). A game's Options menu has *Prepare Shaders Now*.
  See docs/SHADERS.md for what is and is not prepared in advance. Not measured with a game yet.
- A game's shader data can be exported and imported between your own devices (Options menu);
  importing only adds what the device lacks, after checksum and format checks.
- Engine on Lichii build 316 (283 upstream changes, several for Ocarina of Time); games from NSP/XCI
  files now get their control data (NACP).
- Shaders: the loading screen and the performance bar show pipelines ready from the cache, builds
  compiling now, background preparation and new ones this session.
- NEXUS Account: keeps synchronising with a game kept on Home, after sleep and when NEXUS comes to
  the front; a passing GitHub error no longer signs the device out; switching accounts never
  copies one account's data into another without asking.
- Idle: less work with a controller connected and behind a running game (measured, see
  PERFORMANCE.md).
- Engine: the texture cache's host-memory cap now works on Linux too (for 16 GB shared-memory
  handhelds; not tested on one).
- Ocarina of Time closing NEXUS without a message when a save loads (17 Nov): two engine fixes
  Lichii made after build 316 are ported (#2041, a Windows race in the engine's memory tables that
  ends the process with an access violation; #2062, texture cache page-table bookkeeping). Most
  likely cause, not confirmed: no dump existed. **Not yet tested with the game.** See docs/CRASHES.md.
- Crashes are no longer silent: the engine writes a `Host crash` line and `eden_crash.dmp`;
  NEXUS re-enables Windows Error Reporting without its dialog, keeps Go's crash output, and after
  an unexpected close says so at the next start with a crash report (`Logs\crashes`, no keys or
  account details).
- Shader work on the loading screen and in *Prepare Shaders Now* shows the remaining time,
  estimated from measured throughput only ("Calculating remaining time..." until there is enough
  data; "Waiting: no progress" when it stalls; "Shader preparation complete." when done).
- **Loading: the boot shader precache no longer starts over.** When it was skipped with *Start
  now* (or the game closed during it), its work was forgotten, and Ocarina of Time rebuilt 4,671
  programs at every start (82–513 s on the user's PC). The engine now keeps what it built, and the
  next start builds only the rest. The new loading time is not measured yet (docs/PERFORMANCE.md).
- **Controllers are named by model** (vendor and product IDs), not as "Xbox 360 Controller":
  Xbox Series X|S, Xbox One/One S/Elite, DualShock 4, DualSense (Edge), Switch Pro, Joy-Con, Steam
  Deck. Unknown ones get a generic name. Not tested with physical controllers (docs/CONTROLLERS.md).
- **Button prompts follow the controller in use** (Xbox, PlayStation, Nintendo, generic), drawn as
  icons that name the physical button NEXUS reads. They change when another controller is used.
- Controllers connecting or disconnecting are announced by name. A button held while a controller
  reconnects does nothing. The **controller for NEXUS menus** can be chosen per user and is kept
  across restarts.
- **Manage Mods** (a game's Options menu): import a ZIP or folder, switch on or off, remove (to the
  Recycle Bin), details, compatibility with the game's build, conflicts, requirements, and what the
  engine applied at the last start. Mods are layered over the game by the engine; game files are
  never changed. The engine's built-in Ocarina of Time patches are listed for the game build
  they are made for (docs/MODS.md).
- **Lossless Scaling setup**: finds Steam from the registry and every Steam library (any drive),
  finds Lossless Scaling's folder from its app manifest, and checks Lossless.dll's shaders before
  copying. Identical files are not copied again; a working copy is replaced only when you choose.
  *Locate Lossless Scaling installation…* accepts the app's, a library's or Steam's folder
  (docs/LOSSLESS.md).
- The game menu is grouped (Play; Game: settings, mods, save data, information; Shaders; More…).
- Profile pickers: the selected profile keeps its accent ring; hovering another one only lightens
  it; keyboard and controller focus is a separate outline.
- NEXUS tries WebView2 again when it fails to start (it ended NEXUS once right after a crash). The
  engine's play-time and TAS folders are created (the engine logged errors without them).
- **Crash reports name the engine's functions.** Every build ships the engine's symbol table
  next to the engine (no separate download). It is used only for the exact engine build that
  crashed (docs/CRASHES.md).
- **Shared shader cache:** shaders one NEXUS user's games built are ready for every NEXUS user of
  the PC (`%ProgramData%\NEXUS\ShaderCache`). Only data that works on any graphics card is
  shared; each user's driver-specific files stay theirs. Can be turned off per user; a portable
  NEXUS keeps its own. Tested with the stand-in engine and two NEXUS data folders, **not yet with
  a game on two Windows accounts** (docs/SHADERS.md).
- **Home screen layouts:** Classic (as before), **Cards** (large cards, the selected game's
  picture and details) and **Grid** (games, folders and widgets in a grid, shortcuts down the
  side). Per user:
  - favourites, folders, custom pages (shoulder buttons), games hidden from Home;
  - order: recently played, A–Z, play time, date added, my order;
  - shortcut order and visibility, optional widgets, glass or flat panels;
  - a plain background colour;
  - Restore defaults.
  
  Per game: background and title pictures, display name. After HomeNX's ideas; no HomeNX code or
  assets (docs/HOME.md).

## 0.7.0 — in development (not released)

- **Home goes straight to the Home screen.** The game keeps running in the background (or paused, as chosen); choosing it on Home resumes it at once. The "playing" screen no longer appears over Home when the NEXUS window gets focus.
- **Keys and firmware stay installed across versions.** They are kept in a per-user vault (`%LOCALAPPDATA%\NEXUS\SystemFiles`; Linux `~/.local/share/NEXUS-SystemFiles`) and restored into any copy of NEXUS at start, portable or not; an earlier portable copy next to the new one is found once. Newer files are never replaced by older ones; nothing is deleted or uploaded.
- **HDR output** setting (*Emulation settings › Graphics*): Off, Auto, On, using the engine's native HDR10 output (Lichii #1326, already in the engine); falls back to SDR when the display offers no HDR format. Not tested on an HDR display.
- Ocarina of Time stuck loading: investigated (see docs/COMPATIBILITY.md); not reproduced, not yet fixed.
- Knowledge base: CLAUDE.md, docs/DEVELOPMENT_NOTES.md, COMPATIBILITY.md, REGRESSION_HISTORY.md, research/LICHII.md, research/FRITCHII.md, benchmark method in PERFORMANCE.md.

## 0.6.0 — test build (pre-release)

0.5.0 was never released; its changes below ship in 0.6.0 together with:

- **NEXUS Account with GitHub** (sign in with a code at github.com/login/device; synchronisation through a private Gist in the user's own GitHub account; no NEXUS server). Play time synchronises (each device's time, added up). Automatic synchronisation when a game closes. The self-hosted account service (`app/accountd`) remains for advanced use.
- **Home is Shift+H** (H alone goes to the game; existing installations moved from H).
- **Controller hot-plug** during a game (NEXUS Engine 0.7.0, patch 0017).
- **Keyboard focus** stays with a game drawn in the NEXUS window (patch 0017).
- **F11** no longer gets stuck (atomic full-screen state; every press counted).
- **Cancel** on the loading screen stops at once; *Who's playing?* has a Cancel button.
- **Launch animation** on the game's Home icon, then the loading screen.
- **Correct play time** (hours and minutes) per game and user.
- Published as a pre-release (`<!-- nexus:prerelease -->` in the release notes).

## 0.5.0 — not released (included in 0.6.0)

- **Import Save from ZIP:** saves from any compatible source; nested folders, several saves per archive, a preview with per-save selection, progress, all-or-nothing import with backups; unsafe archives are refused (paths outside the target, links, passwords, unusual compression ratios, damage) with an explanation of what to change. The Lichii-specific import source is removed.
- No other emulator names in the interface; acknowledgements are in *Settings › System › Legal* and the Licences folder (its README was out of date and is corrected).
- **Graphics card:** on PCs with two GPUs, games run on the dedicated card (NEXUS chooses the Vulkan device instead of the engine's index 0); *Integrated graphics* is an option. Known problem Vulkan layers (Overwolf) are reported.
- **Android (source only, not released):** the shared core runs on Android arm64 (`StartCore`, dlopen engine host, readiness check, lifecycle, thermal and memory handling); the Android app (`android/`) with WebView interface, device detection, storage access and on-screen controller; CI builds and tests it and starts it on an emulator. The NEXUS Engine is not built for Android yet, so games cannot run there. See docs/ANDROID.md.
- **One window:** games are drawn inside the NEXUS window instead of a window of their own (NEXUS Engine 0.6.0, patch 0016). F11 makes the NEXUS window full screen and restores its previous size and position; the performance monitor and REC indicator follow the NEXUS window and hide when it is minimised or behind another window. *Settings › Game sessions › Game window* can return to a separate window. Not yet tested with a real game on Windows.
- **Home key H** works for keyboard players: the engine's default keyboard layout put the R button on H. Default bindings on NEXUS shortcut keys now move to a free key for the session, with a message; bindings you chose are never changed.
- **Advanced emulation settings** (global and per game): CPU clock and GPU clock (Normal, Boost, Overclock), Synchronise core speed, speed limit 10–1000 % with 50/100/200 % presets and a custom value, multi-core, and emulated memory 4/6/8/10/12 GB. NEXUS refuses a memory layout the PC does not have the memory for.
- **Amiibo:** *Settings › Amiibo* library: import dumps of your own amiibo (checked, copied; the original is unchanged), create NEXUS virtual amiibo from a name (looked up in the open AmiiboAPI database) or an amiibo ID, rename, assign to a user, details, remove; optional user-supplied amiibo keys. When a game scans for an amiibo, NEXUS shows the library and gives the game the one you choose. Virtual amiibo work only in NEXUS and are not authenticated Nintendo amiibo. NEXUS includes no amiibo data or keys.
- **NEXUS Account:** create an account, sign in, link another PC or a Steam Deck with a one-time code that the signed-in device approves, device list with removal, sign-out, password change, recovery code. Synchronises users, library names and choices, NEXUS preferences and the amiibo library (emulation settings optional) between devices: works offline, sends changes later, and asks you when the same item was changed on two devices. *Settings › NEXUS Account*, the cloud icon on Home and in the dock. The account service (`app/accountd`) is included and tested but **not deployed yet**, so accounts cannot be created in this build (docs/ACCOUNTS.md).
- **Amiibo Creator:** search the open amiibo database by name, character or series, or type an ID; display name, character, series, type, user, notes and your own picture; live preview; edit, duplicate and remove; library search and filter. Entries are checked again before a game receives them.
- A game left running in the background is paused after 15 minutes (configurable, or never).
- **Performance overlay redesigned** after the handheld style: a thin translucent strip over the game's picture with coloured labels, large values and small units, scaled to the picture's height; or the frame rate only, in a corner. It now belongs to the window the game is drawn in (not a topmost desktop window): it follows moves, resizes and F11 at once, sits on the picture (not the black bars), and hides when the game is minimised or closed. The REC indicator works the same way. Not yet checked on a real Windows desktop.
- F11 returns a maximised window to maximised.
- Fixed: a game played before NEXUS could read its Title ID (no keys yet, or a NUP package before 0.3.0) appeared twice in a user's play statistics. Play time recorded under the old file-name key is merged into the game after each library scan; different games, regions and editions (other Title IDs) are never merged.
- NEXUS identifies itself as 0.5.0 (VERSION); development builds without a version say 0.5.0-dev.
- NEXUS Account buttons explain why accounts are not available yet instead of doing nothing; the Amiibo Creator reports any problem opening it and logs it.
- Docs: ANDROID, ENGINE_RESEARCH, ACCOUNTS, RELEASES_1.0 (plan); SOURCE_AUDIT and ARCHITECTURE updated.

## 0.4.0 — Windows x64 (preview)

- Screen recording (F12): game window only, game sound and optional microphone, hardware encoding (NVIDIA NVENC, AMD, Intel Quick Sync) with software fallback, fragmented MP4 written safely with recovery after a crash, REC indicator, saved/failed messages, *Settings › Screen recording*. New module `capture/` (`nexus_capture.dll`).
- Screenshots move to Alt+F12 (migrated from F12); shortcuts accept Ctrl/Alt/Shift.
- Home keeps the game running in the background (muted, input blocked by the engine), with a green indicator and Resume; *Pause the game* is an option. NEXUS Engine 0.5.0 (patch 0015).
- Save import from Lichii's save folder (read only, backup before replacing).
- The upstream game-list cache is no longer read and is removed from NEXUS's engine data.
- Interface idle CPU on Home from 5.3 % to 0.3 % of a core, Library from 12.3 % to 0.4 % (docs/PERFORMANCE.md).
- Appearance page always shows the current theme and accent.
- `NEXUS.exe` version information: CompanyName "Nexus Development" (metadata only; NEXUS is not code-signed, docs/SIGNING.md).
- Release page: Windows download table generated from the built ZIP with its SHA-256; the published download is downloaded again and checked, or the release returns to draft.
- Docs: SOURCE_AUDIT, ARCHITECTURE, PERFORMANCE, SIGNING, mobile research (replaced by ANDROID in 0.5.0).
- Release notes: [docs/releases/v0.4.0.md](docs/releases/v0.4.0.md).

## 0.3.0 — Windows x64 (preview)

- NEXUS Engine 0.4.0: upstream Lichii build-160 (30 commits: Ocarina of Time guard-house freeze fix, Vulkan pipeline/memory fixes, shader and CPU performance work, stability fixes) + patch 0014.
- Fixed: the controller Home button opened the game's "return to HOME" prompt and could flicker between the game and NEXUS. The button no longer reaches the game, and one press only ever goes to NEXUS Home.
- Fixed: Switch 2 games in NUP packages (such as the Ocarina of Time remake) had no title or icon from their own files; NEXUS now reads NUP metadata, and NSP/XCI icons are read more tolerantly.
- Compatibility: problems recorded with an older engine are history, not the current status; known engine fixes are named.
- Save Data overhaul: `UserData\Saves\<PLAYER_ID>-<name>\<GAME_ID>-<SHORT>`, read and written by the engine directly; import with player/game identification (folder IDs, Ryujinx metadata), export, backup, restore, delete; one-time migration from 0.2 with a backup first.
- Media tab: screenshots (F12 / controller capture button) with game and date; recordings placed in the Media folder are shown and played.
- F11: fullscreen/window while playing. Smoother loading-to-game transition (the loading screen fades out before the game window appears).
- Controllers: remembered by serial number where available, chosen per user and player, own layouts.
- Game Updates and Mods per game, checked by content; disabled mods passed to the engine.
- NVIDIA DLSS files: detection, consent with NVIDIA's licences, download from NVIDIA's Streamline release, checksum and signature check.
- Automatic NEXUS updates: check, download, SHA-256 check, staged install, rollback if the new version does not start. A read-only access token is needed while the repository is private.
- Removed: importing other emulators' system files and data (Lichii, Eden, Ryujinx …). NEXUS manages its own system files.
- Light theme: white background with light-grey panels; selected and hovered states use the accent in both themes.
- Release notes: [docs/releases/v0.3.0.md](docs/releases/v0.3.0.md).

## 0.2.0 — Windows x64 (preview)

- Fixed: a black window with a white frame covered the screen while a game loaded. NEXUS Engine 0.3.0 (patch 0013) keeps the game window hidden until its first frame.
- Loading screen shows real shader-cache progress (count, not an invented percentage).
- NEXUS Home: keyboard key (default H, configurable or off, conflict detection) and controller Home/Guide button; background sessions (muted, no input) with a running indicator, Resume Game and Close Game.
- Performance monitor overlay (FPS, frame time, CPU/GPU use and temperature, VRAM, RAM, RAM speed; N/A when unavailable), global or per game.
- Frame-rate limit for Switch 2 games with presets, "match my display", VSync and speed-limit explanations; detected refresh rates in the hardware panel.
- Platforms: Windows available; Linux and macOS planned (docs/PLATFORMS.md).
- Release notes: [docs/releases/v0.2.0.md](docs/releases/v0.2.0.md).

## 0.1.0 — Windows x64 (preview)

- Fixed: games failed with "Legacy emulator data or an unfinished import was found…" on PCs with another Switch emulator installed. The NEXUS Engine (0.2.0) now treats its NEXUS-chosen data folder as host-managed.
- NEXUS creates its engine data and configuration itself; NEXUS's own import of other emulators' data (copy only, backup, start fresh, interrupted-import recovery).
- New launch flow: Who's playing? → artwork opening → NEXUS loading screen → game.
- Launch errors in NEXUS's words, with technical details and a diagnostic log.
- docs/ENGINE_SOURCES.md: engine origin, other projects, support status.
- Release notes: [docs/releases/v0.1.0.md](docs/releases/v0.1.0.md).

## 0.0.0 — first public preview (Windows x64)

- NEXUS application with the NEXUS Engine 0.1.0 (Lichii build-150 + NEXUS patches) in one ZIP.
- First-time setup, up to 8 users, profile colour and picture, light and dark themes.
- Controller layouts for all games or per game; game presets.
- Frame generation (FSR 3 / Lossless Scaling), NVIDIA DLSS in place of a game's DLSS, AMD FSR 4 — offered according to the detected graphics card.
- Hardware detection and "Optimise for my device"; readable save folders with export/import; animated wallpapers; 0–200% game volume.
- Release notes: [docs/releases/v0.0.0.md](docs/releases/v0.0.0.md).

## Repository setup

- Initial repository documentation and licensing information.
- README rewritten to describe the current development state and engine limitations.
- Added engine architecture/status documentation.
- Added application and engine versioning policy.
- Added third-party acknowledgement and contribution guidance.

No stable release has been published from this repository yet.
