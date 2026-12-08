# engine/nexus: NEXUS-owned engine components

Original NEXUS code (GPL-3.0-or-later), built standalone. Not yet linked into `nexus_engine`;
see [docs/STAGE2.md](../../docs/STAGE2.md) for what exists, what is tested and what is not.

    cmake -S engine/nexus -B build -G Ninja && cmake --build build && ctest --test-dir build

* `common/`  types and the `GuestMemory` interface
* `cpu/`     AArch64 decoder (`a64_decode`) and reference interpreter (`a64_interp`)
* `tests/`   unit tests; `gen_encodings.py` regenerates `encodings.inc` with llvm-mc
* `tools/`   `decode_check.py` compares the decoder with LLVM's disassembler on random words
