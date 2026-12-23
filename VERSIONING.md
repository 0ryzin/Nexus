# NEXUS versioning

NEXUS uses Semantic Versioning for the application: MAJOR.MINOR.PATCH.

**1.0.0 has not been released.** It is the future stable milestone. Every NEXUS so far is a 0.x
preview or test build.

## Version history

| Version | Status |
| --- | --- |
| 0.0.0 – 0.4.0 | Public previews (Windows x64) |
| 0.5.0 | Not released (included in 0.6.0) |
| 0.6.0 | Test build (pre-release) |
| 0.7.0, 0.8.0 | Development only, not released |
| 0.8.1, 0.9.2 | Private test builds |
| 0.9.0, 0.9.1 | Not used |
| 0.9.3 | Private test build (Windows x64, Linux x64) |
| **0.9.14** | **Private testing milestone of the independent engine** (Windows x64; Linux AMD64 and ARM64). The production engine stays the default. Not published. |
| 0.9.13 | Private test build (delivered, not published) |
| 0.9.12 | Private test build (delivered, not published) |
| 0.9.11 | Private test build (delivered, not published) |
| 0.9.10 | Private test build (delivered, not published) |
| **0.9.9** | Private test build (Windows AMD64; Linux AMD64 AppImage and tar.gz). Not published. |
| **0.9.8** | **Private test build** (Windows AMD64; Linux AMD64 AppImage and tar.gz; the Steam Deck uses the Linux AMD64 build). Not published. |
| 1.0.0 | Future stable milestone — not released |

The authoritative history is [CHANGELOG.md](CHANGELOG.md). Private test builds are built by CI
from one commit for every platform and are not published as GitHub releases.

## Where the version lives

- `app/VERSION` — the one application version; build scripts, the window, About, logs
  ("NEXUS <version> starting"), package file names (`NEXUS-<version>-Windows-x64.zip`,
  `NEXUS-<version>-Linux-amd64.AppImage`, `.tar.gz`) and `RELEASE.json` (version and commit)
  all read it.
- `app/LATEST.json` — what the update checker reads (see *Update notices*).
- The engine has its own version (`engine.json`); an engine rebuild does not change the
  application version and the other way round.

## Update notices

NEXUS compares its own version with the newest version it can find and says when a newer one
exists. It reads, in order: the newest GitHub release, then `LATEST.json` on the repository's
`android-dev` branch. `LATEST.json` names the newest version, whether it is public or a private
test build, and a short note. A private build is announced without a download link ("ask the
person who gave you NEXUS"); nothing is downloaded or installed for a private build, and no
update is forced. The notice can be dismissed per version.

## Version increments

- **Patch** (1.0.1): backwards-compatible fixes, small corrections and security updates.
- **Minor** (1.1.0): backwards-compatible features or substantial improvements.
- **Major** (2.0.0): changes that significantly alter behaviour, compatibility, architecture or
  user-facing workflows.

Before 1.0.0, minor and patch numbers are used freely for preview and test builds (0.9.3 then
0.9.8). Pre-release identifiers may be used for release candidates (1.0.0-rc.1).

## Git tags and release names

Use `v<version>` for application releases (v1.0.0), and `engine-v<version>` for engine builds.
Private test builds get no tag. The archive file name, in-app version, release title and tag
agree.

## Before 1.0.0

1. Real-game validation on each advertised platform (Windows x64, Linux x64, Steam Deck).
2. Replace or remove the Nintendo-derived artwork (Joy-Con app icon and Steam artwork, the
   bundled profile-icon pack marked "PERSONAL BUILD - DO NOT REDISTRIBUTE").
3. Publish the complete corresponding source and third-party licence notices with any binary.
4. Set `app/VERSION` to 1.0.0 and publish only with the owner's approval.
