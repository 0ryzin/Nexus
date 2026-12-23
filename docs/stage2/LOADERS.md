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
| AES-128, CTR, XTS (Nintendo tweak) | `common/aes.*` | Implemented, tested against published vectors and Python `cryptography` |
| Keys (user's prod.keys / title.keys) | `fs/keys.*` | Implemented, unit-tested |
| PFS0 / HFS0 | `fs/partition.*` | Implemented, fixture-tested |
| RomFS (IVFC data level) | `fs/romfs.*` | Implemented, fixture-tested |
| NCA3 (header, key area, rights id, CTR sections, HierarchicalSha256 verification) | `fs/nca.*` | Implemented, fixture-tested, guest-execution-tested |
| NSP (PFS0 + common tickets), XCI (secure HFS0 partition) | `runtime/runtime.cpp` `LoadContent` | NSP guest-execution-tested; XCI implemented, untested (no fixture yet) |
| Updates (BKTR: AesCtrEx and indirect storage) and compressed NCAs | `fs/bucket_tree.*`, `fs/nca.*` | Implemented, tested with synthetic packages (`test_content`, `guest_content_update`); no real update tried |
| Game + updates + add-on content, control data, firmware fonts | `runtime/content.*` | Implemented, tested the same way |
| Sparse sections (only what the update uses is stored; the rest reads as zeros), SHA3-256 hash kinds (5, 6), hash layers left unencrypted (encryption 5, 6) | implemented (23 Dec 2026) | `test_content`, synthetic archives |
| **Compressed packages: NSZ, XCZ (`.ncz` archives)**; program segments compressed with ZBIC (flag bit 7, system 22.0.0+) | **missing** | The production engine plays NSZ and XCZ; a game in one of them cannot start on this engine yet. A zstd decoder is written but **not verified**, so it is not in the repository |
| NCA2/NCA0, XTS sections, personalized tickets, IVFC verification | — | Reported as not implemented |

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
  - the address space: 39 bits, 36 bits (64-bit programs of the first development kits), 32 bits with and without the
    alias region (without it the heap has its place). 42 bits is reported as not implemented.

## Keys and content

- **Where keys come from.** Keys come only from the user's own files, named on the command line
  (`nexus_run game.nsp --keys prod.keys [--title-keys title.keys]`). NEXUS never bundles, logs or
  prints a key. Error messages name a missing key, never a value; `test_fs` checks this.
- **Key selection.** The key generation is max(old, new) and the master key index is
  generation - 1.
  - The key area is decrypted with `key_area_key_{application,ocean,system}_XX`; key 2 is the
    section CTR key.
  - With a rights id, the title key comes from the package's common ticket (or title.keys) and is
    decrypted with `titlekek_XX`.
  - Deriving these keys from master keys and sources is not implemented, because the usual
    prod.keys files contain the derived keys.
- **What launching does.**
  - The program NCA's ExeFS (section 0) is fully hash-verified, then started through
    `LoadExeFs`.
  - Its RomFS (section 1) is kept for the file-system services.

## Updates, add-ons and firmware (since 22 Dec 2026)

`Runtime::LoadContent` takes the game's file and any number of further files (`nexus_run --extra`, and
`contents` in the engine library's start request).

- **Updates.** The newest update for the game is used. Its program NCA is read over the base game's, in
  the base's ExeFS and RomFS alike. The control data (name, save sizes) comes from the version in use.
- **Add-ons.** Every add-on of the game is listed by `aoc:u` and its files open through `fsp-srv`.
- **Firmware.** The user's own installed firmware (`--firmware`, or the engine's data folder) supplies
  the shared fonts.
- **Unreadable files** are named in the engine's notes, and the game starts without them.

`test_content` (93 checks) covers these with packages made by `tools/mknca.py` from synthetic keys,
including damaged tables. NEXUS's own tool writes those packages, so a real update is the next
independent check. It has to be made on the user's computer.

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

- **Content (`test_fs`, `guest_content_program.nca`, `guest_content_game.nsp`).**
  `tools/mknca.py` builds a program NCA and an NSP with a rights-id NCA and a common ticket.
  - It uses SYNTHETIC random keys, and encrypts with Python's `cryptography`, an AES
    independent of NEXUS's own.
  - hactool (SciresM, built locally from source; not part of the repository or CI) accepts the
    output with every hash GOOD. It decrypts the same ExeFS and RomFS, and the same NSP through
    its ticket.
  - The guest test program runs from inside both encrypted packages: 42/42 checks.
  - `test_fs` covers AES vectors, the header and key area, ExeFS verification, the RomFS tree,
    corruption, wrong or missing keys, and title keys from tickets.
  - Mutation checks: 9 of 9 planted bugs were caught. One (the RomFS sibling link) was caught
    only after the fixture gained sibling directories.
  - hactool's LZ4 decoder (liblz4's) decodes `mknso.py`'s output to the same segments, which
    independently confirms the compressor and the format.

**Limit.** There is no independent LZ4 encoder in the workspace, and none can be installed. The
decoder is therefore checked against hand-written blocks and NEXUS's own Python encoder, not
against liblz4. Real NSOs from the user's own dumps would be the next independent check; that has
to happen on the user's computer.
