# Threads of the independent engine

State on 22 Dec 2026: **the GPU has its own thread when NEXUS runs a game** (`LaunchOptions::gpu_thread`, on by default
in `abi/session.cpp`; `NEXUS_GPU_THREAD=0` turns it off). One host thread still runs the four emulated cores in turns.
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

## A thread per emulated core (after that)

The kernel keeps one lock, taken by every service call and scheduler decision. Exclusive accesses become
compare-and-swap on the host, and barriers real ones. The deterministic mode stays for tests.
