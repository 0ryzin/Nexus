// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS kernel (Stage 2): CPU-to-kernel boundary. Original NEXUS code.
#include "kernel/cpu_bridge.h"

namespace nexus::kernel {

const char* GuestEventName(GuestEvent e) {
    switch (e) {
    case GuestEvent::Svc: return "SVC";
    case GuestEvent::Breakpoint: return "breakpoint";
    case GuestEvent::UndefinedInstruction: return "undefined instruction";
    case GuestEvent::NotImplementedInstruction: return "instruction not implemented by NEXUS";
    case GuestEvent::InstructionAbort: return "instruction abort";
    case GuestEvent::DataAbort: return "data abort";
    case GuestEvent::SliceEnd: return "slice end";
    }
    return "?";
}

GuestExit Classify(const cpu::HaltInfo& h) {
    GuestExit e;
    e.halt = h;
    switch (h.reason) {
    case cpu::Halt::Svc: e.event = GuestEvent::Svc; break;
    case cpu::Halt::Brk: e.event = GuestEvent::Breakpoint; break;
    case cpu::Halt::Undefined: e.event = GuestEvent::UndefinedInstruction; break;
    case cpu::Halt::Unsupported: e.event = GuestEvent::NotImplementedInstruction; break;
    case cpu::Halt::MemoryFault:
        e.event = h.access == Access::Execute ? GuestEvent::InstructionAbort : GuestEvent::DataAbort;
        break;
    case cpu::Halt::StepLimit:
    case cpu::Halt::None: e.event = GuestEvent::SliceEnd; break;
    }
    return e;
}

GuestExit RunSlice(cpu::Interpreter& core, cpu::State& context, u64 budget) {
    core.state() = context;
    core.state().excl_valid = false;
    const cpu::HaltInfo h = core.Run(budget);
    context = core.state();
    return Classify(h);
}

GuestExit RunSlice(cpu::A32Interpreter& core, cpu::State& context, u64 budget) {
    core.state() = context;
    core.state().excl_valid = false;
    const cpu::HaltInfo h = core.Run(budget);
    context = core.state();
    return Classify(h);
}

GuestExit RunSlice(jit::Jit& core, cpu::State& context, u64 budget) {
    core.state() = context;
    core.state().excl_valid = false;
    const cpu::HaltInfo h = core.Run(budget);
    context = core.state();
    return Classify(h);
}

} // namespace nexus::kernel
