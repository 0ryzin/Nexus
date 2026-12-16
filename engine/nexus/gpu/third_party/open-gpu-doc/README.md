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

These are the classes the Switch's GPU reports (nvhost-ctrl-gpu GET_CHARACTERISTICS). NEXUS's GPU
code uses the method offsets and field layouts they define; it does not compile them in.
