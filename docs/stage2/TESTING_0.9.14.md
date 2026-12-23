# NEXUS 0.9.14: private testing build of the independent engine

Private: for testing, not published. Built from commit @COMMIT@.

This build contains two engines. The one you know (the production engine) is unchanged and stays the one in use. The new one,
NEXUS's own independent engine, is there for testing until you turn it on.

**Expect most commercial games to stop.** No commercial game has been run on the independent engine before this build. What has
run is an open-source version of Quake, official example programs and NEXUS's own test programs, all with software graphics.
Your tests are the first on a real graphics card.

## Before you start

- Close NEXUS. Make a copy of your NEXUS folder, or at least of its data. NEXUS does not change your saves for this build, but this is a
  test build.
- Update your graphics driver. The independent engine needs Vulkan.

## Install or update

| Computer | File | What to do |
|---|---|---|
| Windows, 64-bit | `NEXUS-0.9.14-Windows-x64.zip` | Extract the whole ZIP into a new folder and start `NEXUS.exe`. To update, extract it over your NEXUS folder. |
| Linux, 64-bit (AMD64) | `NEXUS-0.9.14-Linux-amd64.AppImage` | Make it executable and start it. To update, replace the old file. |
| Linux with WebKitGTK 4.1 | `NEXUS-0.9.14-Linux-amd64.tar.gz` | Extract it and start `nexus`. |
| Linux, ARM64 | `NEXUS-0.9.14-Linux-arm64.AppImage` or `.tar.gz` | The same. Not tested on a device with a graphics chip. |
| Steam Deck | the AMD64 AppImage above | Not tested on a Steam Deck with this engine. |

Each file has a `.sha256` file beside it with its checksum. Everything NEXUS needs is inside, except your graphics driver (with Vulkan 1.2)
and, for the tar.gz, WebKitGTK 4.1.

Your library, users, settings, keys, firmware and saves are kept.

## Turn the independent engine on

1. **Settings › NEXUS Engine › Independent NEXUS engine (testing) › Use the independent engine for games**.
2. Restart NEXUS.
3. Start a game from the library as always.

To go back, turn the same switch off and restart NEXUS. If the engine's files are damaged, NEXUS uses the production engine by itself.

**Go on past what the engine does not have** (below the switch): a game continues when it needs something that is missing,
instead of stopping. Pictures can then be wrong. Start with it off, and turn it on when a game stops.

## Where things are

Everything of the independent engine is in the engine's data folder, in `independent` (Settings › NEXUS Engine › Open engine data folder):

| Folder | What |
|---|---|
| `save` | its own save data. It does not see the production engine's saves, and does not change them. |
| `sdmc` | its SD card. Homebrew looks for its files in `sdmc/switch/<name of the .nro file>/`. |
| `shaders`, `unpacked` | can be deleted at any time while no game runs |
| `reports` | what the last games needed that the engine does not have |

It reads your keys and firmware where they are, and does not change them.

## What to test first

1. A small 2D game, then a larger one. NSP and XCI first, then the compressed forms.
2. Is the picture inside the NEXUS window? Does it follow the window's size, full screen, NEXUS Home and back?
3. Sound: is it there, is it clean, does it stop when you pause?
4. Your controller: buttons, sticks, vibration, plugging in while a game runs.
5. A save: save, close the game, start it again.

**Please send:** the game's name and version, what you saw, your graphics card, and the text under **What the last game needed**
(Settings › NEXUS Engine). Never send keys, firmware or game files.

## Known issues

- Not tested on any real graphics card, sound device, controller, Steam Deck, or with a commercial game.
- Compressed games (NSZ, XCZ) were only tested with files that NEXUS's own test tool made.
- No Switch 2 games. Most NUP packages are for Switch 2.
- No online play and no local wireless.
- Not available with this engine: amiibo, resolution scaling, HDR, frame generation, mods, texture packs. The settings pages
  say so beside each such setting.
- Films in H.265 or VP8 and interlaced films are not shown. H.264 and VP9 films are.
- Picture-edge smoothing of polygons and smooth points are left out.
- On Linux without X11 or XWayland the game opens a window of its own.
- The first minutes of a game can stutter while its shaders are compiled. They are kept for the next time.
