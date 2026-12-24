# NVIDIA open-gpu-doc class headers

Unmodified copies from NVIDIA's open-gpu-doc (https://github.com/NVIDIA/open-gpu-doc, commit
9fdf5c4062007929d9f4e6cbad9c9771fe61b880, `classes/`), under the MIT licence in `LICENSE.md`.

| File | Class | Used for |
|---|---|---|
| `clb06f.h` | MAXWELL_CHANNEL_GPFIFO_A (0xB06F) | GPFIFO entry and pushbuffer formats, host methods |
| `cla26f.h` | KEPLER_CHANNEL_GPFIFO_C (0xA26F) | the Tegra syncpoint host methods (SYNCPOINTA/B), which clb06f.h does not list |
| `clb197.h` | MAXWELL_B (0xB197) | the 3D engine's methods |
| `clb0b5.h` | MAXWELL_DMA_COPY_A (0xB0B5) | the copy engine |
| `cla140.h` | KEPLER_INLINE_TO_MEMORY_B (0xA140) | inline-to-memory |
| `cl902d.h` | FERMI_TWOD_A (0x902D) | the 2D engine |
| `clb1c0.h` | MAXWELL_COMPUTE_B (0xB1C0) | the compute engine |
| `clb1c0qmd.h` | MAXWELL_COMPUTE_B queue meta data (QMD) | compute launches (`gpu/engines.cpp`) |
| `clb197tex.h` | MAXWELL_B texture header (TIC) and sampler (TSC) state | texture and sampler descriptors (`gpu/texture.h`) |
| `clc56f.h` | AMPERE_CHANNEL_GPFIFO_A (0xC56F) | the Switch 2's GPFIFO and host methods (the SEM_* semaphores) |
| `clc797.h`, `clc797sph.h` | AMPERE_B (0xC797) | the Switch 2's 3D engine; its shader program header |
| `clc7c0.h`, `clc7c0qmd.h` | AMPERE_COMPUTE_B (0xC7C0) | the Switch 2's compute engine and its QMD |
| `clc7b5.h` | AMPERE_DMA_COPY_B (0xC7B5) | the Switch 2's copy engine |

The Maxwell classes are those the Switch's GPU reports (nvhost-ctrl-gpu GET_CHARACTERISTICS). NEXUS's GPU
code uses the method offsets and field layouts they define; it does not compile them in.
