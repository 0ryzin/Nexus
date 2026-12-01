# Release downloads: what Lichii does, what NEXUS does (0.9.8 research, 1 Dec 2026)

**Lichii** (release pages read through newreleases.io and fork mirrors; the GitHub page itself
could not be fetched from here). Each release has a per-platform section with a small table:
rows per architecture (amd64, aarch64), columns *Standard* and *PGO (Recommended)*, each cell
linking the AppImage and the tar.gz; Windows has MSVC and PGO ZIPs, macOS a ZIP and a DMG. Notes
explain that PGO builds use a profile trained on Ocarina of Time (other games gain less). Lichii's
in-app updater picks the right download for the platform (build 75) and installs AppImage updates
in place with a rollback copy and a digest check (build 116).

**What NEXUS takes.** A selector at the top of the release page: one section per platform with a
download button per package (Windows AMD64 ZIP; Linux AMD64 AppImage, recommended and the Steam
Deck's, and tar.gz), the version and the commit every package was built from. No PGO variants:
NEXUS builds one optimised engine per platform, so there is no second choice to explain.
`downloads.json` is published with the release: version, commit, and for each file its
platform, architecture, package, URL, size and SHA-256 (for tools and a future updater).

**Safeguards** (`tools/release/release_body.py`, tested by `tools/release/test_release_body.py`):
no page without every package of a platform (Linux AMD64 needs both); ARM64 is offered only as a
complete pair; packages from different commits are refused (RELEASE.json inside the ZIP and each
tar.gz); `nexus-release.yml` accepts only runs of the commit being released, publishes only after
the typed confirmation, then downloads every asset again and sets the release back to draft on
any mismatch. 0.9.8 offers Linux AMD64 only (`linux_arches: amd64`).

**Not done.** The page was generated from stand-in packages only; no 0.9.8 release was published
(private build). In-app installation of Linux updates is not implemented (NEXUS announces them).
