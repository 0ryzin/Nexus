# Guest test programs

Purpose-built programs that run **as guest code** on NEXUS's own CPU, kernel and services. They
are the evidence for "guest-execution-tested": every instruction in them is executed by
`cpu::Interpreter`, every SVC is handled by `kernel::Kernel`, every IPC request by a NEXUS host
service. Nothing proprietary: the source is here, built with clang and lld for `aarch64-none-elf`,
freestanding (no libnx, no SDK). `tools/mknro.py` packs the ELF into an NRO.

* `crt0.S`, `link.ld`: entry, self-relocation (R_AARCH64_RELATIVE), BSS, MOD0, NRO layout.
* `svc.S`, `nx.h`: SVC wrappers (Horizon 64-bit register convention), mini runtime.
* `kernel_test.c`: the step-1 test: memory, threads, scheduling, events, waits, mutexes, condition
  variables, address arbitration, handles, IPC with `sm:` and `csrng`, process exit.

Build (CMake does this when clang and ld.lld are found):

    clang --target=aarch64-none-elf -march=armv8-a+crc -O2 -ffreestanding -fPIE ... (see CMakeLists.txt)
