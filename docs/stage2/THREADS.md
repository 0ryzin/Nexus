# Threads of the independent engine

State on 22 Dec 2026: one host thread runs the four emulated cores in turns and the GPU's work inside the guest's
own requests. Tests stay on that mode: it gives the same run every time. This page is the design for games.

## The GPU on its own thread

- **Work.** `nvdrv` puts GPFIFO entries, syncpoint increments and waits in an inbox; the GPU thread moves them to the
  channels and runs them. Showing a frame is work of the same thread, in the same order: the window's refresh no
  longer holds the CPU, and a buffer that the game gets back is only drawn to after it was shown.
- **One lock** (`Gpu`'s) for channels, address spaces, `nvmap` and the renderer. The GPU thread lets others in
  between methods when somebody waits.
- **Events.** A syncpoint that a guest event waits for is signalled on the kernel's thread: `Kernel::Post`, which also
  wakes the kernel when it idles.
- **Errors** of the GPU thread are kept and reported by the next request that touches the GPU.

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
