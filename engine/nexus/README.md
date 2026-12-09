# engine/nexus: NEXUS-owned engine components

Original NEXUS code (GPL-3.0-or-later), built standalone. Not yet linked into `nexus_engine`;
see [docs/STAGE2.md](../../docs/STAGE2.md) for what exists, what is tested and what is not.

    cmake -S engine/nexus -B build -G Ninja && cmake --build build && ctest --test-dir build

* `common/`  types and the `GuestMemory` interface
* `cpu/`     AArch64 decoder (`a64_decode*`), reference interpreter (`a64_interp`, `a64_simd`,
             `a64_crypto`) and soft-float core (`softfloat`)
* `memory/`  guest address spaces (`AddressSpace`)
* `kernel/`  Horizon kernel foundation: results, handles, SVC dispatch, CPU-kernel boundary, HIPC
             layout, and interfaces (design: docs/stage2/KERNEL.md)
* `tests/`   unit tests; `gen_encodings.py` regenerates `encodings.inc` with llvm-mc
* `tools/`   `decode_check.py` compares the decoder with LLVM's disassembler; the `*_oracle.py`
             scripts compute expected FP/NEON results; `hw_check_a64.cpp` (AArch64 hosts only)
             compares the interpreter with the host Arm CPU instruction by instruction
