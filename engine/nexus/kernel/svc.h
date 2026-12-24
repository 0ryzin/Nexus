// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS kernel (Stage 2): SVC dispatch, the boundary between a guest thread's registers and the
// kernel. Original NEXUS code.
//
// When the interpreter stops with Halt::Svc, the core runner (cpu_bridge.h) builds an SvcCall over the
// thread's saved registers and asks the SvcTable to dispatch it. A handler reads its arguments from
// X0-X7 and writes its outputs (Result in W0, other outputs in X1..X7) as the Horizon 64-bit SVC ABI
// documents for that SVC (register lists: https://switchbrew.org/wiki/SVC). It then tells the runner
// what the thread does next.
//
// There is no default handler. An SVC that NEXUS does not implement returns SvcStatus::NotImplemented
// and the runner stops the process with a diagnostic naming the SVC: it never returns a made-up
// success or error to the guest.
#pragma once
#include <array>
#include <functional>

#include "cpu/a64_interp.h"
#include "kernel/result.h"

namespace nexus::kernel {

class Thread;

// What the calling thread does after its handler returns.
enum class SvcStatus : u8 {
    Done,           // outputs written; resume the thread after the SVC
    Blocked,        // the thread now waits (the handler registered the wait with the scheduler);
                    // the waker writes the outputs before the thread runs again
    ExitThread,     // svcExitThread: the thread is finished
    ExitProcess,    // svcExitProcess: every thread of the process is finished
    Break,          // svcBreak: the process asked to stop (crash/abort); a debugger or crash report takes over
    NotImplemented, // no handler: stop the process and report the SVC name
};

const char* SvcName(u32 id); // official names from the SVC table on switchbrew; "" if unassigned

class SvcCall {
public:
    SvcCall(u32 id, cpu::State& regs, Thread* thread) : id_(id), regs_(regs), thread_(thread) {}
    u32 id() const { return id_; }
    Thread* thread() const { return thread_; } // null only in unit tests without a kernel
    cpu::State& regs() { return regs_; }

    u64 X(unsigned n) const { return regs_.x[n]; }
    u32 W(unsigned n) const { return static_cast<u32>(regs_.x[n]); }
    i64 S64(unsigned n) const { return static_cast<i64>(regs_.x[n]); }
    // Outputs. A 32-bit output is written as the architecture writes a W register (upper half zero).
    void SetResult(Result r) { regs_.x[0] = r.raw(); }
    void OutW(unsigned n, u32 v) { regs_.x[n] = v; }
    void OutX(unsigned n, u64 v) { regs_.x[n] = v; }

private:
    u32 id_;
    cpu::State& regs_;
    Thread* thread_;
};

using SvcHandler = std::function<SvcStatus(SvcCall&)>;

class SvcTable {
public:
    static constexpr u32 kCount = 0xC0; // SVC numbers 0x00..0xBF: what a program's capabilities can name (8 times 24); the first console has 0x80 of them
    void Register(u32 id, SvcHandler h);
    bool IsRegistered(u32 id) const { return id < kCount && static_cast<bool>(handlers_[id]); }
    SvcStatus Dispatch(SvcCall& call) const;

private:
    std::array<SvcHandler, kCount> handlers_{};
};

} // namespace nexus::kernel
