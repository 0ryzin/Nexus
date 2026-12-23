# Readiness of the independent engine for the private 0.9.14 build

The brief's thirteen items (section 10), checked one by one. **Met** means tested through the application itself, with the real
engine library and the project's own guest programs. A subsystem's own tests do not count as proof here. Nothing on this
page was tested with a commercial game, on a graphics card, with a sound device, with a real controller or on a Steam Deck.

State of 23 December 2026. On 23 December the user decided to have the private packages made for their own tests,
with items 1, 4 and 8 as they stand here.

| # | Item | State | Evidence in the integrated application | What is missing |
|---|---|---|---|---|
| 1 | A game is chosen and started through the existing NEXUS interface | **Done, with made-up games** | `independent_engine.py` (library, details page, preparation screen, start) with each of NSP, NSZ, XCI, XCZ, NUP, NCA, NSO and NRO (`independent_formats.sh`, 23 Dec 2026); `native_window.py` in NEXUS's own windows | a real game; NSZ and XCZ made by the usual tools (LOADERS.md) |
| 2 | The independent engine executes it | **Met** | the guest program's own checks and pictures come back through the application; the session names its engine; a whole game, Quake with free data, plays in NEXUS's own windows on Windows and Linux (`native_app.py`, workflow `nexus-homebrew`) | a commercial game |
| 3 | It appears inside NEXUS | **Met** on Windows and Linux (X11, XWayland) | `nexus-window` workflow: WebView2 on Windows; GTK on x86-64 and ARM64 | a Wayland desktop without XWayland |
| 4 | The renderer supports the agreed functions | **Partly** | the guest program's draws; devkitPro's 3D examples (OpenGL through Mesa, SDL2, all nine of deko3d's), which NEXUS did not write (CI job `nexus-homebrew`); everything else only by the renderer's own tests (`test_vk_renderer`, `tests/deko3d`); software Vulkan | the open list in RENDERER.md; any graphics card |
| 5 | AudioRenderer and sound output | **Met** for a guest program | `independent_engine.py`: the game's 1 kHz tone goes through `audren:u` (libnx's own driver in the guest), is heard at the output with the right pitch and loudness, follows the game's volume change, and is silent while paused. The output is a file that takes sound at a device's speed | any sound device; effects and other voices only in `test_audren` |
| 6 | Controllers through NEXUS's input system | **Met** with a virtual controller | `independent_engine.py`: plugged in during the game, listed by NEXUS, button by the user's layout, stick, vibration, unplugged, the keyboard still works | any real controller; motion and several players only in `test_pads`, `test_hid.c` |
| 7 | Keyboard | **Met** | `independent_engine.py`, `native_window.py`: keys reach the game | |
| 8 | The needed xenOS services | **Partly** | the guest program; libnx's clients in `test_ipc`; devkitPro's example programs, all but three of which run to their end (`tests/homebrew/expected.txt`) | the gaps listed in SERVICES.md; which of them a game needs is not known before one runs |
| 9 | Windows through the application | **Met** for a guest program and for Quake | `nexus-window`, Windows job; `nexus-homebrew`, Windows job (Quake for three minutes, SwiftShader) | a real computer; WASAPI with a device |
| 10 | Linux x86-64 with its JIT through the application | **Met** for a guest program and for Quake | `independent_engine.py`, `nexus-window` and `nexus-homebrew` amd64; the session uses the JIT | a Steam Deck |
| 11 | ARM64 Linux | **Met** for a guest program and for Quake | `nexus-window` and `nexus-homebrew`, arm64: the ARM64 JIT on the CI runner's processor | a device with a graphics chip |
| 12 | Saves and user data are preserved | **Met** | `independent_engine.py`: the production engine's save, keys and firmware folders are the same byte for byte after a session; the independent engine's own save folder is made for the user who plays | |
| 13 | The original engine stays as the fallback | **Met** | `independent_engine.py`: the NEXUS Engine is the one in use until the user chooses; Go tests of a missing or damaged library | |

## What to do for the open items

1. Item 1: each file format started from the library by the application's test (CHECKPOINT.md).
2. Items 4 and 8: the open lists in RENDERER.md and SERVICES.md; a first run with the user's own games will tell which gaps matter.

The sound file and the virtual controller are test aids of the engine: `NEXUS_AUDIO=file:<path>` (`audio/sink.h`) and
`NEXUS_TEST_PAD=<path>` (`input/pads_sdl.cpp`). `native_window.py` uses them too, so CI checks both on Windows and ARM64 Linux.
