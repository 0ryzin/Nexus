// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS kernel (Stage 2): CPU-to-kernel boundary. Original NEXUS code.
//
// The CPU knows nothing about the kernel. It runs until something other than an ordinary instruction
// happens and reports why (cpu::HaltInfo). This file turns that report into the event the kernel
// handles, the way the hardware would raise an exception to EL1:
//
//   SVC              -> Svc               (SvcTable dispatch; PC already after the SVC)
//   BRK              -> Breakpoint        (debugger, or a crash report for the process)
//   undefined        -> UndefinedInstruction (guest exception: on hardware the process gets an
//                                          undefined-instruction exception, usually fatal)
//   unsupported      -> NotImplementedInstruction (a NEXUS gap, NOT a guest event: stop and report,
//                                          never pretend it executed)
//   fetch fault      -> InstructionAbort
//   load/store fault -> DataAbort
//   step budget      -> SliceEnd          (scheduler regains control)
//
// RunSlice runs one thread's context for at most `budget` instructions on an interpreter and copies
// the registers back, so the thread's saved State is always current when the kernel looks at it.
#pragma once
#include "cpu/a32_interp.h"
#include "cpu/a64_interp.h"
#include "jit/jit.h"

namespace nexus::kernel {

enum class GuestEvent : u8 {
    Svc,
    Breakpoint,
    UndefinedInstruction,
    NotImplementedInstruction,
    InstructionAbort,
    DataAbort,
    SliceEnd,
};

const char* GuestEventName(GuestEvent e);

struct GuestExit {
    GuestEvent event = GuestEvent::SliceEnd;
    cpu::HaltInfo halt;
};

GuestExit Classify(const cpu::HaltInfo& h);

// Loads `context` into `core`, runs at most `budget` instructions, stores the registers back.
// The local exclusive monitor is cleared on entry: a slice boundary is a kernel entry/exit on
// hardware, where an OS clears the monitor (CLREX) so a store-exclusive cannot pair with a
// load-exclusive from another thread. Guest code retries a failed store-exclusive, so this is safe.
GuestExit RunSlice(cpu::Interpreter& core, cpu::State& context, u64 budget);
GuestExit RunSlice(cpu::A32Interpreter& core, cpu::State& context, u64 budget); // AArch32 threads
GuestExit RunSlice(jit::Jit& core, cpu::State& context, u64 budget);             // AArch64 threads on the recompiler

} // namespace nexus::kernel
