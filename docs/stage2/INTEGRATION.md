# The independent NEXUS engine in the NEXUS application

Status: **in development for NEXUS 0.9.14** (a private testing build). The production engine stays
installed, stays the default, and is the fallback at all times.

## What it is

`engine/nexus` builds `nexus_engine.dll` (Windows) or `nexus_engine.so` (Linux) from
`abi/nexus_engine.cpp` (the interface) and `abi/session.cpp` (a running game). It is the independent engine behind the same C interface the application
already loads for the production engine: interface version 2, with JSON in and out
(`app/enginehost.go`, `app/NEXUS_ENGINE.md`).
- **Exported:** the eight functions the application requires (`api_version`, `info`, `start`, `status`,
  `stop`, `set_volume`, `focus`, `suspend`) and six optional ones (`reveal`, `background`, `screenshot`,
  `window`, `controllers`, `set_controllers`). The others (amiibo, shader preparation, rooms) are absent, so
  the application treats them as not supported.
- **Hidden:** everything else (`-Wl,--exclude-libs,ALL`, hidden visibility; CI checks the
  export list).
- **Windows runtime:** the C runtime is linked statically, so the DLL needs no VC++ runtime
  beside it.

## A session

`nexus_engine_start` starts a thread that:
1. Creates its own folders `<dataDir>/independent/sdmc` and `<dataDir>/independent/save`.
2. Makes the game's window, hidden: **inside the NEXUS window** when the request has `embed` and
   `ownerWindow` (the application's default), else one of its own. Win32, or XCB (X11 / XWayland, so the
   Steam Deck too). It follows the NEXUS window's size and takes the keyboard when that window has it.
3. Creates a Vulkan device with presentation, NEXUS's renderer and the presenter.
4. Opens the host audio output (PulseAudio / PipeWire, ALSA or WASAPI; silent if none opens).
5. Loads the game:
   - NSP, XCI or NCA with the user's `<dataDir>/keys/prod.keys` (and `title.keys`), read where
     they are;
   - or an NRO, or an ExeFS folder.
6. Runs the guest on the NEXUS recompiler (`NEXUS_CPU=interpreter` chooses the interpreter), in
   real time. The kernel's `pacer` hook sleeps while emulated time is more than 2 ms ahead of the
   wall clock, and drops the lag once the guest is more than 100 ms behind.
7. Presents each frame the display shows and plays guest audio.
8. Shows the window once the first frame is drawn and NEXUS has faded its loading screen out
   (`nexus_engine_reveal`, or `revealTimeoutMs`).

**Controllers** (`input/pads.h`, SDL 3.4.20, the production engine's version, so the application's saved
controllers fit both engines):
- Up to eight players, chosen in NEXUS (`controllers`, `nexus_engine_set_controllers` while a game runs).
- Dead zones, calibration, trigger point and vibration per controller: `nexus_engine_set_pad_feel` (before a game starts and
  while it runs) and `nexus_engine_pad_live`, which the calibration page reads (`app/padfeel.go`, `web/padfeel.js`).
- The console's and the picture's settings come from the session file (`horizon::ReadConsoleSettings`): docked, language,
  region, V-Sync, aspect ratio, unsmoothed scaling, anisotropic filtering, speed limit, mono, mute, no sound device. The user who plays comes with the
  request: their save identity, name and picture (`app/consoleavatar.go`). The upscaling filter (nearest, bilinear, bicubic, Lanczos, area; FSR and ScaleForce are shown as
  Lanczos), anti-aliasing (one edge filter for FXAA and SMAA; both in `gpu/vk/picture_filter.h`) and the graphics card
  (`vulkan_device`, the number in the loader's list) are carried out since 23 Dec 2026. Not carried out: resolution scaling, HDR, frame
  generation, texture quality, emulated clocks, memory layout, surround output, exclusive fullscreen. While this engine is
  chosen, the settings pages say so beside each such setting (`app/independentsettings.go`).
  With none chosen, the controller used last is player 1.
- The application's button layout (`buttonMap`) for player 1; `controllerType` for how controllers appear.
- Dead zones, a learnt rest position for each stick, motion sensors, vibration, player lights. A single
  Joy-Con works sideways.

**Keyboard and mouse** (`input/keyboard.h`): the user's bindings from the session's configuration file
(`configFile`, written by `app/kbm.go`) and the `kbm` request: mouse camera, pointer as touch screen, aim
layer. Without a file: arrows, I/J/K/L for the left stick, X = A, Z = B, S = X, A = Y, Q/W = L/R,
1/2 = ZL/ZR, Enter = +, Backspace = −.

**Shortcuts:** `homeKey`, `fullscreenKey`, `screenshotKey`, `recordKey`, the Guide and Share buttons and the
chosen back buttons. A shortcut's key does nothing for the game. Full screen inside NEXUS is NEXUS's own.

**The console's own dialogs** (requests with `dialogs`): when a game opens the software keyboard or an error
message, the status carries the dialog's id (`dialog`). The game's picture is hidden and its input blocked; the
game goes on running, as on a console. The application reads the dialog (`nexus_engine_dialog`), shows it in its
own style with its on-screen keyboard for controllers, and answers (`nexus_engine_dialog_answer`). A text of the
wrong length is refused. The press that closed the dialog is not a press in the game.

**Shaders:** each game's compiled shaders and the driver's pipeline cache are kept in
`<dataDir>/independent/shaders`, read at the start (`loadStage` "shaders", `loadDone` of `loadTotal`) and written
every 30 seconds and at the end. Damaged files, and files of another device, driver or compiler version, are not
used.

**NEXUS Home:** `suspend` pauses the game and hides it; `background` hides it and lets it run without input.

**Status** (`nexus_engine_status`):
- `starting`, then `running`, `stopping` after a stop, then `stopped`; also when the program exits or its
  window, or the NEXUS window, is closed.
- Or `error`, with a `code` (`window`, `vulkan`, `no-keys`, `keys`, `load`, `format`, `engine`,
  `deadlock`, `present`, `data`) and the `message`. A NEXUS gap (something not implemented) ends
  the session with its message; nothing is skipped silently.
- `frames` counts presented frames. Also reported: `programId`, `volume`, `suspended`, `background`, `ready`,
  `shown`, `embedded`, `fullscreen`, the shortcut counters, screenshots, `players` and frame times.

**Volume** is the application's 0–200 % over the whole mix. **Suspend** pauses the guest and
emulated time.

## User data

- The independent engine has its **own save data and SD card**.
- It **reads** the user's keys, firmware (fonts) and Miis.
- It **never writes** to the production engine's NAND, saves, settings or shader caches. The
  test `engine_abi` checks that a session creates `independent/save` and no `nand`.
- The first time a game starts here, the user's save from the production engine is copied in (`importSaves` in the start
  request, `horizon/save_import.cpp`). The production engine's save is only read; a save that is here already is moved to
  `independent/save/set aside`. After that the two engines' saves go their own ways; nothing is copied back.

