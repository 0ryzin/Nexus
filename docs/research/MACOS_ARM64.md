# macOS on Apple Silicon (ARM64): research only (1 Dec 2026)

**Not built, not offered, not promised.** This note records what a macOS ARM64 NEXUS would need,
so the decision can be made later with facts. No macOS download exists and release pages must
not mention macOS (`release_body.py` refuses it).

## What upstream already does

- **Lichii** publishes Apple Silicon builds (ZIP and DMG) on its release pages, bundling
  MoltenVK; recent commits identify tester builds by the bundled MoltenVK dylib and pin a
  MoltenVK built with a specific SPIRV-Cross (`build-341..453`). Several Vulkan paths in Lichii
  have MoltenVK-specific branches (indirect draws on MoltenVK's group-count placeholder).
- **Orchid** 0.8.1 offers an Apple Silicon build for macOS 15 or newer, bundling Qt and
  MoltenVK, ad-hoc signed and not notarised, using the JIT rather than native code execution.

So the engine side (the yuzu → Eden → Lichii core with MoltenVK) builds and runs on Apple
Silicon in upstream form. NEXUS's engine patches have not been built for macOS.

## What NEXUS would need

| Part | Today | macOS work |
|---|---|---|
| Interface host | Windows: WebView2 (`third_party/go-webview2`); Linux: WebKitGTK | A WKWebView host (Cocoa, cgo), window and full-screen handling, menu bar, Dock |
| Engine host | `nexus_engine.dll` / `.so` loaded by `enginehost_*.go` | `nexus_engine.dylib`, MoltenVK bundled, `enginehost_darwin.go` |
| Engine build | CI for Windows x64 and Linux amd64/arm64 | A macOS ARM64 CI job (Xcode, MoltenVK), the 60 NEXUS patches checked there |
| Platform pieces | capture (WGC / ffmpeg x11grab), Steam shortcuts, game window focus, hardware info, performance monitor | ScreenCaptureKit for recording, macOS hardware and thermal readings, window focus, no Steam shortcut writer |
| Packaging | ZIP, AppImage, tar.gz | `.app` bundle in a DMG; signing and notarisation need an Apple Developer ID (none exists); without it Gatekeeper asks the user to approve the app |
| Storage paths | `%APPDATA%`, `~/.local/share` | `~/Library/Application Support/NEXUS` (`systemvault.go` and `account.go` already have a darwin case) |

## Quarantine, Gatekeeper and signing

A file downloaded with a browser gets the `com.apple.quarantine` attribute. Gatekeeper checks a
quarantined app at first launch: without a Developer ID signature and Apple notarisation it is
blocked ("cannot be opened because the developer cannot be verified", or on recent macOS,
"is damaged and can't be opened" when the bundle's signature does not match its contents, which
looks like the system removing the app). An earlier report of an emulator being blocked or
moved to the Bin before launch fits this. Doing it properly means:

- a real `.app` bundle with every library (engine dylib, MoltenVK) inside `Contents/Frameworks`
  and signed (`codesign --deep` is not enough: sign inner code first, then the bundle);
- the hardened runtime with only the entitlements needed (`com.apple.security.cs.allow-jit`
  for the CPU JIT; no `disable-library-validation` unless a plug-in needs it);
- notarisation (`notarytool submit`, then `stapler staple`) so it opens offline too;
- a DMG (signed as well) as the download; no instructions to run `xattr -d com.apple.quarantine`
  or to switch Gatekeeper off, which would teach users an unsafe habit;
- never writing into the app bundle at run time (data in `~/Library/Application Support/NEXUS`),
  since a changed bundle breaks its signature.

Without an Apple Developer ID none of this is possible; an ad-hoc signed build (as Orchid ships)
needs the user to approve it in System Settings › Privacy & Security.

## ARM64 Linux

Builds existed (CI, AppImage and tar.gz) but are paused for 0.9.8: the targets are Windows AMD64,
Linux AMD64 and the Steam Deck. Re-enabling is two matrix lines in `nexus-linux.yml` and
`linux_arches: amd64 arm64` in `nexus-release.yml`; ARM64 was never tested on hardware.

## Risks

- No Mac to test on: every macOS claim would be untested.
- MoltenVK differences (no geometry shaders, limits on some formats) affect games that run on
  Windows and Linux; Switch 2 games are the least tested there upstream.
- JIT on macOS needs the right entitlements (allow-jit) in a signed app.

## Recommendation

Leave macOS out of 0.9.8 and 1.0. Revisit when a Mac is available for testing and there is a
signing identity; start with the engine-host and interface-host pieces, built in CI first.
