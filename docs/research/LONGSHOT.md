# Longshot — research only (19 Nov 2026), not integrated

**What it is.** A static recompilation of the Switch 2 *Ocarina of Time*: the game's ARM64 code is
translated once into a native x86-64 Windows or Linux program, with parts of the console OS
re-implemented. Not an emulator; it runs only this game, built from the user's own copy. It is a
GPL-3.0-or-later continuation of Hookshot after that project was taken down (team split; most
active developers moved to Longshot). Repository: git.magicbean.dev/MagicBeanDev/Longshot (the
site could not be fetched from here; sources are third-party pages that link to it).

**State.** Pre-release: trackers list v3.0.0-rc.7 (pre-release) for Longshot and v1.0.0-rc.9
(15 Nov 2026) for its launcher, which downloads the builder, checks each file's SHA-256, and builds
from the user's game (reported 30–45 minutes). Reported features: DLSS/DLAA, FSR 3.1/4,
resolutions to 5K, save import from Hookshot/Lichii.

**Steam Deck.** No published Steam Deck (or other AMD APU) frame-rate data was found. Linux x86-64
is a documented target, so a Deck build is plausible, but nothing shows how it runs there, how
long the build takes on a Deck, or whether audio and the AMD graphics path are correct there.

**Decision.** Not integrated, not recommended, and NEXUS shows no Longshot frame rate. Reasons: no
Steam Deck evidence; pre-release with a recent fork and takedown history; it replaces the game
rather than running it in NEXUS, so NEXUS's saves, profiles and settings would not apply.
Revisit when Deck measurements exist (frame rate *and* frame-time consistency, audio, a full
build on the Deck).

## Keyboard and mouse (research for 0.9.8, 1 Dec 2026)

Longshot's own source (git.magicbean.dev) still could not be fetched from here, so its input code
was not read; nothing was copied from it. What NEXUS took is the general pattern shared by the
open PC ports of the same game family, read from their public descriptions:

- **Mouse movement as an analogue camera stick** (Ship of Harkinian's mouse support, Zelda 64:
  Recompiled's analogue camera, OOOT's mouse camera with per-axis invert). NEXUS: engine patch
  0055 feeds relative mouse movement to the engine's mouse driver as the right stick, with
  sensitivity per axis, invert per axis and smoothing.
- **A key that turns mouse control on and off** (Ship of Harkinian shows a notice on F2). NEXUS:
  F8 in Toggle mode; Esc or Alt frees the cursor in Always mode, a click captures it again.
- **Menus usable with the mouse.** NEXUS: the free cursor sends touches.

Not adapted: **direct camera control** (the ports write the game's camera angle, which needs the
game's own code; NEXUS runs unmodified games, so it can only move the stick), **mouse aiming
written into the game** (same reason), and **gyro from the mouse** (the engine's motion input is
for controllers; no game was available to test it with).
