# Validating NEXUS's own Vulkan renderer on GPU hardware

Status, 16 Dec 2026: **nothing in this document has been run on GPU hardware yet.** Every result so
far comes from lavapipe, Mesa's software Vulkan driver, in CI and in development workspaces. This
page is the plan for the first hardware runs and the place to record them. **Software and hardware
results are kept in separate tables.** A row moves to "hardware" only when someone has run it on
that device and written down the outcome.

The independent engine (`engine/nexus`) is not part of any NEXUS release. These runs need a
development build: Windows, Linux or Steam Deck (SteamOS desktop mode).

## What to build

```
cmake -S engine/nexus -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build
```

No game files, firmware or keys are needed or used by any of these tests.

## What to run, in order

1. `build/test_vk_device`: device creation, capabilities and the device's name. Note the driver
   and version it prints.
2. `build/test_vk_limits`: the limit checks, with no device. They should pass everywhere.
3. `build/test_vk_renderer`: the renderer's tests (151 checks as of `fabe473`).
   - It prints the device's compute limits. The in-place global memory path needs
     `VK_EXT_external_memory_host`. When the device cannot import host memory, the test prints a
     note and skips that path. The copy path is always tested as well, on a second device created
     without host import.
   - With `NEXUS_BENCH=1` it also prints the global memory and surface timings
     (`docs/PERFORMANCE.md` has the lavapipe figures to compare with).
4. `build/test_ipc`: the nvdrv end-to-end draw (expect `draw: 8 checks, 0 failures`).
   With a desktop session, `NEXUS_REQUIRE_DISPLAY=1 build/test_vk_present` presents frames in a
   small window and reads them back (Linux X11; on Windows the window is created, but the readback
   is X-only, so the pixel checks are skipped there). In a GCC build, `NEXUS_IPC_WINDOW=1
   build/test_ipc` does the same with the frames from vi (expect `ok: window: 2 of 2 frames`).
5. The shader differential, against the IR interpreter:
   - `build/shader_fuzz fz 1000 1 lavapipe` then `build/vk_shader_run fz 1000 lavapipe`, and the
     same with `preserve` / `flush` instead of `lavapipe` where the device keeps or flushes
     denormals;
   - `build/shader_fuzz_graphics gz 500 1 lavapipe` then `build/vk_graphics_run gz 500`.
   - These tools are built only where CMake finds a Vulkan SDK (`find_package(Vulkan)`).

Useful switches:
- `NEXUS_VK_DEVICE=<part of the name>` chooses a device when there are several.
- `NEXUS_VK_HOST_IMPORT=0` turns off the in-place global memory path, to test the copy path too.

## What hardware may show that lavapipe cannot

These are the places where a GPU is most likely to differ from lavapipe. Each needs a look on
real devices:
- **Imported host memory.** Discrete GPUs read it over PCIe. Check correctness, and time the
  global memory benchmark. The device's `minImportedHostPointerAlignment` must be at most 64 KiB
  (NEXUS refuses the extension otherwise).
- **Limits.** NVIDIA reports 48 KiB of shared memory per workgroup, AMD and Intel 64 KiB, and
  lavapipe 32 KiB. A program that declares exactly the device's maximum should run.
- **D24 depth.** Lavapipe has `D24_UNORM_S8_UINT`. On devices without it, 24-bit depth targets
  are kept as 32-bit floats (the `z24_as_float` path), which lavapipe never exercises.
- **Line rasterisation.** Without `strictLines`, end pixels can differ between drivers. The line
  tests check pixels in the middle of lines for this reason.
- **Wide lines and large points.** Some drivers (notably on macOS/MoltenVK, not a target) lack
  them; NEXUS refuses such draws.
- **Denormals and float controls.** The shader differential's modes (`preserve`, `flush`) cover
  devices that keep or flush denormals.
- **Presentation.** Swapchain formats, present modes and resize behaviour differ by driver and
  window system; only Xvfb with lavapipe has been tried. Wayland is not supported (X11 only).
- **Timing.** All performance figures so far are lavapipe figures. Hardware numbers go into
  `docs/PERFORMANCE.md` as measured, with the device named.

## What hardware still cannot show

A PC GPU running NEXUS's tests confirms only that NEXUS's Vulkan output is right on that GPU. It
says nothing about whether NEXUS's reading of the Switch's GPU registers is right. Those facts come
from documentation and independent implementations (`RENDERER.md` lists each, and which are still
assumptions). Confirming those needs a Switch, or results from games.

## Results: software

| Date | Device (driver) | Commit | test_vk_renderer | test_ipc draw | Shader differential | Notes |
|---|---|---|---|---|---|---|
| 16 Dec 2026 | llvmpipe, LLVM 20.1.2 (lavapipe, development workspace) | `fabe473` | 151/151 | 8/8 | 3 × 1000 compute, 500 graphics: 0 differences | Host import: yes |
| 16 Dec 2026 | llvmpipe, LLVM 22.1.2 (lavapipe, CI `ubuntu-latest`) | `1205520` | 113/113 | 8/8 | CI seeds: 0 differences | Host import: yes (in-place path ran) |
| 22 Dec 2026 | llvmpipe, LLVM 22.1.2 (lavapipe, CI `ubuntu-latest`, Xvfb) | `9c79e2d` | 156/156 | 8/8 | CI seeds: 0 differences | Presentation: test_vk_present 10/10; vi frames in a window 2/2 read back exactly |

## Results: hardware

| Date | Device (driver, OS) | Commit | test_vk_renderer | test_ipc draw | Shader differential | Notes |
|---|---|---|---|---|---|---|
| — | none yet | — | — | — | — | — |
