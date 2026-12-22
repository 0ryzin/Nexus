# The audio renderer: sources and approximations

What NEXUS's `audren:u` (`engine/nexus/audio/renderer.*`, `audio/effects.*`, `horizon/audren.cpp`)
is based on, and where it differs from a console.

## Sources

| Source | Licence | Used for |
|---|---|---|
| libnx `services/audren.h`, `audren.c`, `auddev.c`, `audio/*.c` (commit `846b36e`) | ISC | Commands, argument layouts, the update's header, voices, mixes, sinks, memory pools. Its audio driver is also a test client (`tests/third_party/libnx/audio`, unmodified) |
| Lichii `src/audio_core/{renderer,common}` (commit `ec988e126fba20271378d8ef6c9425a4f6615fc8`) | GPL-3.0 | **Interface facts only:** the layouts libnx does not describe (effects, splitters, the later revisions' voice and mix sections) and which revision added what |
| switchbrew's command list | public documentation | Commands libnx does not use |

No processing code was taken from Lichii or any other emulator. The renderer, resamplers, ADPCM
decoder, reverbs, limiter and compressor were written for NEXUS.

## Differences from a console

- **Arithmetic.** NEXUS works in 32-bit floats at 16-bit scale. The console's DSP works in fixed
  point, so samples can differ in the last bits.
- **Resampling.** Low quality is linear, medium a four-point cubic, high an eight-point windowed
  sinc. The console's own filter tables are not reproduced.
- **Reverb and I3DL2 reverb.** Both use one NEXUS design: six early taps, then four delay lines in a
  lossless feedback matrix. The guest's decay time, high-frequency ratio, gains, delays, diffusion and
  density set it. The decay time is tested. The tone is not the console's.
- **Limiter and compressor.** They use the guest's thresholds, ratios and time constants in
  NEXUS's own detector.
- **Voice dropping.** NEXUS never drops voices for time.
- **Performance metrics.** None are recorded: the history size is reported as 0.
- **Memory pools.** They always attach. NEXUS reads guest memory wherever it is.

## Refused with a message

- Revisions above 15, and rates other than 48 and 32 kHz.
- Manual execution mode (`OpenAudioRendererForManualExecution`).
- ADPCM voices with more than one channel, and circular buffer sinks that are not 16-bit.
- An update whose section sizes do not match the renderer's parameters.
