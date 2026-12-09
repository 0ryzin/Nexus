# NEXUS loaders (stage 4)

The loaders are original NEXUS code in `engine/nexus/loader` and `common`, written from switchbrew
and from the format specifications named in each file.

## Formats

| Format | Files | Status |
|---|---|---|
| NRO | `loader/nro.*` | Implemented, guest-execution-tested (`guest_kernel*`) |
| NSO | `loader/nso.*`, `loader/lz4.*` | Implemented, unit-tested, guest-execution-tested (`guest_exefs_*`) |
| NPDM | `loader/npdm.*` | Implemented, unit-tested, guest-execution-tested |
| ExeFS (process from NPDM + NSOs) | `runtime/runtime.cpp` `LoadExeFs` | Implemented, guest-execution-tested |
| PFS0 / HFS0 / RomFS / NCA / NSP / XCI | — | Next |

**NSO.**
- LZ4 block decompression, and the SHA-256 check of each decompressed segment when its flag is
  set.
- zstd segments (flag bit 7, 22.0.0+) are reported as not implemented; they are not guessed at.

**NPDM.**
- META: 64-bit flag, address space type, main thread priority/core/stack size, name.
- ACI0: program id, service access control, kernel capabilities:
  - ThreadInfo, EnableSystemCalls, MiscParams, KernelVersion, HandleTableSize and MiscFlags are
    decoded;
  - MemoryMap, IoMemoryMap, MemoryRegionMap and EnableInterrupts are parsed and skipped (no host
    devices).
- An unknown descriptor is an error.
- NEXUS applies the ACI0 (what the program asks for). The ACID and its signature are not checked.

**ExeFS processes.**
- Modules are placed in the order rtld, main, subsdk0-9, sdk, from the start of the code region,
  each page aligned. The first module is the entry point (X0 = 0, X1 = main thread handle).
- Each module is mapped as text R-X and rodata R-- (state Code), and data+bss RW- (CodeData).
- From the NPDM:
  - the SVC set, priority range, core mask and handle table size;
  - the main thread's priority, core and stack size (a stack size of 0 starts the thread with
    sp = 0, as documented);
  - the address space: 39-bit and 32-bit are implemented; 36-bit and 42-bit are reported as not
    implemented.

## Verification

- **`test_loader` (ctest `loader`):**
  - SHA-256: the FIPS 180-2 test vectors, including one million "a", and incremental updates.
  - LZ4: blocks written by hand from the block format description (length extensions,
    overlapping matches, malformed input).
  - NSO: hash check, the zstd report, bounds.
  - NPDM: every decoded descriptor type, written by hand from switchbrew's table.
- **Guest execution (`guest_exefs_64`, `guest_exefs_arm`, `guest_exefs_thumb`):** the guest test
  program is packed as an ExeFS:
  - `tools/mknso.py`: LZ4-compressed with NEXUS's own Python compressor (written separately from
    the C++ decoder), hash-checked;
  - `tools/mknpdm.py`: the NPDM.

  It passes the same 42 checks as the NRO runs. One of those checks reads the read-only data's
  permissions.
- **Mutation checks:** 7 of 7 planted loader bugs were caught. One (rodata mapped R-X) was caught
  only after the read-only-data guest check was added.

**Limit.** There is no independent LZ4 encoder in the workspace, and none can be installed. The
decoder is therefore checked against hand-written blocks and NEXUS's own Python encoder, not
against liblz4. Real NSOs from the user's own dumps would be the next independent check; that has
to happen on the user's computer.
