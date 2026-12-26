# Third-party notices, licences and acknowledgements

NEXUS builds on the work of established open-source emulation projects and uses third-party libraries, fonts and other components. This document records the upstream projects and licence families identified in the supplied development package. It is an attribution guide, not a replacement for the original licence texts or notices that must accompany source code and binaries.

## Emulation projects and upstream acknowledgements

NEXUS's emulation development draws on the following projects and their wider upstream lineages:

- **Lichii** — https://github.com/zortos293/Lichii
- **Eden** — https://github.com/eden-emulator/mirror
- **yuzu** — upstream project and code lineage associated with later Switch emulator projects.
- **Ryujinx** — https://github.com/Ryujinx
- **Ryubing** — a fork of Ryujinx, also part of the related emulation work referenced by NEXUS.

The NEXUS Engine's code comes from yuzu, Eden and Lichii (currently Lichii build-160); no Ryujinx or Ryubing code is included. See [docs/ENGINE_SOURCES.md](docs/ENGINE_SOURCES.md).

These projects are acknowledged as part of the NEXUS emulation foundation and development. Their code, contributions and individual components remain subject to their respective upstream licences and copyright notices. The exact origin and applicable licence of each source file or component must be preserved and checked before redistribution; this summary does not replace those notices.

## Third-party engine components

The supplied engine source package contains licence texts for third-party components and dependencies, including these licence families:

- Apache-2.0
- Boost Software License 1.0
- BSD-2-Clause and BSD-3-Clause
- Creative Commons Attribution 4.0 and Attribution-ShareAlike 3.0
- CC0-1.0
- GPL-2.0-or-later and GPL-3.0-or-later
- LGPL-3.0-or-later
- LLVM exception
- MIT
- MPL-2.0
- Unlicense
- WTFPL
- zlib

The exact licence applicable to each component must be checked against that component's own source and notices. Do not infer that every listed licence applies to every dependency.

## NEXUS independent engine (`engine/nexus`)

NEXUS's own engine code is GPL-3.0-or-later. It includes, unmodified and with their licences:

- NVIDIA open-gpu-doc class headers (`engine/nexus/gpu/third_party/open-gpu-doc`), MIT. They are
  read at development time to generate method tables; they are not compiled into the engine.
  The texture header and sampler layouts (`clb197tex.h`) and the compute QMD layout
  (`clb1c0qmd.h`) are vendored unmodified too; NEXUS's own code decodes them at those bit
  positions.
  The Shader Program Header layout follows open-gpu-doc's SPH specification (also MIT); it is
  not copied into the repository.
- libnx headers and sources used only by tests (`engine/nexus/tests/third_party/libnx`), ISC.

It was written with reference to documentation that is not copied into the repository: switchbrew
(protocols), envytools (MIT; macro processor and surface layout descriptions, and the 3D
engine register layout in rnndb `gf100_3d.xml` for the Vulkan renderer, and the texture level
and layer layout in `docs/hw/memory/g80-surface.rst`), the Arm
Architecture Reference Manual, and the NVIDIA Tegra X1 Technical Reference Manual.

envytools' disassembler, envydis (MIT, commit `f102b82381f3f11cee113d16374c87091db039d9`), is
built by the `nexus-core` CI workflow and in development workspaces only to test NEXUS's Maxwell
instruction decoder against. It is not part of the repository or of any NEXUS build, and no
envytools code is included, linked or wrapped (details in `docs/stage2/SHADERS.md`).

UAM, devkitPro's deko3d shader compiler (zlib licence for its own code; it contains Mesa's GLSL
front end and nouveau's code generator under the MIT licence; commit
`5a5afc2bae8b55409ab36ba45be63fcb73f68993`), is built by the `nexus-core` CI workflow only, to
compile NEXUS's own GLSL test sources (`engine/nexus/tests/shader_samples/glsl`) into Maxwell
binaries for regression tests. It is not part of the repository or of any NEXUS build. Its copy
of nouveau's Maxwell code generator was read for hardware facts (texture operand register
layouts, the pixel depth output register, and the bound texture handle word: TIC index in bits
19:0, TSC index in bits 31:20). No code was copied. Details are in `docs/stage2/SHADERS.md`,
"Textures", and `docs/stage2/RENDERER.md`.

For the Vulkan renderer's front-face rule, two further implementations were read for facts, with
no code copied and nothing included in the repository or any build:
- deko3d itself (devkitPro, fincs; zlib; commit `373bfd43d8b2d805fa2eb7d406dbb823032df958`): how it sets
  `SET_FRONT_FACE` and `SET_WINDOW_ORIGIN`, and its notes on winding;
- Mesa's nouveau nvc0 Gallium driver (MIT; Fuchsia mirror commit
  `a9db8ac93508701d5681a7273460084939386ed7`): how it writes the front face and cull state.

Details are in `docs/stage2/RENDERER.md`, "Front face".

## NEXUS screen-recording module (`nexus_capture.dll`)

Original NEXUS code (`capture/`, GPL-3.0-or-later). It uses only operating-system components of
Windows, which are not distributed with NEXUS: Windows Graphics Capture (through the C++/WinRT
headers of the Windows SDK), Direct3D 11, Media Foundation (including the H.264/HEVC encoders
that Windows or the graphics driver provides) and WASAPI. It is linked with the static MSVC C++
runtime. It contains no third-party source code. Video encoders from NVIDIA, AMD or Intel are
used only through Media Foundation when the graphics driver installs them; NEXUS does not ship
them.

