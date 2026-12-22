# libopus (vendored)

Unmodified source files of libopus 1.5.2 (https://github.com/xiph/opus, tag `v1.5.2`, commit
`ddbe48383984d56acd9e1ab6a090c54ca6b735a6`), BSD 3-clause licence in `COPYING` (compatible with NEXUS's
GPL-3.0-or-later). Only what the portable floating-point build needs was taken: the files of
`CELT_SOURCES`, `SILK_SOURCES`, `SILK_SOURCES_FLOAT`, `OPUS_SOURCES` and `OPUS_SOURCES_FLOAT` from
`{celt,silk,opus}_sources.mk`, and the headers next to them. Left out: the processor-specific code
(`x86`, `arm`, `mips`), the fixed-point build, the neural extensions (`dnn`), tests and tools.

Used by `horizon/hwopus.cpp` (decoder). The encoder is linked only into the tests, which make their
own packets with it.
