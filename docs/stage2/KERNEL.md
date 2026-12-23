# NEXUS kernel: integration architecture (Stage 2, package E)

Status: **designed**, with the foundation **implemented and unit-tested** (`engine/nexus/kernel`).
Nothing here is integrated into the NEXUS Engine, and no Switch software has run on it. The
engine's existing kernel (`core/hle/kernel`, upstream-derived) is untouched and stays in use.

This document is the plan the kernel is built to. It says what each part does, which interface it
uses, and what has to be confirmed before it is implemented. It is original NEXUS work written from
public documentation of Horizon's guest-visible behaviour (mainly switchbrew, see Sources). It is not
derived from the upstream kernel code.

## 0. What exists today

| Part | Status | File |
|---|---|---|
| Result codes | implemented, unit-tested (values from switchbrew's Error codes page) | `kernel/result.h` |
| Handle table | implemented, unit-tested, mutation-checked | `kernel/handle_table.*` |
| SVC dispatch, CPU-to-kernel boundary | implemented, unit-tested | `kernel/svc.*`, `kernel/cpu_bridge.*` |
| HIPC layout | implemented, unit-tested; now also used by real guest IPC | `kernel/hipc.*` |
| Processes, threads, deterministic scheduler, virtual clock | implemented, **guest-execution-tested** | `kernel/kernel.*`, `kernel/process.h`, `kernel/thread.h` |
| SVCs added 22 Dec 2026: SetMemoryAttribute, Map/UnmapPhysicalMemory (from the NPDM's system resource), GetResourceLimitLimitValue/CurrentValue, SetThreadActivity, GetThreadContext3, Map/UnmapTransferMemory, Create/ControlCodeMemory and the permission lock (23 Dec), SendSyncRequestWithUserBuffer; GetInfo's resource limit, idle ticks, system resource sizes, exception context, application flag, thread ticks | implemented, **guest-execution-tested** (76 checks per program: AArch64, ARM and Thumb; interpreter and JIT; with and without a system resource) | `kernel/svc_impl.cpp` |
| SVCs (37 before that): heap, QueryMemory, SetMemoryPermission, Map/UnmapMemory, threads, priorities, core masks, events, WaitSynchronization, CancelSynchronization, ArbitrateLock/Unlock, condition variables, WaitForAddress/SignalToAddress (types 0-2 / 0-1), GetSystemTick, GetInfo (documented types used by programs), OutputDebugString, Break, ConnectToNamedPort, SendSyncRequest, ExitThread/ExitProcess | implemented, **guest-execution-tested** (each one called by `guest/kernel_test.c`, counted by the test) | `kernel/svc_impl.cpp` |
| IPC to host services: HIPC parse, CMIF framing, move/copy handles, B/C output buffers, CMIF control QueryPointerBufferSize | implemented, guest-execution-tested | `kernel/ipc.*` |
| Services: `sm:` (RegisterClient, GetServiceHandle), `csrng` (GenerateRandomBytes) | implemented, guest-execution-tested | `horizon/` |
| NRO loader, runtime, `nexus_run` | implemented, guest-execution-tested | `loader/`, `runtime/`, `tools/nexus_run.cpp` |
| Not yet | sessions and ports served by the game's own code (SVCs 0x40-0x44, 0x50), code memory for programs with their own JIT (0x4B, 0x4C), asynchronous requests (0x23), multi-threaded scheduling on the host, exception delivery to guest handlers. Each stops with its name | |

**Guest execution (2026-12-09):** `guest/kernel_test.c` is a purpose-built AArch64 program
(source in the repository; freestanding; clang + lld). It runs as guest code on the NEXUS CPU
interpreter, kernel and services (`nexus_run`), executes about 85 000 guest instructions, and
passes 41 of its own checks. The `guest_kernel` ctest requires all of them, a normal process
exit, and that each listed SVC was actually called (for example ArbitrateLock about 1 400 times).
Mutating the kernel (mutex hand-off, ArbitrateLock tag check, timeouts, condition key, csrng,
cancellation) makes that test fail. This is the first software that runs on NEXUS's own
implementation; it is not a game and says nothing about game compatibility.

### NEXUS choices (not pinned down by documentation; to verify against real software)

* Process layout for programs without NPDM (`Runtime::DefaultLayout39`), main thread stack 1 MiB,
  priority 44, total memory 3 GiB.
* svcMapMemory also removes access to the source pages (switchbrew documents only the Locked
  attribute).
* svcQueryMemory above the address space reports one Inaccessible region.
* A condition-variable wait that times out returns TimedOut without reacquiring the mutex.
* sm: GetServiceHandle before RegisterClient, and requests for services NEXUS does not implement,
  stop the process as NEXUS gaps (the console's results are not documented).
* Virtual time: 1 instruction = 1 cycle at 1020 MHz; equal-priority threads are time-sliced.

## 1. Principles

1. **No fake behaviour.** The kernel never answers with a made-up success or result. An SVC
   without a handler, an IPC command a NEXUS service does not implement, and an instruction the
   CPU does not implement all stop the process with a diagnostic naming the gap. A game that hits
   a gap fails visibly; it does not run on with wrong state.
2. **The interpreter is the execution baseline.** The kernel talks to the CPU only through
   `cpu::State`, `cpu::Interpreter::Run` and `cpu::HaltInfo`. A recompiler will implement the
   same contract (load a State, run, report why it stopped, store the State), so it can be tested
   slice by slice against the interpreter.
3. **One guest memory model.** Processes own a `mem::AddressSpace`, the same object the CPU reads
   and writes through `GuestMemory`. The kernel, services and later the GPU all access guest memory
   through it. Nobody keeps raw host pointers except through `HostSpan`, under its documented rules.
4. **Deterministic first.** Phase 1 runs all emulated cores on one host thread with virtual time,
   so a run can be reproduced exactly for tests and debugging. Multi-threaded execution comes later
   behind the same interfaces.
5. **Verified against the guest-visible contract.** The kernel is checked against register ABIs,
   result codes and message layouts that guest software depends on. Each value carries its source,
   and values that are not yet confirmed are marked as such in the code.

## 2. Layering

```
          guest code (game, sysmodules)                       EL0 on hardware
 ─────────────────────────────────────────────────────────────────────────────
  cpu::Interpreter (one per emulated core)   ── HaltInfo ──►  cpu_bridge: RunSlice / Classify
        │ GuestMemory                                            │ GuestEvent
        ▼                                                        ▼
  mem::AddressSpace (per process) ◄────── kernel: SvcTable → SVC handlers
        ▲                                       │        │          │
        │ HostSpan / Read / Write               │        │          │
  services (host ServiceHandlers) ◄── IPC ──── ports/sessions   Scheduler + Clock
        and real sysmodules (guest)             │                   │
                                         HandleTable / KObjects ◄───┘ waits, wakes
```

## 3. CPU-to-kernel communication

### 3.1 The run loop

A core runner owns one `cpu::Interpreter` per emulated core per process. The `Interpreter` is
bound to one `GuestMemory`; it holds a few hundred bytes of state and no translation cache, so one
interpreter per process per core costs little. A recompiler will want to share code caches per
process, and that fits the same split. One step of a core:

1. `Scheduler::Next(core, &budget)` picks a thread and an instruction budget.
2. `RunSlice(interpreter, thread.context, budget)` loads the thread's registers, runs, stores them
   back and returns a `GuestExit`.
3. The kernel handles the event (below), then the scheduler decides again.

### 3.2 Events

| `GuestEvent` | From | Kernel action |
|---|---|---|
| `Svc` | `SVC #imm` (PC already after it) | Capability check (the SVC must be allowed by the process's NPDM), then `SvcTable::Dispatch` |
| `SliceEnd` | budget used | Preemption point: back to the scheduler |
| `DataAbort`, `InstructionAbort` | `HaltInfo::addr/access/fault` | The program's own exception handler: its entry point is run again with the kind of fault in X0 and a record in the process local region in X1; `svcReturnFromException` puts back what the record then holds, or ends the program (`Kernel::EnterUserException`, since 23 Dec 2026). One thread at a time. A second fault in the handler ends the program; the report names the first fault too |
| `UndefinedInstruction` | `UDF`, invalid encodings | As for aborts: a guest exception |
| `Breakpoint` | `BRK` | Debugger if attached, otherwise a guest exception |
| `NotImplementedInstruction` | an instruction NEXUS does not implement | **Not a guest event.** Stop the process and report the instruction (`HaltInfo::what`). Never skipped |

### 3.3 Registers and the SVC ABI

- Arguments come in X0–X7. Outputs are W0 (Result) and X1–X7, as switchbrew documents per SVC.
  `SvcCall` reads and writes the thread's saved `cpu::State` directly. A 32-bit output zeroes the
  upper half, as a W-register write does on hardware.
- A handler must read every input before writing an output, because W0/X0 is both an input and the
  result register for many SVCs. (The SVC dispatch test caught exactly this mistake in its own
  fixture.)
- **To confirm before implementing the SVCs:** what Horizon does with registers that are not
  outputs (preserved or cleared). Until this is confirmed from documentation, NEXUS preserves them,
  which is the conservative choice for guest code.
- Pseudo-handles 0xFFFF8000 (current thread) and 0xFFFF8001 (current process) are resolved in the
  SVC layer for the SVCs that accept them, not in the handle table. switchbrew notes that, for
  example, svcWaitSynchronization does not accept them.

### 3.4 Exclusive monitor, counter, instruction cache

- `RunSlice` clears the local exclusive monitor on entry. A slice boundary is a kernel entry and
  exit, where an OS clears the monitor so that a store-exclusive cannot pair with another thread's
  load-exclusive. Guest code retries a failed store-exclusive, so this is always safe. A global
  monitor across cores (multi-threaded phase) belongs to the memory layer and is not designed yet.
- `CNTVCT_EL0` reads `Interpreter::read_counter` when the kernel sets it, so time moves within a
  slice. In phase 1 the clock is virtual: ticks advance with executed instructions at a fixed
  rate. This makes runs deterministic. Pacing against the host clock comes with the frame-timing
  work.
- `IC IVAU` already calls `Interpreter::on_icache_invalidate`. The recompiler will use it, together
  with `AddressSpace` write observers, to drop stale translations (self-modifying and JIT-generated
  guest code, `svcControlCodeMemory`).

## 4. Processes and threads

### 4.1 Process

`kernel::Process` owns its `AddressSpace`, `HandleTable`, threads, `Capabilities` (allowed SVCs,
core mask, priority range, handle table size) and `Layout` (code, alias, heap, stack and TLS/IO
regions for its 32/36/39-bit address space). All of these come from the loader reading the title's
NPDM and NSO/NRO headers. Nothing is guessed: if the loader cannot determine a value, process
creation fails.

States: Created → Running → Exiting → Exited. A process is a sync object and signals on state
changes (documented for svcWaitSynchronization). It is created by the loader (the first
implementation) or by `svcCreateProcess` (needed later, for sysmodules run as guest code).

### 4.2 Thread

`kernel::Thread` holds its saved `cpu::State`, priority (0 highest … 63 lowest, limited by the
process capabilities), ideal core and affinity mask, its TLS address (also in `TPIDRRO_EL0`), state
(Created, Runnable, Waiting, Suspended, Terminated) and wait bookkeeping.

- TLS: 0x200 bytes per thread, and the first 0x100 bytes are the IPC message buffer (libnx's
  documented layout; confirm against the kernel's TLS page allocation when the loader lands). TLS
  slots are carved from pages in the process's TLS/IO region.
- svcCreateThread (X1 entry, X2 argument, X3 stack top, W4 priority, W5 processor id → W1 handle)
  builds the context: PC = entry, X0 = argument, SP = stack top, TPIDRRO_EL0 = TLS. Validation
  order and results follow the switchbrew result list for the SVC.
- A terminated thread is signaled (waiters on its handle wake). Its handle stays valid until it is
  closed.

## 5. Kernel objects and handles

- Every object is a `KObject` owned by `shared_ptr`. Handle tables, IPC messages in flight and
  other objects hold references. An object dies when the last reference goes, which is the
  behaviour guest code sees for close-then-use.
- `HandleTable` (implemented): handles are opaque to guest code apart from three rules: 0 is never
  valid, pseudo-handles are never returned, and a closed handle stops working. NEXUS's encoding
  (15-bit slot, 15-bit nonzero generation, top two bits zero) guarantees all three, and rejects
  stale handles after slot reuse. Capacity comes from the NPDM (at most 1024).
- The handle-table-full result is **unverified** (0xD201 is recalled, not sourced). It is marked
  in `result.h` and must be confirmed before a game can rely on it.
- IPC handle transfer: *copy* adds a new handle to the same object in the receiver's table; *move*
  adds it to the receiver's table and closes it in the sender's. Both happen atomically with
  message delivery: if the receiver's table is full, nothing is transferred.

## 6. Events and synchronisation

All blocking goes through the `Scheduler`. It holds one lock that also protects every
`SyncObject`'s waiter list, so "check signaled, else sleep" cannot race with "signal, wake
waiters".

- **svcWaitSynchronization** (X1 handles, W2 count, X3 timeout → W0, W1 index): at most 0x40
  handles (otherwise OutOfRange, per switchbrew). If any object is signaled it returns at once with
  the lowest such index. A timeout of 0 polls. Otherwise the thread blocks until signaled (Success,
  index), the deadline passes (TimedOut), CancelSynchronization arrives (Cancelled) or the thread
  is being terminated (TerminationRequested). The waker writes W0/W1 into the saved context before
  the thread runs again. This is the `SvcStatus::Blocked` protocol.
- **svcCancelSynchronization**: interrupts the thread's current wait, or makes its next wait
  return Cancelled at once (documented on switchbrew).
- **Events**: svcCreateEvent returns a writable and a readable handle to one event.
  SignalEvent/ClearEvent act on the writable side, ResetSignal on the readable side (and on
  processes). Waiting happens on the readable side.
- **Address arbitration**: ArbitrateLock/ArbitrateUnlock (user-space mutexes, the waiter flag kept
  in the mutex word), WaitProcessWideKeyAtomic/SignalProcessWideKey (condition variables), and
  WaitForAddress/SignalToAddress (address-based waits). These operate on guest memory words through
  the AddressSpace, under the scheduler lock. **The exact word formats (owner handle, waiter bit)
  and the arbitration/signal type numbers must be taken from documentation before implementation.**
  (Done since: wait types 0 to 2, signal types 0 to 2. Type 2 also changes the word so that it says who still waits:
  +1 without a waiter, -1 when all that wait are woken, -2 when `count` is 0 or less, unchanged when some keep waiting.)
- **SetThreadCoreMask's special cores** (23 Dec 2026): -1 any core of the mask, -2 the process's own core, -3 keep the ideal
  core and change only the mask.
- Timeouts are deadlines on the virtual clock. The scheduler wakes expired waiters when it picks
  the next thread, and shortens a slice budget so a deadline is not overshot by more than one
  slice.

## 7. IPC and HIPC

### 7.1 Objects

Ports (server/client), sessions (server/client, plus "light" sessions), named ports
(svcConnectToNamedPort, e.g. the service manager "sm:"), svcCreateSession/svcAcceptSession and
svcReplyAndReceive, as listed on switchbrew.

### 7.2 Request path (svcSendSyncRequest)

1. The client's message is read from its TLS buffer (or its user buffer for the WithUserBuffer
   variants) through the client's AddressSpace and parsed with `hipc::Parse`. A malformed message
   is an error to the client, not a crash of the kernel.
2. Translation into the server's terms:
   - Handles: copy or move into the server's table (section 5).
   - X (Pointer) data is copied into the server's receive list (C) buffers. A single C descriptor
     (mode 2) takes all X data; mode ≥ 3 gives one buffer per index. If the data does not fit, the
     request fails with the documented "receive list" error (switchbrew mentions 0xCE01 for this;
     to be confirmed and named before use).
   - A/B/W buffers are mapped into the server's address space. switchbrew documents A as read-only
     and B as read-write in the server. With `AddressSpace` this is a `Map` of the client's
     MemoryBlock pages at a server address, with no copy. The mapping is removed on reply.
   - The process id is inserted when the client asked to send it.
3. The client thread blocks (`SvcStatus::Blocked`) until the reply arrives or the session closes
   (SessionClosed).
4. The reply is translated back the same way (replies may not use A/B/W, per switchbrew), written
   to the client's buffer, and the client is woken with the server's Result.

### 7.3 Servers: guest or host

A ServerSession is served either by guest code (a real system module on the NEXUS CPU, calling
svcReplyAndReceive) or by a host `ServiceHandler`, which is NEXUS's own implementation of a Horizon
service written from public documentation. The client cannot tell the difference. Rules for host
services:

- A port or service name is registered only when its implementation exists. There are no stub
  registrations.
- Every command a host service accepts must behave like the real one. A command it does not
  implement returns `HandlerStatus::NotImplemented`, and the kernel stops the client process
  naming the service and the command. It never returns an invented result.
- CMIF (the raw-data protocol inside HIPC: "SFCI"/"SFCO" headers, command ids, domains) is parsed in
  the service layer, not in the kernel. The kernel copies raw data unchanged.

### 7.4 HIPC layout: verification status

`kernel/hipc.*` implements the header, handle descriptor and X/A/B/W/C descriptor packing exactly
as the switchbrew table gives it. The tests check words built by hand from that table, truncation
at every length, 20 000 random round trips, refusal of values that cannot be represented, and that
mutations of the bit packing are caught. **Limit:** the reference and the implementation both come
from the same reading of one table, so a misreading would be consistent in both and pass.

**Update (09 Dec 2026).** This is now checked against an independent implementation.
`tests/test_ipc.c` (ctest `ipc_vs_libnx`) builds every message with libnx's own client code: its
`sf/hipc.h`, `cmif.h`, `tipc.h` and `service.h`, unmodified, in `tests/third_party/libnx`. libnx
also parses every NEXUS reply.

What it covers:
- sm: over TIPC and over CMIF (RegisterClient with the PID, GetServiceHandle moving a handle);
- CMIF input/output, B buffers and pointer-buffer size;
- CloneCurrentObject(Ex) and CopyFromCurrentDomain;
- ConvertCurrentObjectToDomain, domain requests to root and sub-objects, domain input objects,
  output objects as ids, failing commands, and domain Release and session Close;
- TIPC with output data.

Mutation checks: 5 of 7 planted IPC layout bugs were caught. The two misses:
- extra bytes taken as domain input, which no command can observe;
- the output object count in the domain response header, which libnx does not read. It
  addresses the objects by position.

The test is GNU C, so it is built with GCC/Clang only; the Windows clang-cl build skips it.

**Status.** HIPC and CMIF are differentially tested against libnx. Domains and TIPC are
implemented in `kernel/ipc.cpp` for host services. Guest-code servers (svcReplyAndReceive) are not
implemented yet.

## 8. Guest memory mapping and permissions

Built on the existing `mem::AddressSpace` (implemented and tested in an earlier package):

- **Regions and states**: each page carries a `tag`. The kernel stores the Horizon MemoryState
  there (and the attribute bits it needs), so svcQueryMemory answers from the same map the CPU
  uses. The numeric MemoryState/attribute values are taken from switchbrew when svcQueryMemory is
  implemented; they are not invented in advance.
- **Heap** (svcSetHeapSize): grows and shrinks a mapping at the start of the heap region in whole
  pages, read-write.
- **svcMapMemory/UnmapMemory** (stack aliasing): maps the same MemoryBlock pages at the alias
  address and marks the source as unavailable to the process. This is exactly the "one block,
  several mappings" model `AddressSpace` was built for.
- **Shared, transfer and code memory**: a MemoryBlock referenced by the kernel object and mapped
  into one or more address spaces. Code memory (svcCreateCodeMemory/ControlCodeMemory) maps the
  same block once writable and once executable, and the write side reports to the recompiler
  through write observers.
- **Transfer memory (implemented)**: svcCreateTransferMemory keeps the pages where they are. The
  source gets attribute Locked and the permission given (none, R or RW; switchbrew forbids
  execute) until the TransferMemory object is destroyed, i.e. when its last handle closes,
  including the copy a host service holds. The checks on the source (a transferable state, no
  attribute, RW) and their result codes follow svcMapMemory's and are NEXUS choices.
  svcMapTransferMemory (for guest-code servers) is not implemented yet. Host services receive
  copied and moved handles of a request as objects (`CmifContext::in_copy`/`in_move`); a handle
  that is not open fails the request with InvalidHandle (NEXUS choice, not documented).
- **Permissions**: user permissions map to `PermR/W/X`. Faults come back from the CPU as aborts
  (section 3.2). Combinations Horizon refuses (switchbrew notes that write-only and execute
  permissions are rejected by svcSetMemoryPermission) are refused in the SVC, before reaching
  `AddressSpace`.
- **GPU and services** access guest memory through `HostSpan` (contiguous, permission-checked) or
  `Read`/`Write`. Device (SMMU) address spaces are a later GPU-side design.

## 9. Scheduling and execution control

- Horizon's model: four cores, priorities 0 (highest) to 63, per-core run queues, threads pinned by
  ideal core and affinity mask, and yield variants of svcSleepThread (0, -1, -2). The exact
  behaviour of each yield variant and of preemption is to be confirmed from documentation when
  implemented; `YieldKind` names them without fixing their semantics.
- **Phase 1 (next to implement)**: a deterministic scheduler on one host thread. It visits cores 0–3
  in order and runs each core's highest-priority runnable thread for a fixed instruction budget.
  The virtual clock advances by the instructions executed. Waits, timeouts and wakes are exact on
  that clock, and the same input produces the same execution.
- **Phase 2**: one host thread per emulated core, the same `Scheduler` interface, the global
  exclusive monitor, and host-time pacing. Only needed once correctness is established and
  performance work starts.
- Execution control (svcSetThreadActivity, svcSetProcessActivity, termination) goes through the
  scheduler: a thread is never stopped in the middle of an instruction. It is paused at its next
  slice or SVC boundary, which `RunSlice` makes explicit.

## 10. Order of implementation (proposed)

1. Loader for a minimal homebrew NRO/NSO + NPDM → Process, Layout, Capabilities (no keys or
   firmware needed for homebrew; real titles stay on the user's computer and are never committed).
2. Phase-1 scheduler and virtual clock; threads (Create/Start/Exit/Sleep/GetThreadPriority…),
   events, WaitSynchronization, CancelSynchronization.
3. Memory SVCs: SetHeapSize, QueryMemory, SetMemoryPermission, MapMemory/UnmapMemory.
4. Address arbitration and condition variables, once their documented formats are confirmed.
5. Sessions and HIPC translation, with the service manager (`sm:`) as the first host service,
   implemented fully, not stubbed.
6. A first end-to-end test: a small homebrew program built for the purpose (source in the repo, no
   proprietary code) that prints through svcOutputDebugString and exits, run entirely on the NEXUS
   CPU and kernel. Only after this does NEXUS run any Switch software on its own implementation,
   and only that program.

## 11. Open questions (to resolve from documentation before the related code is written)

- Registers that are not SVC outputs: preserved or cleared by Horizon?
- Handle-table-full result value (0xD201 recalled, unsourced).
- The result for connecting to an unregistered named port.
- MemoryState / MemoryAttribute numeric values and the MemoryInfo layout for svcQueryMemory.
- Mutex word and condition-variable formats, arbitration and signal type numbers.
- Yield and preemption semantics; the priority used for the main thread (from the NPDM).
- The receive-list overflow result (0xCE01 mentioned on switchbrew).
- TLS allocation details (slot size 0x200, IPC buffer at offset 0, 0x100 bytes).

## Sources

- switchbrew, SVC: https://switchbrew.org/wiki/SVC (SVC numbers, names, register lists, result
  codes; read 2026-12-09).
- switchbrew, HIPC: https://switchbrew.org/wiki/HIPC (message layout, descriptor packing, C
  descriptor modes, buffer permissions; read 2026-12-09, page revisions as cited in `hipc.h`).
- Arm Architecture Reference Manual for A-profile (exception model, exclusive monitors), as for the
  CPU work.

## 32-bit processes (AArch32)

A process whose layout has `address_bits == 32` runs AArch32 threads: `CreateThread` sets
`State::aarch32`, takes SP from R13 and selects Thumb from bit 0 of the entry address, and the
scheduler runs such threads on a per-core `A32Interpreter` (`Kernel::Interpreter32For`). Layout
(`Runtime::DefaultLayout32`): alias (map) region 0x40000000 and heap region 0x80000000, each
0x40000000 bytes, as switchbrew's Memory layout gives for the 32-bit default branch without ASLR;
code at 0x200000 and stack/TLS above the heap are NEXUS choices.

SVCs from a 32-bit thread go through `kernel/svc32.cpp`: `Svc32Enter` builds the 64-bit register
view from the "Argument32" table of https://switchbrew.org/wiki/SVC (64-bit values split across two
registers, moved arguments), the shared SVC implementation runs, and `Svc32Leave` maps the outputs
back and restores every other register. SVCs not in the table use Rn for Xn. Blocking SVCs need no
special case: their late results are R0/R1 in both conventions.

**On the recompiler.** With `KernelOptions::use_jit`, 32-bit threads use the process's `jit::Jit`
as 64-bit threads do; the Jit follows `State::aarch32`/`thumb` per block. `nexus_run --aarch32 --jit`
produces exactly the same guest output, kernel statistics and instruction count as the A32
interpreter (ctests `guest_{arm,thumb}_jit_same_as_interpreter`).
