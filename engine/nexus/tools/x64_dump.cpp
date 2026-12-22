// SPDX-License-Identifier: GPL-3.0-or-later
// Emits every form of the NEXUS x86-64 encoder over all registers and a spread of immediates and
// displacements, one instruction per line: "<hex bytes>\t<Intel syntax>". tools/x64_check.py
// assembles the text with llvm-mc and requires identical bytes.
#include <cstdio>
#include <string>
#include <vector>

#include "jit/x64_emit.h"

using namespace nexus;
using namespace nexus::jit::x64;

namespace {
const char* const R64[] = {"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"};
const char* const R32[] = {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi", "r8d", "r9d", "r10d", "r11d", "r12d", "r13d", "r14d", "r15d"};
const char* const R16[] = {"ax", "cx", "dx", "bx", "sp", "bp", "si", "di", "r8w", "r9w", "r10w", "r11w", "r12w", "r13w", "r14w", "r15w"};
const char* const RB8[] = {"al", "cl", "dl", "bl", "spl", "bpl", "sil", "dil", "r8b", "r9b", "r10b", "r11b", "r12b", "r13b", "r14b", "r15b"};
const char* const ALU[] = {"add", "or", "adc", "sbb", "and", "sub", "xor", "cmp"};
const char* const CC[] = {"o", "no", "b", "ae", "e", "ne", "be", "a", "s", "ns", "p", "np", "l", "ge", "le", "g"};
const i32 kDisp[] = {0, 8, -8, 127, -128, 128, 0x1234, -0x10000};

std::string M(Reg b, i32 d) {
    char t[64];
    if (d == 0) std::snprintf(t, sizeof t, "[%s]", R64[b]);
    else std::snprintf(t, sizeof t, "[%s %c %d]", R64[b], d < 0 ? '-' : '+', d < 0 ? -d : d);
    return t;
}
void Out(Emitter& e, const std::string& text) {
    for (u8 b : e.code()) std::printf("%02x", b);
    std::printf("\t%s\n", text.c_str());
    e.code().clear();
}
const char* W(bool w, unsigned r) { return w ? R64[r] : R32[r]; }
} // namespace

int main() {
    Emitter e;
    char t[128];
    for (unsigned a = 0; a < 16; ++a) {
        const Reg ra = static_cast<Reg>(a);
        for (int w = 0; w < 2; ++w) {
            for (unsigned b = 0; b < 16; ++b) {
                const Reg rb = static_cast<Reg>(b);
                e.MovRR(ra, rb, w); std::snprintf(t, sizeof t, "mov %s, %s", W(w, a), W(w, b)); Out(e, t);
                for (unsigned op = 0; op < 8; ++op) { e.AluRR(static_cast<Alu>(op), ra, rb, w); std::snprintf(t, sizeof t, "%s %s, %s", ALU[op], W(w, a), W(w, b)); Out(e, t); }
                e.Test(ra, rb, w); std::snprintf(t, sizeof t, "test %s, %s", W(w, a), W(w, b)); Out(e, t);
                e.Imul(ra, rb, w); std::snprintf(t, sizeof t, "imul %s, %s", W(w, a), W(w, b)); Out(e, t);
                e.Bsr(ra, rb, w); std::snprintf(t, sizeof t, "bsr %s, %s", W(w, a), W(w, b)); Out(e, t);
                for (unsigned c = 0; c < 16; c += 3) { e.Cmov(static_cast<Cond>(c), ra, rb, w); std::snprintf(t, sizeof t, "cmov%s %s, %s", CC[c], W(w, a), W(w, b)); Out(e, t); }
            }
            for (i32 imm : {0, 1, -1, 127, -128, 128, 0x7FFFFFFF, -0x7FFFFFFF - 1}) {
                for (unsigned op = 0; op < 8; ++op) { e.AluRI(static_cast<Alu>(op), ra, imm, w); std::snprintf(t, sizeof t, "%s %s, %d", ALU[op], W(w, a), imm); Out(e, t); }
            }
            e.Not(ra, w); std::snprintf(t, sizeof t, "not %s", W(w, a)); Out(e, t);
            e.Neg(ra, w); std::snprintf(t, sizeof t, "neg %s", W(w, a)); Out(e, t);
            e.Mul(ra, w); std::snprintf(t, sizeof t, "mul %s", W(w, a)); Out(e, t);
            e.ImulRdx(ra, w); std::snprintf(t, sizeof t, "imul %s", W(w, a)); Out(e, t);
            e.Bswap(ra, w); std::snprintf(t, sizeof t, "bswap %s", W(w, a)); Out(e, t);
            e.Div(ra, w); std::snprintf(t, sizeof t, "div %s", W(w, a)); Out(e, t);
            e.Idiv(ra, w); std::snprintf(t, sizeof t, "idiv %s", W(w, a)); Out(e, t);
            static const char* const sh[] = {"rol", "ror", "", "", "shl", "shr", "", "sar"};
            for (unsigned op : {0u, 1u, 4u, 5u, 7u}) {
                e.ShiftCl(static_cast<Shift>(op), ra, w); std::snprintf(t, sizeof t, "%s %s, cl", sh[op], W(w, a)); Out(e, t);
                for (u8 n : {1, 2, 31}) { e.ShiftI(static_cast<Shift>(op), ra, n, w); std::snprintf(t, sizeof t, "%s %s, %u", sh[op], W(w, a), n); Out(e, t); }
            }
            for (unsigned b = 0; b < 16; ++b)
                for (i32 d : kDisp) {
                    e.AluRM(Alu::Add, ra, Mem{static_cast<Reg>(b), d}, w); std::snprintf(t, sizeof t, "add %s, qword ptr %s", W(w, a), M(static_cast<Reg>(b), d).c_str());
                    if (!w) std::snprintf(t, sizeof t, "add %s, dword ptr %s", W(w, a), M(static_cast<Reg>(b), d).c_str());
                    Out(e, t);
                }
        }
        for (u64 imm : {0ull, 1ull, 0xFFFFFFFFull, 0x100000000ull, 0xFFFFFFFFFFFFFFFFull, 0xFFFFFFFF80000000ull, 0x123456789ABCDEF0ull}) {
            e.MovRI(ra, imm);
            if (imm <= 0xFFFFFFFFull) std::snprintf(t, sizeof t, "mov %s, %llu", R32[a], (unsigned long long)imm);
            else if (static_cast<i64>(imm) >= INT32_MIN) std::snprintf(t, sizeof t, "mov %s, %lld", R64[a], (long long)imm);
            else std::snprintf(t, sizeof t, "movabs %s, %llu", R64[a], (unsigned long long)imm);
            Out(e, t);
        }
        for (unsigned b = 0; b < 16; ++b) {
            const Reg rb = static_cast<Reg>(b);
            for (int w = 0; w < 2; ++w) for (i32 imm : {3, -128, 128, 0x08040201}) { e.ImulI(ra, rb, imm, w); std::snprintf(t, sizeof t, "imul %s, %s, %d", W(w, a), W(w, b), imm); Out(e, t); }
            for (int w = 0; w < 2; ++w) { e.Bt(ra, rb, w); std::snprintf(t, sizeof t, "bt %s, %s", W(w, a), W(w, b)); Out(e, t); }
            e.Movzx8(ra, rb); std::snprintf(t, sizeof t, "movzx %s, %s", R32[a], RB8[b]); Out(e, t);
            e.Movzx16(ra, rb); std::snprintf(t, sizeof t, "movzx %s, %s", R32[a], R16[b]); Out(e, t);
            e.Movsx(ra, rb, 1); std::snprintf(t, sizeof t, "movsx %s, %s", R64[a], RB8[b]); Out(e, t);
            e.Movsx(ra, rb, 2); std::snprintf(t, sizeof t, "movsx %s, %s", R64[a], R16[b]); Out(e, t);
            e.Movsx(ra, rb, 4); std::snprintf(t, sizeof t, "movsxd %s, %s", R64[a], R32[b]); Out(e, t);
            for (i32 d : kDisp) {
                const Mem m{rb, d};
                const std::string ms = M(rb, d);
                e.Load(ra, m, 1); std::snprintf(t, sizeof t, "movzx %s, byte ptr %s", R32[a], ms.c_str()); Out(e, t);
                e.Load(ra, m, 2); std::snprintf(t, sizeof t, "movzx %s, word ptr %s", R32[a], ms.c_str()); Out(e, t);
                e.Load(ra, m, 4); std::snprintf(t, sizeof t, "mov %s, dword ptr %s", R32[a], ms.c_str()); Out(e, t);
                e.Load(ra, m, 8); std::snprintf(t, sizeof t, "mov %s, qword ptr %s", R64[a], ms.c_str()); Out(e, t);
                e.LoadSx(ra, m, 1); std::snprintf(t, sizeof t, "movsx %s, byte ptr %s", R64[a], ms.c_str()); Out(e, t);
                e.LoadSx(ra, m, 2); std::snprintf(t, sizeof t, "movsx %s, word ptr %s", R64[a], ms.c_str()); Out(e, t);
                e.LoadSx(ra, m, 4); std::snprintf(t, sizeof t, "movsxd %s, dword ptr %s", R64[a], ms.c_str()); Out(e, t);
                e.Store(m, ra, 1); std::snprintf(t, sizeof t, "mov byte ptr %s, %s", ms.c_str(), RB8[a]); Out(e, t);
                e.Store(m, ra, 2); std::snprintf(t, sizeof t, "mov word ptr %s, %s", ms.c_str(), R16[a]); Out(e, t);
                e.Store(m, ra, 4); std::snprintf(t, sizeof t, "mov dword ptr %s, %s", ms.c_str(), R32[a]); Out(e, t);
                e.Store(m, ra, 8); std::snprintf(t, sizeof t, "mov qword ptr %s, %s", ms.c_str(), R64[a]); Out(e, t);
                for (int w = 0; w < 2; ++w) { e.AluMR(static_cast<Alu>((a + b) & 7), m, ra, w); std::snprintf(t, sizeof t, "%s %s ptr %s, %s", ALU[(a + b) & 7], w ? "qword" : "dword", ms.c_str(), W(w, a)); Out(e, t); }
                e.SetccM(static_cast<Cond>(a), m); std::snprintf(t, sizeof t, "set%s byte ptr %s", CC[a], ms.c_str()); Out(e, t);
                for (unsigned x = 0; x < 16; ++x) { // with an index
                    if (x == 4) continue;
                    const u8 sc = static_cast<u8>((a + b + x) & 3);
                    const Mem mi{rb, d, static_cast<Reg>(x), sc};
                    char is[64];
                    std::snprintf(is, sizeof is, "[%s + %d*%s %c %d]", R64[b], 1 << sc, R64[x], d < 0 ? '-' : '+', d < 0 ? -d : d);
                    e.Load(ra, mi, 1u << (x & 3)); std::snprintf(t, sizeof t, x & 2 ? "mov %s, %s ptr %s" : "movzx %s, %s ptr %s", (x & 3) == 3 ? R64[a] : R32[a], (x & 3) == 3 ? "qword" : (x & 3) == 2 ? "dword" : (x & 3) == 1 ? "word" : "byte", is); Out(e, t);
                    e.Store(mi, ra, 1u << (x & 3)); std::snprintf(t, sizeof t, "mov %s ptr %s, %s", (x & 3) == 3 ? "qword" : (x & 3) == 2 ? "dword" : (x & 3) == 1 ? "word" : "byte", is, (x & 3) == 3 ? R64[a] : (x & 3) == 2 ? R32[a] : (x & 3) == 1 ? R16[a] : RB8[a]); Out(e, t);
                    e.LockCmpxchg(mi, ra, 1u << (x & 3)); std::snprintf(t, sizeof t, "lock cmpxchg %s ptr %s, %s", (x & 3) == 3 ? "qword" : (x & 3) == 2 ? "dword" : (x & 3) == 1 ? "word" : "byte", is, (x & 3) == 3 ? R64[a] : (x & 3) == 2 ? R32[a] : (x & 3) == 1 ? R16[a] : RB8[a]); Out(e, t);
                    e.Lea(ra, mi); std::snprintf(t, sizeof t, "lea %s, %s", R64[a], is); Out(e, t);
                    e.AluRM(Alu::Cmp, ra, mi); std::snprintf(t, sizeof t, "cmp %s, qword ptr %s", R64[a], is); Out(e, t);
                    if (!a) { e.JmpM(mi); std::snprintf(t, sizeof t, "jmp qword ptr %s", is); Out(e, t); }
                }
                e.Lea(ra, m); std::snprintf(t, sizeof t, "lea %s, %s", R64[a], ms.c_str()); Out(e, t);
                if (a == 0) {
                    e.LockOrStackTop(); Out(e, "lock or dword ptr [rsp], 0");
                    e.StoreImm8(m, 7); std::snprintf(t, sizeof t, "mov byte ptr %s, 7", ms.c_str()); Out(e, t);
                    e.JmpM(m); std::snprintf(t, sizeof t, "jmp qword ptr %s", ms.c_str()); Out(e, t);
                    for (unsigned op = 0; op < 8; ++op) for (i32 imm : {1, -128, 128, 100000}) for (int w = 0; w < 2; ++w) {
                        e.AluMI(static_cast<Alu>(op), m, imm, w); std::snprintf(t, sizeof t, "%s %s ptr %s, %d", ALU[op], w ? "qword" : "dword", ms.c_str(), imm); Out(e, t);
                    }
                    e.StoreImm32(m, -5, 4); std::snprintf(t, sizeof t, "mov dword ptr %s, -5", ms.c_str()); Out(e, t);
                    e.StoreImm32(m, 0x12345, 8); std::snprintf(t, sizeof t, "mov qword ptr %s, 74565", ms.c_str()); Out(e, t);
                }
            }
        }
        for (i32 imm : {1, 255, -4096, 0x12345678}) for (int w = 0; w < 2; ++w) { e.TestI(ra, imm, w); std::snprintf(t, sizeof t, "test %s, %d", W(w, a), imm); Out(e, t); }
        for (unsigned c = 0; c < 16; ++c) { e.Setcc(static_cast<Cond>(c), ra); std::snprintf(t, sizeof t, "set%s %s", CC[c], RB8[a]); Out(e, t); }
        e.CallR(ra); std::snprintf(t, sizeof t, "call %s", R64[a]); Out(e, t);
        e.JmpR(ra); std::snprintf(t, sizeof t, "jmp %s", R64[a]); Out(e, t);
        e.Push(ra); std::snprintf(t, sizeof t, "push %s", R64[a]); Out(e, t);
        e.Pop(ra); std::snprintf(t, sizeof t, "pop %s", R64[a]); Out(e, t);
    }
    // the VEX encoder: each prefix, map and width it is used with, registers and memory
    struct { Emitter::VOp o; const char* name; int form; } vex[] = { // form: 0 d,n,m  1 d,m  2 d,n,m,imm  3 d,m,imm
        {{0, 1, 0x58}, "vaddps", 0}, {{1, 1, 0x58}, "vaddpd", 0}, {{2, 1, 0x58}, "vaddss", 0}, {{3, 1, 0x58}, "vaddsd", 0}, {{1, 1, 0xFE}, "vpaddd", 0}, {{1, 1, 0xDF}, "vpandn", 0},
        {{1, 2, 0x98}, "vfmadd132ps", 0}, {{1, 2, 0x98, true}, "vfmadd132pd", 0}, {{1, 2, 0x47}, "vpsllvd", 0}, {{1, 2, 0x45, true}, "vpsrlvq", 0}, {{0, 1, 0x10}, "vmovups", 1}, {{2, 1, 0x7E}, "vmovq", 1},
        {{1, 1, 0x70}, "vpshufd", 3}, {{1, 3, 0x0F}, "vpalignr", 2}, {{0, 1, 0xC2}, "vcmpps", 2}, {{1, 3, 0x08}, "vroundps", 3}};
    const char* const size_of[] = {"xmmword ptr ", "xmmword ptr ", "dword ptr ", "qword ptr "};
    for (const auto& x : vex) for (unsigned d = 0; d < 6; ++d) for (unsigned n = 0; n < 6; ++n) for (unsigned m = 0; m < 14; ++m) {
        const bool mem = m >= 6;
        const Reg base = m < 8 ? RBX : m < 10 ? R12 : m < 12 ? RSP : R13;
        const i32 disp = m & 1 ? 8 : 0x240;
        const std::string src = mem ? (x.o.map == 1 && x.o.op == 0x7E ? "qword ptr " : x.o.op == 0x58 ? size_of[x.o.pp] : "xmmword ptr ") + M(base, disp) : "xmm" + std::to_string(m);
        const bool no_n = x.form == 1 || x.form == 3, imm = x.form >= 2;
        if (no_n && n) continue;
        if (mem) { if (imm) e.VI(x.o, d, n, Mem{base, disp}, 5); else e.V(x.o, d, n, Mem{base, disp}); } else if (imm) e.VI(x.o, d, n, m, 5); else e.V(x.o, d, n, m);
        Out(e, std::string(x.name) + " xmm" + std::to_string(d) + (no_n ? "" : ", xmm" + std::to_string(n)) + ", " + src + (imm ? ", 5" : ""));
    }
    e.Ret(); Out(e, "ret");
    e.Cqo(); Out(e, "cqo");
    e.Cdq(); Out(e, "cdq");
    // Jmp/Jcc rel32 and labels are checked by executing generated code (tests/test_jit.cpp): LLVM
    // would pick the short forms for the same text.
    return 0;
}
