# Small films for test_video

All made for these tests from ffmpeg's generated pictures (`testsrc2`), or from random numbers; none comes from a game.

- `*.264`: `baseline`, `main_*` and `high_*` by x264 (through ffmpeg); `syntax_*` by `../gen_h264_syntax.py` (seeds 3, 5, 7,
  11, 18; random but valid: every macroblock partition, explicit weights, long-term references, 4x4 direct blocks);
  `pcm_cabac` by `../gen_h264_pcm.py`. The hashes in `test_video.cpp` are of ffmpeg 6.1's output.
- `*.ivf`: by libvpx (`vp9_sizes`: the picture's size changes every few pictures). The hashes are of libvpx's output.
- `av1_*.ivf`: by libaom and SVT-AV1 through ffmpeg (every tool at the slowest presets, 8, 10 and 12 bits, film grain, tiles,
  enlarged and changing sizes, quantizer and filter changes by block, matrices, segments, palettes and copies within a picture,
  4:4:4, 4:2:2, grey, lossless, sizes that are no multiple of anything). The hashes are of dav1d's output through ffmpeg, used
  as a program only.