## In the application

- **Settings › NEXUS Engine** has an "Independent NEXUS engine (testing)" section, shown when
  the NEXUS folder contains `Engine/independent/`.
  - The toggle "Use the independent engine for games" (`emulator.independentEngine`, off by
    default) chooses it.
  - The page shows the build's version and any problem with its files. Each file is checked
    against `engine.json`'s SHA-256, as for other engine builds.
- **Taking effect.** The choice applies when NEXUS starts again. A loaded engine library cannot
  be swapped safely in a running process; this is the same rule as for switching engine builds.
- **`ActiveDir()`** returns `Engine/independent` while the choice is on and the files are
  present. Otherwise it returns the production engine, so removing the folder falls back
  automatically.

## Packaging

- **Windows** (`nexus-build.yml`): the library is built with clang-cl and staged by
  `make_release.py --independent-engine` as `Engine/independent/nexus_engine.dll`, with its own
  `engine.json`. This happens after the production engine is in place and verified, so that
  engine and its checks are unchanged. The fresh-extract check requires the folder and that the
  DLL needs only Windows itself.
- **Linux** (`nexus-linux.yml`): built with clang, XCB required (the build fails without it), and
  libstdc++ linked in. `make_linux.py --independent-engine` stages it as
  `Engine/independent/nexus_engine.so`; the package check requires it.
- **Version:** `engine/nexus/VERSION` (0.1.0), reported by `nexus_engine_info`.
- **ARM64 Linux:** the recompiler has an ARM64 back end (JIT.md).

## Tested

| What | Where | Result |
|---|---|---|
| The library through the interface: version, info, refusals, a session with NEXUS's guest test program to its exit, own save folder | `test_engine_abi` under Xvfb with lavapipe (here and in CI) | 17/17 |
| The same without a display: ends in `error` with the window reason, no hang | `test_engine_abi` (ctest) | 17/17 |
| A game inside another program's window: hidden until revealed, size, keys, mouse, shortcuts, screenshots, Home, stop; read from the screen | `test_engine_game` (Xvfb, lavapipe) with `guest/game_test.c` | 49/49 |
| The window alone: focus, repeats, captured mouse, the outer window closing | `test_window` (Xvfb) | 22/22 |
| Controllers, simulated by SDL's virtual joysticks | `test_pads` | 33/33 |
| Shader and pipeline files: next start, damage, another device | `test_disk_cache` | 18/18 |
| **The real application with the real engine:** a small guest program picked in the library, loading screen, picture inside the window, the user's key bindings, the console's keyboard, NEXUS Home and back, close | `app/tools/uitest/independent_engine.py` (the interface in Chrome on Xvfb, lavapipe) | 13/13 |
| The dialogs in the interface, by keyboard and scripted controller | `app/tools/uitest/game_dialog.py` | 15/15 |
| Only the interface exported | `nm -D` (CI) | 16 functions |
| The same session under ASan and UBSan | development workspace | clean |

**Not tested yet:**
- the application's own window (GTK/WebKitGTK, WebView2) with a game in it: the end-to-end test uses Chrome's
  window in its place;
- Windows at run time (the DLL is compiled by CI);
- real controllers;
- a real game.

The CPU, kernel, services, renderer and audio pass their own tests. None of that shows that a
game runs, and no compatibility is claimed.
