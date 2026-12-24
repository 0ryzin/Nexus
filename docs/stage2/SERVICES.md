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
| `fsp-srv` | 1, 18, 22, 25, 27, 32, 34, 51, 53, 57-62, 67-71, 83, 200, 202, 203, 205, 400, 631, 1003-1006, 1008, 1011, 1014, 1016, 1017, 1200 (several saves committed together) | `ipc_vs_libnx` (test_fsp.c) |
| `fsp-srv` IFileSystem | 0-16 | same |
| `fsp-srv` IFile | 0-5 | same |
| `fsp-srv` IDirectory | 0-1 | same |
| `fsp-srv` IStorage | 0-5 (read-only) | same |
| `audctl`, `hidbus`, `ectx:aw/w/r`, `notif:a`, `btm:u`, `psm`, `ts`, `arp:r` | `more_services.cpp`: volumes, nothing on the Joy-Con's rail, error context (dropped), alarms (kept, never rung), Bluetooth LE (nothing found), a full battery | test_services.c (ts: none) |
| `nfc:mf:u` | a console without a reader | test_services.c |
| `fsp-srv` ISaveDataInfoReader, IDeviceOperator | 0; 0, 200 | same |
| `appletOE` (am, application side) | proxy 0-4, 11, 20, 1000 and the sub-interface commands listed in `am.cpp` | `ipc_vs_libnx` (test_boot.c) |
| `apm` | 0, 1; ISession 0, 1 | same |
| `set` | 0-6, 8, 11 | same |
| `set:sys` | 3, 4 (firmware version), 23, 37, 38 (no item is known), 77 | `ipc_vs_libnx` (test_services.c) |
| `lm` | 0; ILogger 0, 1 (log packets traced raw) | same |
| `acc:u0`, `acc:u1` | 0-6, 50, 51, 100-103, 110, 111, 130, 131, 140, 141, 150, 160; IProfile 0, 1, 10, 11; IAsyncContext; IManagerForApplication (no linked account) | same, test_services.c |
| `hid` | see `hid.cpp`: applet resource and shared memory, npad setup and activation, style-set events, six-axis and vibration settings | `ipc_vs_libnx` (test_hid.c), guest suite (svcMapSharedMemory) |
| `audout:u` | 0-3; IAudioOut 0-13 (DeviceOut, 48 kHz stereo Int16) | `ipc_vs_libnx` (test_audout.c) |
| `audren:u` | 0, 1, 2, 4; IAudioRenderer 0-10, 12, 13; IAudioDevice 0-8, 10-12 | `audren` (test_audren.cpp), `ipc_vs_libnx` (test_audren_ipc.c, libnx's own audio driver) |
| `aoc:u` | 2, 3, 5, 7-12, 50, 100, 101; purchase events (none) | test_services.c |
| `pl:u`, `pl:s` | 0-6 (shared fonts) | test_services.c |
| `ldr:ro`, `ro:1` | 0-4, 10 (modules at run time, NRR hashes checked) | test_services.c |
| `mm:u` | 0-7 (requests are remembered; no clock changes) | test_services.c |
| `caps:su` | 32, 203, 205, 210 (pictures written to the album folder) | test_services.c |
| `caps:u`, `caps:c` | 32, 33, list commands (nothing listed) | none |
| `nfp:user`, `nfc:user` | a console without a reader | test_services.c (nfp) |
| `audin:u` | list commands: no microphone; opening one is a gap | test_services.c |
| `fatal:u` | 0-2: the run stops with the game's error code | test_services.c |
| `erpt:c` | accepted, not kept | none |
| `nifm:u/a/s`, `bsd:u/s`, `sfdnsres`, `nsd:u/a`, `ssl`, `ssl:s` | airplane mode, see below | test_services.c (nsd: none) |
| `friend:*`, `prepo:*`, `bcat:*`, `ldn:u`, `pctl*`, `npns:u`, `ngct:u`, `ngc:u` | nobody, nothing sent, nothing delivered, no restrictions | test_services.c (npns, ngc: none) |
| am library applets | keyboard, error, player select, controller support, web pages, amiibo settings, Mii editor | test_services.c |
| `time:u` / `time:a` / `time:s` | 0-5, 20 (the shared memory games read the clocks from), 50, 51, 100-102, 200, 201, 300, 400, 401, 500, 501; ISystemClock 0-4; ISteadyClock 0, 2, 100-102, 200; ITimeZoneService 0-5, 100, 101, 201, 202: zones from the user's firmware or the system's database, the computer's own zone by default | test_boot.c, `time_zone` (16 zones against the C library, 1920 to 2099) |

## Status (24 Dec 2026)

**No service has been confirmed with a commercial game.** The only one tried that the engine is made for (Final Fantasy Resonance) stopped at `fsp-srv`
(docs/COMPATIBILITY.md). "Full" means: every command that ordinary games are known to use answers as documented, checked with NEXUS's own
programs, libnx's and devkitPro's examples. It does not say that a game works.

| State | Services |
|---|---|
| **Full** | `sm:`, `csrng`, `fsp-srv` as games use it, `apm`, `lm`, `pl:u/s`, `ldr:ro`, `ro:1`, `mm:u`, `audout:u`, `time:u/a/s`, `aoc:u`, `vi:m/s/u`, `appletOE`'s application side, `acc:u0/u1` without a linked account, `mii:e/u`, `hwopus` but SetContext, `ectx:*`, `psm`, `ts`, `arp:r` |
| **Partial** | `hid` (see its section; nothing on the Joy-Con's rail), `audren:u` (no manual rendering), `nvdrv` (no JPEG unit; H.264 and VP9 only), `set` (no keyboard tables), `set:sys` (what games ask), `caps:*` (pictures are written, lists are empty), `pdm:qry` (totals, no single events), `jit:u`, library applets (keyboard, error, player choice, controllers, web page, Mii editor; others are gaps) |
| **There, but answers that there is nothing** | network (`nifm`, `bsd`, `sfdnsres`, `nsd`, `ssl`: airplane mode), `friend`, `prepo`, `bcat`, `ldn:u`, `pctl`, `npns:u`, `ngct:u`, `ngc:u`, `nfc`, `nfp` (no reader), `irs`, `hidbus`, `audin:u`, `btm:u`, `notif:a`, `erpt:c` |
| **Missing** | `ns:*`, `lp2p:*`, `ec`; system calls for a program's own ports and sessions (0x40 to 0x44, 0x70 to 0x72) and 0x23; everything of the Switch 2 (`nx2:*`) |

Known limitations of all: 32-bit games run on an interpreter; timing is the host's; and see each section. When a game asks for something that is missing, it
stops with its name, or goes on with an error if the user chose so; both are in `independent/reports`.

## Start-up services (am, apm, set, lm, acc)

**What they return.** NEXUS's configured console state (`HostConfig`):
- language (default en-US) and region (default 1, USA);
- handheld or docked;
- one user account, "NEXUS", with a fixed id and a plain 256x256 JPEG icon generated by
  `tools/gen_avatar.py`.

These are settings, like a console's System Settings; nothing is taken from a real console.

**am.**
- The application starts in focus, with one FocusStateChanged (15) message pending.
  ReceiveMessage returns 0x680 when the queue is empty, which is what libnx waits for.
- PopLaunchParameter(PreselectedUser) provides the configured user once, in the format libnx's
  accountInitialize checks (magic 0xC79497CA); later pops return 0x480.
- EnsureSaveData creates the program's account save data for that user (see fsp-srv).
- Events nothing in NEXUS signals yet are real kernel events that simply never fire.

**From switchbrew (24 Dec 2026):** the performance configuration before a program chooses one is 0x00020003 (docked 0x00010001: that it is the
docked default is taken from its clocks); a storage read or written past its end answers 2128-0503 instead of stopping the game.

**Left as reported gaps, not guessed:**
- acc GetProfile for an unknown user;
- ISelfController::Exit (not yet wired to the front end).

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

- The other fsp-srv commands, for example: BIS, game card, content storage and system save data.
- A program that deletes one of its saves (25) has it moved to `<saves>/deleted/`, never erased.
- Save size limits and journal sizes; free space reports the host disk.
- Timestamps report the host's modification time for created, modified and accessed alike.

## hid

**Shared memory.** NEXUS writes the HID shared memory (0x40000 bytes, mapped read-only with
`svcMapSharedMemory`, which is now implemented). `tests/test_hid.c` compares every offset and
constant NEXUS uses with libnx's `hid.h` structures; the copy of `hid.h` is unmodified, in
`tests/third_party/libnx`.

**The connected controller.** It follows the console state and the application's choices:
- handheld: the Handheld npad, with Joy-Con attached;
- docked: a Pro Controller as player 1.

Either is connected only if the application supports that style and id. Connecting or
disconnecting signals the npad's style-set event.

**Updates.** Every 5 ms of emulated time (a kernel host timer), the npad's lifos advance:
- 17 entries, and consistent sampling numbers in the storage and the state;
- the connected style's lifo carries the input;
- the others report no input.

**Input.** It comes from `HostConfig::input`, to be connected to the NEXUS front end's controller
mapping (Steam Input, Xbox and Joy-Con support live there). Without it, the controller is
connected and nothing is pressed. Touch, mouse, keyboard and debug pad stay empty.

**Other commands.**
- Six-axis and vibration commands store their settings.
- Six-axis reports the sensor at rest; vibration is not yet played on the host.
- GetVibrationDeviceInfo reports a linear resonant actuator on the handle's side, with the values
  from libnx's enums.

## time

- **Time zone.** The console is where the computer is (`HostConfig::time_zone` overrides it). Zones are TZif files from
  the user's firmware (the time zone archive) or the system's database (`horizon/time_zone.h`). Without either, only UTC
  is known. A zone that does not exist gives the console's own "not found" result.
- **Clocks.** The system clocks follow the host's clock. The steady clock goes on between starts of NEXUS (games save its
  time points); its source id is fixed. Setting a clock is refused, as for any game. Games read the clocks from the
  shared memory of command 20, which holds them as offsets to the system tick.
- **Calendar conversion.** Calendar times are computed with the standard era-based civil-date
  algorithm. The checks include a leap day, weekday and day of the year, and dates before 1970.

## Known missing

| Service | What for | State |
|---|---|---|
| `hwopus` | all decode commands, one and several streams; SetContext is a gap | test_opus.c |
| `mii:u`, `mii:e` | list, random and ready-made characters, and all their other forms: packed, as stored, and those of the 3DS and Wii U (since 23 Dec 2026; the editor's commands are refused as on a console) | test_services.c |
| `irs` | every camera reports "unsupported": no controller NEXUS offers has one | test_services.c |
| `/dev/nvhost-nvdec`, `/dev/nvhost-vic` | films in games: H.264 and VP9, scaling and conversion (VIDEO.md); interlaced films, H.265 and VP8 are reported and not shown | test_video, test_nv.c |
| `/dev/nvhost-nvjpg` | JPEG by hardware, rare | can be opened and its fences are reached (24 Dec 2026); what it is given is not decoded, and told |
| `pdm:qry`, and `am` 110/111 | what was played, for how long and how often, on this engine only (`play_log.cpp`, `independent/play_log.txt`; since 23 Dec 2026). The lists of single events (0, 8 to 12) are gaps | test_services.c |
| `ns:*`, `lp2p:*`, `ec` | rare in games | missing |
| `jit:u` | games that translate another machine's code (*Super Mario 3D All-Stars* is known to): the game's plug-in runs on the interpreter, apart from the game (`jit_service.cpp`; since 23 Dec 2026). Not tried with a game's plug-in; its certificate is not checked | test_services.c, guest/jit_plugin.c |
| `set` 7, 9, 12 (the layout of a keyboard) | the only known tables come from the console's firmware: not copied | gap |
| `hidbus` | an attached ring controller | reported as not attached |
| manual audio rendering, audio input | rare | gap |
| online play, local wireless | needs a network | by design: airplane mode |

Any other service or command stops the game with a message naming it.

## The network: airplane mode (since 22 Dec 2026)

`horizon/offline_services.cpp` answers as a console in airplane mode with no linked Nintendo account and
no parental controls. That is a real state games handle, so nothing is invented:

- **Connections:** a request is refused at once with 2110-1111, and its event is signalled.
- **Sockets:** can be opened, bound and configured. Connecting or sending fails with "network unreachable".
  No name resolves.
- **Play reports** are read and dropped. Nothing leaves the computer.
- **Accounts:** a network account request answers 2124-0200 (no account linked).

## Library applets (since 22 Dec 2026)

A game opens the console's own screens as library applets (`horizon/applets.cpp`). The software keyboard
and error messages go to the front end when it offers dialogs (`HostConfig::dialog`); the game keeps
running meanwhile. Without a front end, the keyboard answers with its initial text or the player's name.
The NEXUS application shows both (`nexus_engine_dialog`, INTEGRATION.md).

**The inline keyboard** (since 23 Dec 2026) stays open beside the game, which tells it when to appear and draws its
picture itself. NEXUS answers its requests, but shows its own keyboard: there is no picture for the game to draw
(`GetIndirectLayerImageMap` gives the console's "nothing yet"). What the player types arrives as one change of the
text followed by the confirmation. A game that takes the keyboard away closes the NEXUS dialog too.

## Games of several programs (since 23 Dec 2026)

`ExecuteProgram` starts another program of the application (by its index) or the same one again, with the storages the
game left in the user channel. The process ends, and whoever runs it (`Session::Run`, `nexus_run`) starts the next
program in a new `Runtime` with a new renderer; window, controllers, sound and shader cache stay. All programs of an
application share its saves (`ApplicationOf`) and can read each other's data (`OpenDataStorageByProgramIndex`).
Checked by `test_engine_game` (a program that starts itself over inside the NEXUS window) and `test_content`.

## Shared fonts (since 22 Dec 2026)

`pl:u` hands out the fonts of the user's own firmware. A type that is missing gets the standard font.
With no font at all the game stops with a message. NEXUS ships no console font.

## audout and the audio core (since 22 Dec 2026)

- **What it is.** `audout:u` (`horizon/audout.cpp`) is the simple audio output that libnx's
  `audout*` calls use. It lists and opens "DeviceOut", 48 kHz stereo Int16; libnx's channel count
  2 << 16 is read as 2. An empty name opens the default.
- **Buffers.** An append reads the guest's `AudioOutBuffer` (next, buffer, size, data size, data
  offset) and queues at most 32. A started output plays its buffers in order from guest memory,
  at the output's volume (0..1). A buffer is released, and the buffer event signalled, when its
  last sample has been mixed. `GetReleasedAudioOutBuffers` returns the keys in release order.
  `Flush` releases the queued buffers unplayed. The played sample count counts mixed frames.
- **Refused, each as a gap with a message:**
  - other sample rates and channel counts;
  - other device names;
  - a non-zero data offset (its meaning is not confirmed);
  - more than 32 queued buffers.
- **The audio core** (`audio/core.h`) mixes every source every 5 ms of emulated time (a kernel
  host timer, 240 frames). Samples are clamped to 16 bits, and the clamping is counted. The mix
  goes to the host sink (`audio/sink.h`).
  - **Guest time drives it.** A buffer is released when its samples have been mixed in guest
    time, as on the console's audio clock, however fast the host runs.
  - **The sink** has a ring buffer and a device thread. Frames that do not fit are dropped and
    counted. A device period with too few frames is filled with silence and counted as an
    underrun.
  - **Back ends:** PulseAudio's simple API (also served by PipeWire, so the Steam Deck), then
    ALSA, both loaded at run time; WASAPI shared mode on Windows. `NEXUS_AUDIO=pulse|alsa|wasapi|none`
    chooses one. With none available, a silent sink is used and `nexus_run` prints why.
- **Tests:**
  - `test_audout.c` (33 checks, libnx's client layouts): list and open; two buffers over
    emulated time, released in order with the event; the played count; the exact samples at the
    sink, in order after 10 ms of silence while stopped; volume; flush; stop; and the refusals.
  - `test_audio` (20 checks): the ring and its overflow, a device thread (frames in order,
    underruns as silence, a clean stop), mixing and clamping, and the fallback where no sound
    server exists.
  - Mutation: releasing a buffer as soon as it starts playing fails 5 checks.
- **Not tested:**
  - **Real host sound output.** This machine has no sound device; the PulseAudio and ALSA back
    ends were loaded and failed cleanly with their reasons. WASAPI is built by CI on Windows and
    has not been run.

## audren, the audio renderer (since 22 Dec 2026)

- **What it is.** Most games use this service. The game describes voices, mixes, effects and sinks
  in one update buffer, and the renderer makes one frame every 5 ms of guest time. Sources and the
  differences from a console: `docs/research/AUDREN.md`.
- **Voices:** PCM 8/16/24/32-bit, float and ADPCM; queues of four wave buffers; loops with counts
  and regions; pitch and sample rate; two filters; volumes that change smoothly; a short fade when
  a voice stops.
- **Mixing:** sub mixes in any order, splitters (with filters from revision 12), the final mix.
- **Effects:** buffer mix, aux, delay, reverb, I3DL2 reverb, biquad, limiter (with statistics),
  capture, compressor.
- **Sinks:** the output device (six channels are brought down to stereo) and circular buffers.
- **Output devices** (`IAudioDevice`): the list, volumes and active device. The active one follows
  handheld or docked mode, and its volume is applied.
- **Tests:**
  - `test_audren` (229 checks) builds updates byte by byte for revisions 1 to 15 and checks the
    samples. 300 randomly damaged updates run under the sanitizers.
  - `test_audren_ipc.c` (43 checks) drives the service with libnx's unmodified audio driver. It
    found a real mistake: an unused voice entry has id 0, and NEXUS took it to mean voice 0.
- **Not tested:** a game, or real speakers.

## Opus, Miis and the infrared camera (since 22 Dec 2026)

- **`hwopus`** decodes with libopus 1.5.2 (`third_party/opus`, unmodified, BSD), in its floating-point
  build. The console's decoder may round differently in the last bits. The reported decode time is the
  host's. `test_opus.c` encodes tones with libopus and checks every sample.
- **`mii`**: the player's own Miis are the ones made in NEXUS's Mii editor; the engine reads the database
  the application writes and never changes it. The eight ready-made characters are NEXUS's own simple
  faces, not Nintendo's. Random characters stay in the documented ranges.
- **`irs`**: games that need the right Joy-Con's camera are told that the controller has none.

## Losing and finding the output device (since 22 Dec 2026)

`HostSink` (`audio/sink.h`) keeps trying when there is no output device, and opens one again after
it goes away. On Windows it also follows a change of the default device. Checked with a simulated
device in `test_audio`; not tried with real hardware.

## Verification

- **`tests/test_boot.c`:** 50 checks, including time.
- **`tests/test_hid.c`:** 45 checks: the layout against libnx, activation, the handheld and docked
  controllers, the lifo over emulated time, host input and events.
- **Guest suite** (now 51 checks per program): maps hid's shared memory with
  `svcMapSharedMemory` and checks its result codes. These are InvalidSize, InvalidNewMemoryPermission
  and InvalidMemoryRegion, plus the memory type and permission and unmapping, as 64-bit, ARM and
  Thumb code, on the interpreter and the recompiler. It follows libnx's appletInitialize and accountInitialize
  sequences (proxy, sub-interfaces, events, focus, messages, the launch parameter through
  IStorage/IStorageAccessor with auto-select buffers), then acc, set, apm and lm. 6 of 6
  effective planted bugs were caught.

- **`tests/test_fsp.c`** drives fsp-srv through libnx's IPC client code, as a domain, the way
  nn::fs uses it: 55 checks.
  - It uses a scratch SD card and save folder, and an in-memory RomFS.
  - It covers every implemented command, every result code listed above, the on-disk save
    layout, discarding uncommitted changes, committing, and recovery from an interrupted
    commit.
- **Mutation checks:** 9 of 9 planted bugs were caught. One (not clearing a stale working copy)
  was caught only after the interrupted-commit case was added.
