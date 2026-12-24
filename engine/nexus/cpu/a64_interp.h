// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS AArch64 reference interpreter. Its job is correctness: it executes the instructions NEXUS
// has implemented exactly as the Arm architecture describes, one at a time, and stops with a precise
// reason on anything it does not implement. It is the baseline that a later dynamic recompiler is
// tested against; it is not meant to be fast.
#pragma once
#include <functional>
#include "common/guest_memory.h"
#include "cpu/a64_decode.h"
#include "cpu/softfloat.h"

namespace nexus::cpu {

struct State {
    u64 x[31] = {};   // X0..X30
    u64 sp = 0;
    u64 pc = 0;
    bool n = false, z = false, c = false, v = false; // PSTATE.NZCV
    u64 tpidr_el0 = 0;      // thread pointer (read-write at EL0)
    u64 tpidrro_el0 = 0;    // read-only thread pointer, set by the kernel layer
    u64 cntvct_el0 = 0;     // virtual counter: set by the host/kernel timing layer, never invented here
    u64 cntfrq_el0 = 19'200'000; // the Switch's counter frequency
    // Cache identification, readable at EL0. Values from the Cortex-A57 MPCore TRM r1p0 (ARM DDI 0488C):
    // CTR reset value 0x8444C004 (CWG 4, ERG 4, DminLine 4, L1Ip PIPT, IminLine 4: 64-byte lines) and
    // DCZID_EL0 BS = 4 (64-byte DC ZVA block), DZP = 0. Not read from a Switch console (its Tegra X1
    // uses an A57 revision the r1p0 manual may not match exactly); the kernel layer may override them.
    u64 ctr_el0 = 0x8444C004;
    u64 dczid_el0 = 4;           // DC ZVA block size 2^4 words = 64 bytes, not prohibited
    u64 vreg[32][2] = {};   // SIMD&FP registers V0..V31: [0] = bits 63:0, [1] = bits 127:64
    u32 fpcr = 0, fpsr = 0; // FPCR: AHP DN FZ RMode FZ16 (trap enables are RAZ/WI as on the Switch's CPU)
    // AArch32 execution state (used by A32Interpreter, a32_interp.h). As the architecture maps them,
    // R0-R14 are the low halves of x[0..14] and the PC is pc; D0-D31 overlay vreg (D2n = V n bits 63:0,
    // D2n+1 = V n bits 127:64); FPSCR is fpcr | fpsr. Only the user-visible CPSR bits exist here.
    bool aarch32 = false;
    bool thumb = false;      // CPSR.T
    u8 itstate = 0;          // CPSR.IT[7:0] (Thumb IT blocks)
    bool q = false;          // CPSR.Q (sticky saturation)
    u8 ge = 0;               // CPSR.GE[3:0]
    // local exclusive monitor (single core): armed by LDXR/LDAXR
    bool excl_valid = false;
    u64 excl_addr = 0;
    u8 excl_size = 0;
    u64 excl_value[2] = {}; // the bytes LDXR read: STXR stores only if they are still there
};

enum class Halt : u8 {
    None,         // Step() executed an instruction and can continue
    Svc,          // SVC executed; info.imm is the immediate, pc is already the next instruction
    Brk,          // BRK executed; pc is the BRK instruction
    Undefined,    // an undefined / unpredictable encoding; pc is that instruction
    Unsupported,  // a valid instruction NEXUS does not implement yet; info.what names it
    MemoryFault,  // a load/store/fetch failed; info.addr, info.fault and info.access say what
    StepLimit,    // Run() reached its step budget
};

struct HaltInfo {
    Halt reason = Halt::None;
    u32 word = 0;        // the instruction word involved
    u32 imm = 0;         // SVC / BRK immediate
    u64 addr = 0;        // faulting address
    MemFault fault = MemFault::None;
    Access access = Access::Read;
    const char* what = ""; // mnemonic or a description of what is not implemented
};

// FPCR / FPSR bits that exist on the Switch's Cortex-A57 class core (plus FZ16): the rest read as zero.
constexpr u32 kFpcrMask = 0x07C80000;
constexpr u32 kFpsrMask = 0x0800009F;

// Optional architecture features the interpreter can be told to model.
struct Features {
    bool a78c = false; // what the Switch 2's Cortex-A78C adds, except scalar half precision (Inst::a78c); undefined on the Switch's CPU
    bool fp16 = false; // half-precision arithmetic (Armv8.2 FEAT_FP16). The Switch's CPU only has half-precision conversion.
};

class Interpreter {
public:
    explicit Interpreter(GuestMemory& mem) : mem_(mem) {}
    Features features;
    // Called for IC IVAU (instruction cache invalidate by address): lets a recompiler or tracer drop
    // translations. Not set by default; the interpreter itself reads instructions from memory each time.
    std::function<void(u64 addr)> on_icache_invalidate;
    // If set, MRS CNTVCT_EL0 reads the guest virtual counter from here (the kernel's clock), so time
    // advances within a slice; otherwise it reads State::cntvct_el0.
    std::function<u64()> read_counter;
    State& state() { return s_; }
    const State& state() const { return s_; }
    u64 instructions() const { return count_; }

    // Execute one instruction.
    HaltInfo Step();
    // Execute until something other than a normal instruction happens, or max_steps instructions.
    HaltInfo Run(u64 max_steps);
    // Execute an already decoded instruction as if fetched at State::pc (for a recompiler that keeps
    // the decoded form of the instructions it hands back to the interpreter; the caller guarantees
    // that the code at pc has not changed since it was decoded).
    HaltInfo ExecuteDecoded(const Inst& i);

private:
    u64 ReadX(unsigned r) const { return r == 31 ? 0 : s_.x[r]; }
    u64 ReadSP(unsigned r) const { return r == 31 ? s_.sp : s_.x[r]; }
    void WriteX(unsigned r, u64 v, bool sf) {
        if (r != 31) s_.x[r] = sf ? v : (v & 0xFFFFFFFFull);
    }
    void WriteSP(unsigned r, u64 v, bool sf) {
        const u64 t = sf ? v : (v & 0xFFFFFFFFull);
        if (r == 31) s_.sp = t; else s_.x[r] = t;
    }
    bool CondHolds(unsigned cond) const;
    HaltInfo Fault(const Inst& i, MemFault f, u64 addr, Access a);
    HaltInfo Exec(const Inst& i);
    HaltInfo ExecLoadStore(const Inst& i);
    HaltInfo ExecFp(const Inst& i);
    HaltInfo ExecSimd(const Inst& i);
    HaltInfo ExecVecLdSt(const Inst& i);
    void ReadVBytes(unsigned r, unsigned bytes, u8* out) const;
    void WriteVBytes(unsigned r, const u8* in, unsigned bytes);

    GuestMemory& mem_;
    State s_;
    u64 count_ = 0;
};

} // namespace nexus::cpu
