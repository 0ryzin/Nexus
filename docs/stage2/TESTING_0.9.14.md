# NEXUS 0.9.14: private testing build

Private: for testing, not published. The commit it was built from is in `RELEASE.json`.

This build contains two engines. The one you know (the production engine) is unchanged and stays the one in use. The new one,
NEXUS's own independent engine, is there for testing until you turn it on.

**Expect most commercial games to stop.** No commercial game has been run on the independent engine before this build. What has
run is an open-source version of Quake, official example programs and NEXUS's own test programs, all with software graphics.
Your tests are the first on a real graphics card.

## Before you start

- To keep this build apart from the NEXUS you use, give it its own data: on Windows, make an empty file `portable.txt` beside
  `NEXUS.exe`; on Linux, start it with `NEXUS_DATA=~/nexus-test` in front. Otherwise it opens your usual library, settings and saves.
- Close NEXUS. Make a copy of your NEXUS data first (Settings shows the folder). NEXUS does not change your saves for this
  build, but this is a test build.
- Update your graphics driver. The independent engine needs Vulkan 1.2.

## Install

**Windows, 64-bit** (`NEXUS-0.9.14-Windows-x64.zip`)

1. Right-click the ZIP, choose **Extract All** and pick a new folder. Do not start NEXUS from inside the ZIP.
2. Open the folder `NEXUS` and start `NEXUS.exe`. Windows may warn about an unknown publisher, because the program is not signed:
   **More info**, then **Run anyway**.
3. To update an older NEXUS instead, close it and extract over its folder. For a first try a new folder is safer: the old
   version stays as it is.

**Linux, 64-bit, and Steam Deck** (`NEXUS-0.9.14-Linux-x86_64.zip`)

1. Extract the ZIP. (Steam Deck: in Desktop Mode, right-click the ZIP, **Extract**.)
2. Start `NEXUS-0.9.14-Linux-x86_64.AppImage`. If it does not start: right-click, **Properties › Permissions › Is executable**, or
   `chmod +x NEXUS-0.9.14-Linux-x86_64.AppImage`. Everything it needs is inside, except the graphics driver.
3. For Gaming Mode: in Steam, **Games › Add a Non-Steam Game**, choose the AppImage. Try it in Desktop Mode first.

**Linux, ARM64** (`NEXUS-0.9.14-Linux-arm64.zip`; not for the Steam Deck)

1. This one is a folder, not an AppImage, and needs WebKitGTK 4.1, GTK 3 and GStreamer from your system, and Ubuntu 24.04, Debian 13 or
   newer: `sudo apt install libwebkit2gtk-4.1-0 gstreamer1.0-plugins-base gstreamer1.0-plugins-good`.
2. Extract the ZIP, open the folder `NEXUS` in it and start `./nexus`. Your data goes to `~/.local/share/NEXUS`, not into the folder.
3. **The NEXUS Engine (the usual one) in it was compiled for ARM64 for the first time since 0.9.8.** It is less tested than on the other
   computers.
4. If the window stays blank, start it with `WEBKIT_DISABLE_DMABUF_RENDERER=1 ./nexus`.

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

- The Windows engine library in this ZIP was built with another compiler (GCC) than the one the automatic Windows tests use
  (Clang). Its own tests passed under Wine, not on Windows itself.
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
