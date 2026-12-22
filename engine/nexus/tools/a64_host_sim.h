// SPDX-License-Identifier: GPL-3.0-or-later
// A simulated ARM64 host for the recompiler's tests: runs the code the ARM64 back end generated in
// NEXUS's own AArch64 interpreter (cpu/a64_interp.h, checked against LLVM's descriptions and real Arm
// processors elsewhere), directly on this process's memory. Calls to the recompiler's helpers become
// calls to the real functions; what the calling convention lets them destroy is destroyed. On return
// the registers a function must keep are checked. For little-endian hosts with 64-bit pointers.
#pragma once
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#include "cpu/a64_interp.h"
#include "jit/jit.h"

namespace nexus {

class HostProcessMemory final : public GuestMemory {
public:
    MemFault Read(u64 a, void* d, size_t n, Access) override { std::memcpy(d, reinterpret_cast<const void*>(a), n); return MemFault::None; }
    MemFault Write(u64 a, const void* s, size_t n) override { std::memcpy(reinterpret_cast<void*>(a), s, n); return MemFault::None; }
};

struct A64HostSim {
    HostProcessMemory mem;
    cpu::Interpreter cpu{mem};
    std::vector<u64> stack = std::vector<u64>(1u << 18); // 2 MiB
    u64 instructions = 0;

    [[noreturn]] static void Die(const char* what, const cpu::HaltInfo* h = nullptr) {
        std::printf("FAIL simulated ARM64 host: %s%s%s\n", what, h && h->what ? " " : "", h && h->what ? h->what : "");
        std::exit(1);
    }
    void Run(jit::EnterFn fn, cpu::State* state, jit::JitContext* ctx, const void* block, const jit::Helpers& helpers) {
        constexpr u64 kReturn = 0xFFFFFFFFF000; // the caller's address
        cpu::State& s = cpu.state();
        for (u64 i = 0; i < 31; ++i) s.x[i] = 0xBAD0000000000000u + i;
        s.x[0] = reinterpret_cast<u64>(state);
        s.x[1] = reinterpret_cast<u64>(ctx);
        s.x[2] = reinterpret_cast<u64>(block);
        s.x[30] = kReturn;
        const u64 sp = reinterpret_cast<u64>(stack.data() + stack.size() - 64) & ~u64{15};
        s.sp = sp;
        s.pc = reinterpret_cast<u64>(fn);
        s.fpcr = state->fpcr; // (jit/host_fp.h)
        s.fpsr = 0;
        const cpu::State before = s;
        while (s.pc != kReturn) {
            const u64 pc = s.pc;
            const bool load = pc == reinterpret_cast<u64>(helpers.load), store = pc == reinterpret_cast<u64>(helpers.store), interp = pc == reinterpret_cast<u64>(helpers.interp), store_excl = pc == reinterpret_cast<u64>(helpers.store_excl);
            const bool load_v = pc == reinterpret_cast<u64>(helpers.load_v), store_v = pc == reinterpret_cast<u64>(helpers.store_v);
            if (load || store || store_excl || interp || load_v || store_v) {
                if (s.sp & 15) Die("the stack is not aligned at a call");
                auto* c = reinterpret_cast<jit::JitContext*>(s.x[0]);
                if (c != ctx) Die("a helper called with another context");
                u64 r = 0xBAD, a1 = s.x[1], a2 = s.x[2], a3 = s.x[3];
                if (interp) { state->fpsr |= s.fpsr; s.fpsr = 0; }
                if (load_v) helpers.load_v(c, a1, reinterpret_cast<u64*>(a2)); else if (store_v) helpers.store_v(c, a1, reinterpret_cast<const u64*>(a2));
                else if (load) r = helpers.load(c, a1, a2); else if (store) helpers.store(c, a1, a2, a3); else if (store_excl) r = helpers.store_excl(c, a1, a2, a3); else r = helpers.interp(c);
                for (u64 i = 1; i < 18; ++i) s.x[i] = 0xDEAD000000000000u + i;
                s.x[0] = r;
                for (auto& q : s.vreg) q[0] = q[1] = 0xDEAD0F0F0F0F0F0Fu; // (the halves of V8-V15 that are kept hold nothing)
                s.n = s.z = s.c = s.v = true;
                s.pc = s.x[30];
                continue;
            }
            const cpu::HaltInfo h = cpu.Step();
            if (h.reason != cpu::Halt::None) Die("the generated code stopped:", &h);
            ++instructions;
        }
        for (int i = 18; i < 30; ++i) if (s.x[i] != before.x[i]) Die("a callee-saved register (or X18) was changed");
        if (s.sp != sp) Die("the stack pointer was not restored");
        state->fpsr |= s.fpsr;
    }
};

inline void UseA64HostSim(jit::JitOptions& o) {
    static const auto sim = std::make_shared<A64HostSim>();
    o.isa = jit::HostIsa::A64;
    o.run_block = [](jit::EnterFn fn, cpu::State* s, jit::JitContext* c, const void* block, const jit::Helpers& h) { sim->Run(fn, s, c, block, h); };
}

} // namespace nexus
