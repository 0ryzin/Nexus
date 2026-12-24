# Threads of the independent engine

State on 22 Dec 2026: **the GPU has its own thread when NEXUS runs a game** (`LaunchOptions::gpu_thread`, on by default
in `abi/session.cpp`; `NEXUS_GPU_THREAD=0` turns it off), and **each emulated core has one** on hosts with four
processors or more (`LaunchOptions::core_threads`; `NEXUS_CORE_THREADS=0` or `1` decides). The deterministic scheduler
(`kernel.cpp`), where one host thread runs the four cores in turns, stays for tests and for smaller hosts.
Tests keep the GPU's work inside the guest's own requests, which gives the same run every time; `ipc_vs_libnx_gpu_thread`
and `vk_residency_thread` cover the thread.

## The GPU on its own thread

- **Work.** `nvdrv` puts GPFIFO entries, syncpoint increments and waits in an inbox; the GPU thread moves them to the
  channels and runs them. Showing a frame is work of the same thread, in the same order: the window's refresh no
  longer holds the CPU, and a buffer that the game gets back is only drawn to after it was shown.
- **One lock** (`Gpu`'s) for channels, address spaces, `nvmap` and the renderer. The GPU thread lets others in
  between methods when somebody waits.
- **Events.** A syncpoint that a guest event waits for is signalled on the kernel's thread: `Kernel::Post`, which also
  wakes the kernel when it idles.
- **Errors** belong to a channel, as without the thread: that channel runs nothing more, the others go on. The first
  request that touches the GPU afterwards reports the error, once; later submissions to that channel are refused.
- **Fences.** A submission or a frame may wait for a syncpoint that is not reached yet. A frame whose fence is not
  reached stays queued while the GPU has work; when it has none left, nothing can reach the fence any more, and that is
  reported.
- **Idle.** `Kernel::host_work` counts while the GPU thread works, so a guest that only waits for the GPU is not taken
  for a deadlock. (`host_input` is the same for the user: dialogs.)
- Checked with ThreadSanitizer (GCC). The software Vulkan driver, LLVM and libxcb are not built for it and are left out.

## Guest memory between threads

Guest code reaches memory through host pointers in the recompiler's table (TLB), so a page that becomes watched or
held (`GuestMemory::Watch`, `Hold`) while guest code runs needs a handshake:

1. the GPU thread sets the page's flags, then raises `GuestAccessEpoch`;
2. it waits until every emulated core has seen that value or is outside generated code. Generated code runs for one
   slice at most (20,000 instructions), and every helper that generated code calls empties the table when the epoch
   changed;
3. then it takes the stamp and reads the bytes. A store before the handshake is in the bytes; one after it takes the
   slow path, which counts it.

Host code that writes guest memory marks the page after the copy, with a full fence between: either the watcher
reads the new bytes or the writer sees the flag. So whoever watches must stamp first and read second.

A guest access to a held page asks the renderer to write back. The core counts as outside generated code while it
waits for the GPU's lock (otherwise both could wait for each other).

Writes by the GPU thread over translated code only queue the range; the core drops the translations before it runs
the next block from outside generated code.

## A thread per emulated core

`kernel/cores.cpp`. The SVCs and services are the same code in both schedulers.

- **One lock.** Everything but guest code runs under the kernel's lock: SVCs, services, timers, what other host threads
  post, the host's window and input. A core gives it up to run its thread's code, and to sleep. The cores that a call
  wakes are woken after the lock is free. With six host processors or more, a core spins for a moment before it sleeps
  or blocks.
- **Not under it:** the game's data (`fsp-srv` IStorage reads of 16 KiB and more). `Kernel::ReadSlowly`: the thread that asked waits, one of two host
  threads reads, decrypts and unpacks, and the pieces (1 MiB) are written to the program's memory under the lock. Only with a host thread per core;
  the deterministic scheduler reads at once. `IFile` (saves, SD card) still reads under the lock. Test: `guest/load_test.c`.
- **Coming back.** Guest code runs in slices of 20,000 instructions without the lock. After each, the core looks at
  a few atomics: asked to reschedule, a post, a deadline that is due, the end of the thread's turn (10 ms, when threads of
  the same priority wait). A more urgent thread therefore gets its core after one slice at most.
- **Moving.** A core without a thread of its own takes a waiting one from a busy core if that thread's mask allows it, as
  the console's scheduler does.
- **Time** is the wall clock while `Run` is active, and stands still while NEXUS has paused the game. Host timers that are
  more than 100 ms late do not catch up. Sleeps use a high-resolution timer on Windows (`common/host_sleep.h`).
- **Exclusives.** Load-exclusive remembers the value; store-exclusive is a compare-and-swap (`HostCas`, also 16 bytes).
  A value that changed and changed back is not noticed, where a console's processor would fail the store.
- **Barriers.** DMB and DSB become host barriers of their kind; STLR is followed by a full one, so that a later LDAR
  does not pass it. x86-64 needs only the full ones. Loads and stores of the helpers are single accesses.
- **Code.** Each core has its own recompiler. `jit::SharedCode` knows which of them translated from a page: a change by
  the kernel, a service, a device or `IC IVAU` reaches those, and returns when none of them runs the old code. ISB
  ends a block.
- **Mappings.** Unmap and Protect wait until no core uses a host address from before.
- **Shared memory** that services write while a program reads it (the controllers') is written value by value, in the
  order its readers rely on.

Tests: `guest/smp_test.c` (19 checks: exclusives of all sizes, ordering, locks, condition variables, the address
arbiter, events, pausing, preemption, moving, mappings) in both schedulers, with the interpreter and the recompiler;
`test_cores` (code and mappings that change under a running core); the kernel test, the engine and the application
in both. Removing the barrier, the lock prefix, the end of a turn, the wait after an unmap or the message to the other
recompilers makes them fail. ThreadSanitizer reports nothing in NEXUS's code. The checks also pass on
CI's Windows machine and on its ARM64 processor, whose memory ordering is weaker than x86-64's (`101cf9b`).

**Known cost.** A mutex that all cores want all the time is handed over through the host's scheduler. On the
two-processor development machine that takes about 15 microseconds each time, so such a loop is 10 times slower than
in turns. Independent work of four cores took half the time there (PERFORMANCE.md).
