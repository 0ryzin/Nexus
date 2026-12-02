# Upstream projects: what was checked for 0.9.8 (1 Dec 2026)

The NEXUS Engine is one lineage: yuzu → Eden → Lichii (build 316, with selected later fixes as
engine patches). The other projects are read for fixes and ideas; code enters the engine only as
a credited patch under GPL-3.0-or-later, and NEXUS's own Go code takes no code from any of them.
Detailed notes per project: `LICHII.md`, `FRITCHII.md`, `LONGSHOT.md`.

| Project | What it is | Checked | Taken for 0.9.8 |
|---|---|---|---|
| **Lichii** (zortos293/Lichii) | Eden fork, Switch 2 focus; NEXUS's base | Tags build-341 → **build-453** (17 Nov → 1 Dec, 369 commits), commit messages, diffs of the candidates below | **0056** save writes that don't fit are reported to the game instead of claiming success (a full disk could leave a save of size 0 and lose the previous one; `6f2eddfae`, DuskDarf1). Its test file is not included. |
| **Fritchii** (Frizti/Fritchii) | Lichii fork tuned for Ocarina of Time and handhelds | fritchii-v5.8.4 → **v6.5** (11-21 Nov), its own commits | **0057** only user-ID folders count as orphaned profiles (a failed scan could delete saves; port of Lichii `68caf5add6`, Daniel Jesús Martín Flores); **0058** core timing drops due events whose owner expired (the timer could spin forever; Lichii `0ed545cef8`, Zortos); **0059** dynarmic x64 FRINT fallback reads the rounding mode it is given (round/rint were wrong; Lichii `e2dd2c773d`, danieljesus). Fritchii's ports were taken because they apply to the NEXUS tree as they are. |
| **Longshot** | Static recompilation of the Switch 2 Ocarina of Time | Third-party pages only (its git server can't be reached from here) | Nothing; keyboard and mouse ideas are noted in `LONGSHOT.md` |
| **Eglantine** | GPL-3.0 Switch 2 fork from the same short-lived ancestor as Lichii | Public descriptions; Lichii ports Eglantine's CI workflows | Nothing directly; its fixes reach NEXUS through Lichii |
| **Orchid** (MythosOfs/Orchid) | Eden-based fork with Switch 2 work; 0.8.1 (6 Nov) | Release notes | Nothing (its 0.8.1 fix, Wonder Switch 2 Edition and the OpenFont service, is a Switch 2 path not in NEXUS's tree) |
| **PokeDinner**, **Eden-NS2**, Eden SX2A | Switch 2 forks published in the same weeks | Status pages only | Nothing; no source examined |
| **Aubépine**, **Dozer** | — | No public project of these names was found | Nothing. If you have a link, NEXUS can check it. |
| **Eden** | yuzu fork, Switch 1, desktop and Android | Through Lichii | Through Lichii |
| **yuzu** | Discontinued (2024), the base | — | Foundation |
| **Ryujinx / Ryubing** | C# emulator | Ideas only (different language and design) | Nothing for 0.9.8 |

## Lichii build-341 → 453: worth taking later (not in 0.9.8)

Each needs an engine build and game tests; listed so a later rebase can check them first.

- `ae0155add` kernel: boot stops cleanly when a system memory allocation fails (instead of a
  crash). Large kernel change; best with a rebase.
- `830e1e8fc` ns: built-in shared font when an installed font archive can't be read (conflicts
  with NEXUS's tree; needs a hand port).
- `ba37239e6` input: DSU (motion server) pads released on silence or socket reload.
- `be90b497d` input profile paths from UTF-8 names (NEXUS writes its own session file, so its
  input profiles are not affected; Lichii's Qt part does not apply).
- Vulkan robustness series (present path recovery after a stalled acquire, no resubmit of a frame
  already copied, host allocation failures when saving the driver cache), texture-cache fixes for
  Mario Kart World, DK Bananza, Kirby and Fire Emblem, Splatoon 2/3 resolution lock.
- `e7893bead` repeated shutdown when stopping a game: the fix is in Lichii's Qt window; NEXUS
  stops games through its own host (`Emulator.closeAsked`), so it does not apply.

## Fritchii v6.x: not taken

Its AMD/Intel tuning (occlusion variants, "cold sweep", SEAM, recommended-settings revision 15)
changes rendering for every game and is tied to Fritchii's own settings model; NEXUS keeps its own
defaults. Its Intel hybrid-CPU fix (6.2) removes a Fritchii-only workaround.

## NEXUS 0.9.9: ported from Lichii build-457 (December 2026)

Lichii build-453..build-457 has 27 commits; none adds multiplayer (LAN play is Lichii #1359,
`d5bb40ad4`, already in the NEXUS engine). Ported, cherry-picked with `-x` (GPL-3.0-or-later,
upstream copyright kept), for the "save reported, progress lost" reports:

| NEXUS patch | Lichii commit | What |
|---|---|---|
| 0063 | `4ba3257f2` (#2420) | vfs: close cached Windows handles before replacing files; reopen renamed files at their new path on POSIX |
| 0064 | `af447134e` (#2726) | fs: report buffered save write failures at commit |
| 0065 | `15fe66277` (#2739) | fs: honor guest file flush requests |
| 0066 | `b95a089a4` | tests: the TempDir helper the ported tests use |

Not ported (conflicts with NEXUS's tree, left for a later version): `5595c6ae1` (recover from
running out of memory at present, #2749) and `644a826d5` (cancel sync requests when GPU work
throws, #2731).
