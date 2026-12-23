# The private packages, made outside GitHub

`app/tools/release/private_package.py` makes one ZIP for each system. Its source must be a clean checkout; the commit goes into `RELEASE.json`.
Nothing is uploaded to GitHub.

| Part | Where it comes from |
|---|---|
| Production engine, x86-64 | the 0.9.13 packages, byte for byte. Allowed while `engine/patches` and `engine.lock` are unchanged (checked). |
| Production engine, ARM64 | cross-compiled from the source archive in the 0.9.13 package (below) |
| `nexus_capture.dll`; GTK, WebKitGTK and GStreamer of the AppImage | the 0.9.13 packages |
| Independent engine | Windows: GCC 13 (mingw-w64, posix threads, `-static`), not the Clang of the CI; Linux: Clang 18 |
| NEXUS | Go; ARM64 with `aarch64-linux-gnu-gcc` as the C compiler |

## ARM64 on an x86-64 computer

1. A root file system: `mmdebstrap --arch=arm64 noble` from ports.ubuntu.com, with the `-dev` packages that `nexus-linux.yml` installs and
   `libwebkit2gtk-4.1-dev`; `qemu-user-static` through binfmt runs its programs.
2. A CMake toolchain file with that root as `CMAKE_SYSROOT`, and a `pkg-config` that looks only there.
3. The production engine needs CMake 3.31, and beside the options of `nexus-linux.yml`: `BUILD_TESTING=OFF`,
   `FFmpeg_CROSS_PREFIX=aarch64-linux-gnu-` (with an `aarch64-linux-gnu-pkg-config` that finds dav1d), and dav1d 1.5.1.
4. Its time zone data came from Ubuntu's tzdata 2026f, because the usual host was not reachable: `zic -b slim`, then each file without its
   first (32-bit) part; `LICHII_TZDB_PATH`. 243 of 598 zones are the same bytes as in the 0.9.13 engine; the others were not compared further.
5. OpenSSL, LZ4, libusb and Brotli are put beside the engine, RUNPATH `$ORIGIN`.

## What was checked for 0.9.14 (23 Dec 2026)

| Package | Checked | Not checked |
|---|---|---|
| Windows | under Wine: both engines load, the production engine prepares a session, the independent one runs the guest program in a window (17 checks), ends properly, `test_vk_renderer` 1,914 checks | NEXUS's own window (no WebView2 in Wine; the CI tests it with its own build), Windows itself |
| Linux x86-64 | the AppImage's own NEXUS, libraries and engine: `native_window.py`, 14 checks | SteamOS, a Steam Deck |
| Linux ARM64 | emulated: both engines load, the production engine prepares a session, the guest game plays in NEXUS's window; the interface was drawn only with `WEBKIT_DISABLE_DMABUF_RENDERER=1` (the CI's real ARM64 processor drew it without) | a real ARM64 computer with these files; any game on the production engine |

All with software Vulkan, no sound device and no real controller. Known since 0.9.13: under Wine the production engine's process does not end
after `--engine-check … --probe-start`.
