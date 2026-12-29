# Films: the console's video hardware (engine/nexus/video)

Games play films with the console's video decoder (NVDEC) and its scaler and converter (VIC). Their library (Nintendo's
movie player, or a port of ffmpeg) reads the stream's headers itself, keeps track of the reference pictures, and hands
over one picture at a time. NEXUS does what the hardware does with it, on the processor. Sound does not pass through here.

| File | What it does |
|---|---|
| `video/host1x.{h,cpp}` | the engines' address space (nvmap buffers), command lists (SETCL, INCR, NONINCR, MASK, IMM), waits and increments of syncpoints, a thread for each engine |
| `video/nvdec.cpp` | NVDEC's methods and structures; pictures to and from the program's surfaces; symbol counts and status |
| `video/h264.{h,cpp}` | H.264 pictures: Baseline, Main and High, 8 bits, 4:2:0, frames |
| `video/vp9.{h,cpp}` | VP9 pictures: profile 0, references of other sizes included |
| `video/av1*.{h,cpp,inc}` | AV1 films of the Switch 2, from the bitstream to the picture (below) |
| `video/movie.{h,cpp}` | a film of the Switch 2's player: a thread of its own, AV1, VP9 or H.264, pictures in the shape the game asks for |
| `video/vic.cpp`, `vic_rows.inc` | VIC: up to eight pictures scaled, converted by a matrix, blended, into one |
| `horizon/nvdrv.cpp` (`VideoChannel`) | `/dev/nvhost-nvdec`, `/dev/nvhost-vic` |

## Sources

- **H.264** from ITU-T H.264; the numbers of its entropy coding tables from Cisco's openh264 (BSD-2-Clause, commit
  `d6f1960`). **VP9** from its bitstream specification, checked line by line against libvpx's behaviour; its tables from
  libvpx (BSD-3-Clause, commit `91054f3`). Both notices stand in the `.inc` files. The decoders' code is NEXUS's own.
- **Methods and structures** from NVIDIA's open-gpu-doc (`clc5b0.h`, `nvdec_drv.h`, MIT, commit `9fdf5c4`).
- **VIC's structure for this chip**, how a program on the console fills everything in, the order of filters and counters:
  read in averne's FFmpeg port for the console (branch `nvtegra`, commit `caeec83`, GPL-2.0-or-later). Facts only, no code.

- **AV1** from the AV1 Bitstream & Decoding Process Specification (Alliance for Open Media), its tables taken from the text by a script. dav1d's, libaom's and any
  other decoder's source was not opened; ffmpeg with libdav1d was only run, to compare pictures.

## AV1, NEXUS's own way

The Switch 2's player hands over whole frames, so everything is decoded here, headers included. A picture is not decoded and then filtered: the filters (deblocking, CDEF,
enlarging, restoration, film grain) follow the tiles in rows of blocks on helper threads, and the next picture is begun meanwhile and waits only for the rows its motion reaches. The arithmetic is in
16-byte vectors, chosen for AVX2 where the processor has it; the ARM build uses the same code in plain form.

- **Checked:** 18 small films (8, 10 and 12 bits, 4:2:0, 4:2:2, 4:4:4, grey, grain, tiles, enlarging, pictures of changing size, screen content, lossless, segments, matrices) in `test_video`, equal to
  libdav1d's output in every byte, and larger ones by hand. 440 damaged films under ASan and UBSan, and TSan: no report.
- **Speed:** `docs/PERFORMANCE.md`. It is about twice as slow as dav1d, which has hand-written assembly for nearly everything.
- **Threads:** the bitstream of a picture is read by one thread, which only notes what each row of blocks needs; others put the rows together, each a little behind the one above; the filters follow. Up to three pictures are under way.
- **A game's film was decoded with it** (*Ocarina of Time*, test build 24: right pixels in memory), though not yet seen on the screen.
- **The card's own AV1 decoder** (Vulkan Video; an RTX 4060 has one) would be faster than any of this. Not begun: there is no device here to test it. The plan: a Vulkan device of its own, its first pictures compared byte by byte with this
  decoder's, and this decoder as soon as one differs.

## Checks

- `test_video`: 15 small films made for it (`tests/data/video/README.md`). Expected output from other decoders (ffmpeg 6.1
  for H.264, libvpx for VP9), equal in every byte. Each film once more through NVDEC with the driver's structures and
  command lists in guest memory: the surfaces, the status and the VP9 counters. VIC: a copy, BT.709 to RGB against
  arithmetic, scaling, blending, a part of the output. Damaged films under the sanitisers.
- Once, by hand (23 Dec 2026): 26 more H.264 streams by x264 (all partitions, weighted, temporal and spatial direct, 8x8,
  scaling matrices, slices, constrained intra, open GOP, 1280x720), 80 random H.264 streams by syntax, 26 VP9 streams by
  libvpx (lossless, segments, tiles, 1920x1080) and 24 whose size changes: no difference. 480 damaged VP9 and 420 damaged
  H.264 streams under ASan and UBSan: no report. The test's structures against `nvdec_drv.h` itself: 289, no difference.
- `test_nv.c` (GCC): both devices through libnx's channel functions: map, submit, wait for the fence, one H.264 picture
  decoded and copied out of the decoder's layout.
- **No game has played a film yet**, and no picture was compared with the console's own output.

## What it does not do

Each is reported once (`nexus_run: notice: ...`), and the game goes on:

- H.264: interlaced pictures (fields, macroblock-adaptive), lossless, 4:4:4. Random streams whose slices have different
  reference lists are decoded by the standard, but ffmpeg, which keeps one list per picture, does something else.
- H.265, VP8, VC-1, MPEG-2, MPEG-4; 10 bits (this chip's VP9 has none); JPEG (`/dev/nvhost-nvjpg`: opening it is a gap).
- VIC: deinterlacing, noise reduction, luma keys, clear rectangles, transposed output, replaced colours in blending. Its
  filters are not published: scaling and the samples between chroma samples use two taps, so pixels can differ from the
  console's by a little where a picture is scaled.
- NVENC (`/dev/nvhost-msenc`): games do not use it.

## Speed

`docs/PERFORMANCE.md` has the measurements. Decoding is one thread's work; the picture before it is converted meanwhile.
