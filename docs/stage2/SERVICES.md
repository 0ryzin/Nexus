# NEXUS Horizon services (stage 4)

These are NEXUS's own service implementations (`engine/nexus/horizon`), written from switchbrew.
Argument layouts are cross-checked against libnx's client sources, and result-code numbers against
switchbrew's error table and Atmosphère's `fs_results.hpp` (numbers only). A command that is not
implemented stops the program with a named NEXUS gap; it is never answered with an invented
result.

| Service | Commands implemented | Verified by |
|---|---|---|
| `sm:` | RegisterClient, GetServiceHandle (CMIF and TIPC) | `ipc_vs_libnx`, guest suite |
| `csrng` | GenerateRandomBytes | guest suite |
| `fsp-srv` | 1, 18, 22, 51, 200, 1003-1006 | `ipc_vs_libnx` (test_fsp.c) |
| `fsp-srv` IFileSystem | 0-14 | same |
| `fsp-srv` IFile | 0-4 | same |
| `fsp-srv` IDirectory | 0-1 | same |
| `fsp-srv` IStorage | 0, 4 (read-only RomFS) | same |

## fsp-srv

**Paths.**
- Horizon paths are normalised and confined to the mount's host folder.
- These are refused with the console's codes:
  - `..` above the root (DirectoryUnobtainable, 2002-6006);
  - a missing leading `/` (InvalidPathFormat, 6005);
  - `: * ? < > | \` and control characters (InvalidCharacter, 6004);
  - paths longer than 0x300 bytes (TooLongPath, 6003).

**Files.**
- A file open for writing cannot be opened again, and an open file cannot be deleted or renamed
  (TargetLocked, 2002-0007).
- Reads are clamped to the end of the file; an offset past the end is OutOfRange (3005).
- Writing past the end needs the append mode (otherwise 6201).
- Read and write permissions follow the open mode (6202 and 6203).

**SD card.** The folder given to `nexus_run --sd DIR` (or `LaunchOptions::sd_root`).

**Save data.**
- Kept under `--saves DIR`, as
  `<space>/<application id>/<type>_<user id>_<system save id>_<index>/committed`.
- This folder is separate from the production engine's saves, so the independent engine never
  touches them.
- Opening a save copies `committed` to a `working` copy, and every write goes there.
  - `Commit` replaces `committed` with the working copy. The old tree is kept as `previous` until
    the swap completes, and is restored on the next open if the swap was interrupted.
  - Closing without `Commit` discards the changes, as on the console.
  - A save can be mounted only once at a time (TargetLocked).
- Opening a save that does not exist returns TargetNotFound (2002-1002). Creating it is
  `CreateSaveDataFileSystem` (and, later, am's EnsureSaveData).

**RomFS.** `OpenDataStorageByCurrentProcess` returns the decrypted RomFS image of the program
launched from an NCA/NSP/XCI. Without one it is a NEXUS gap.

## Not yet implemented

- The other fsp-srv commands, for example: BIS, game card, content storage, save data info
  readers, system save data, `OpenPatchDataStorageByCurrentProcess`, and `OpenDataStorageByDataId`
  (shared system archives).
- Save size limits and journal sizes; free space reports the host disk.
- Timestamps report the host's modification time for created, modified and accessed alike.

## Verification

- **`tests/test_fsp.c`** drives fsp-srv through libnx's IPC client code, as a domain, the way
  nn::fs uses it: 55 checks.
  - It uses a scratch SD card and save folder, and an in-memory RomFS.
  - It covers every implemented command, every result code listed above, the on-disk save
    layout, discarding uncommitted changes, committing, and recovery from an interrupted
    commit.
- **Mutation checks:** 9 of 9 planted bugs were caught. One (not clearing a stale working copy)
  was caught only after the interrupted-commit case was added.