## NVIDIA DLSS (not distributed)

NEXUS does not include NVIDIA's files. On a GeForce RTX PC, when the user asks for DLSS, NEXUS shows NVIDIA's licence texts (NVIDIA Streamline and NVIDIA DLSS) from NVIDIA's Streamline SDK release on GitHub (NVIDIA-RTX/Streamline) and, only after the user accepts, downloads `sl.interposer.dll`, `sl.common.dll`, `sl.dlss.dll` and `nvngx_dlss.dll` from that release into the user's NEXUS engine data folder, checking each file's checksum and NVIDIA code signature. Those files remain under NVIDIA's licences. The engine compiles only Streamline's MIT-licensed headers.

## NEXUS application dependencies

The supplied application package identifies these dependencies:

| Component | Licence / notice |
|---|---|
| Go standard library | BSD-3-Clause |
| golang.org/x/sys | BSD-3-Clause |
| github.com/jchv/go-webview2 | MIT |
| Microsoft WebView2Loader SDK component | Microsoft BSD-style licence |
| github.com/jchv/go-winloader | ISC |
| Inter font | SIL Open Font License 1.1 |
| Outfit font | SIL Open Font License 1.1 |

The supplied ZIP contains corresponding licence text files under NEXUS/Licences/. Those individual third-party licence text files have not yet been copied into this GitHub repository. Before publishing a binary release, add the applicable texts and preserve the upstream notices alongside the source and release package. The root LICENSE file currently contains the project's GPL-3.0-or-later text.

## Artwork and trademarks

The supplied personal development package contains some Nintendo-derived artwork, including a Switch-inspired emblem/profile artwork and an Ocarina of Time image. The package's own notices identify these assets as owner-supplied personal-use material. They are **not covered by the NEXUS GPL licence and are not cleared for redistribution by this repository**. Remove or replace them before publishing a public build unless you have separate permission.

Nintendo, Nintendo Switch and related marks belong to their respective owners. NEXUS is an independent project and is not affiliated with or endorsed by Nintendo.

## Games, keys and firmware

NEXUS does not include games, prod.keys, title.keys or console firmware. Users are responsible for obtaining and using files lawfully.

## Keeping notices complete

When source code or a release package is added to this repository:

1. Preserve each upstream project's copyright and licence notices.
2. Include the exact licence texts required by each bundled component.
3. Keep the complete corresponding source available for GPL-covered binaries, including NEXUS modifications and build scripts as required by the GPL.
4. Update this file whenever an upstream source, dependency, font, library or redistributed asset changes.
5. Do not add a blanket NEXUS licence to third-party files that carry their own licence.

## Vulkan-Headers (Khronos Group)

`engine/nexus/third_party/Vulkan-Headers/include` holds `vulkan/vulkan.h`, `vulkan_core.h`,
`vk_platform.h`, `vulkan_xcb.h`, `vulkan_win32.h` (window surfaces, added 22 Dec 2026) and
`vk_video/*` from https://github.com/KhronosGroup/Vulkan-Headers at commit
`27673755cc88467e5d201001df7152475275a97f`, unmodified, under Apache-2.0 OR MIT (used under MIT;
licence texts alongside). They provide type and constant definitions for NEXUS's Vulkan renderer;
Vulkan itself is loaded at run time from the system.

## libopus (Xiph.Org Foundation and others)

`engine/nexus/third_party/opus` holds unmodified source files of libopus 1.5.2
(https://github.com/xiph/opus, commit `ddbe48383984d56acd9e1ab6a090c54ca6b735a6`), under the BSD
3-clause licence in `COPYING` there (also in the packages as `Licences/libopus-BSD-3-Clause.txt`).
The independent engine decodes the console's Opus audio with it.

## Tables of openh264 (Cisco) and libvpx (the WebM project)

`engine/nexus/video/h264_tables.inc` holds the entropy coding tables of openh264
(https://github.com/cisco/openh264, commit `d6f1960cdd746f6dc2702d90a4162d483b932782`, BSD-2-Clause), and
`engine/nexus/video/vp9_tables.inc` and `engine/nexus/video/vp9_defaults.inc` the constant tables of libvpx
(https://github.com/webmproject/libvpx, commit `91054f38cbba222ec11a9a361c4fbbd636dbb921`, BSD-3-Clause), brought
into another form by scripts. Both licences are in the files and in the packages
(`Licences/openh264-BSD-2-Clause.txt`, `Licences/libvpx-BSD-3-Clause.txt`). The independent engine's film
decoders use the numbers; their code is NEXUS's own.

## Tables of the AV1 specification (Alliance for Open Media)

`engine/nexus/video/av1_tables.inc` holds the constant tables of the AV1 Bitstream & Decoding Process Specification
(https://github.com/AOMediaCodec/av1-spec), read from its text by `engine/nexus/tools/gen_av1_tables.py`: numbers that every AV1
decoder must have. The decoder's code is NEXUS's own; no other AV1 decoder's source was used.

## SDL 3 (Sam Lantinga and others)

The independent engine links the controller parts of SDL 3.4.20 (https://github.com/libsdl-org/SDL,
commit `f00dc919ca35b9756316e86c4777392de442f9b2`), unmodified, under the zlib licence. The build
fetches the source; the packages carry the licence as `Licences/SDL3-Zlib.txt`. The key names in
`engine/nexus/input/key_names.inc` come from the same source.
