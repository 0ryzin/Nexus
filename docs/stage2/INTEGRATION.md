# The independent NEXUS engine in the NEXUS application

Status: **in development for NEXUS 0.9.14** (a private testing build). The production engine stays
installed, stays the default, and is the fallback at all times.

## What it is

`engine/nexus` builds `nexus_engine.dll` (Windows) or `nexus_engine.so` (Linux) from
`abi/nexus_engine.cpp`. It is the independent engine behind the same C interface the application
already loads for the production engine: interface version 2, with JSON in and out
(`app/enginehost.go`, `app/NEXUS_ENGINE.md`).
- **Exported:** only the eight functions the application requires (`api_version`, `info`,
  `start`, `status`, `stop`, `set_volume`, `focus`, `suspend`). The optional ones are absent, so
  the application treats them as not supported.
- **Hidden:** everything else (`-Wl,--exclude-libs,ALL`, hidden visibility; CI checks the
  export list).
- **Windows runtime:** the C runtime is linked statically, so the DLL needs no VC++ runtime
  beside it.

## A session

`nexus_engine_start` starts a thread that:
1. Creates its own folders `<dataDir>/independent/sdmc` and `<dataDir>/independent/save`.
2. Opens a 1280×720 window: Win32, or XCB (X11 / XWayland, so the Steam Deck too).
3. Creates a Vulkan device with presentation, NEXUS's renderer and the presenter.
4. Opens the host audio output (PulseAudio / PipeWire, ALSA or WASAPI; silent if none opens).
5. Loads the game:
   - NSP, XCI or NCA with the user's `<dataDir>/keys/prod.keys` (and `title.keys`), read where
     they are;
   - or an NRO, or an ExeFS folder.
6. Runs the guest on the NEXUS recompiler (`NEXUS_CPU=interpreter` chooses the interpreter), in
   real time. The kernel's `pacer` hook sleeps while emulated time is more than 2 ms ahead of the
   wall clock, and drops the lag once the guest is more than 100 ms behind.
7. Presents each frame the display shows, plays guest audio, and reads the keyboard as player
   1's controller.

**Keyboard layout:**
- D-pad: arrows; left stick: I/J/K/L.
- X = A, Z = B, S = X, A = Y.
- Q = L, W = R, 1 = ZL, 2 = ZR.
- Enter = +, Backspace = −.

**Status** (`nexus_engine_status`):
- `starting`, then `running`, then `stopped` when the program exits or the window is closed.
- Or `error`, with a `code` (`window`, `vulkan`, `no-keys`, `keys`, `load`, `format`, `engine`,
  `deadlock`, `present`, `data`) and the `message`. A NEXUS gap (something not implemented) ends
  the session with its message; nothing is skipped silently.
- `frames` counts presented frames. `programId`, `volume` and `suspended` are also reported.

**Volume** is the application's 0–200 % over the whole mix. **Suspend** pauses the guest and
emulated time.

## User data

- The independent engine has its **own save data and SD card**.
- It **reads** the user's keys.
- It **never writes** to the production engine's NAND, saves, settings or shader caches. The
  test `engine_abi` checks that a session creates `independent/save` and no `nand`.
- Saves made with one engine are not seen by the other. Copying saves between them is not
  offered yet.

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
- **ARM64 Linux:** the recompiler is x86-64 only, so the engine runs the interpreter (slower).

## Tested

| What | Where | Result |
|---|---|---|
| The library through the interface: version, info, refusals, a session with NEXUS's guest test program to its exit, own save folder | `test_engine_abi` under Xvfb with lavapipe (here and in CI) | 17/17 |
| The same without a display: ends in `error` with the window reason, no hang | `test_engine_abi` (ctest) | 17/17 |
| Only the interface exported | `nm -D` (CI) | 8 functions |
| The same session under ASan and UBSan | development workspace | clean |

**Not tested yet:**
- the application itself with the independent engine (the Go build needs module downloads that
  are not available in the development workspace; CI builds it);
- Windows at run time (the DLL is compiled by CI);
- a real game.

The CPU, kernel, services, renderer and audio pass their own tests. None of that shows that a
game runs, and no compatibility is claimed.
