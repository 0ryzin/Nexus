// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS GPU engines (Stage 2). Original NEXUS code written from NVIDIA's open-gpu-doc class headers
// (clb197.h MAXWELL_B, clb0b5.h MAXWELL_DMA_COPY_A, cla140.h KEPLER_INLINE_TO_MEMORY_B, cl902d.h
// FERMI_TWOD_A, clb1c0.h MAXWELL_COMPUTE_B: method offsets and fields) and envytools (MIT):
// envydis/macro.c for the macro processor's instruction set, docs/hw/memory/g80-surface.rst for
// block-linear surfaces.
#include <algorithm>
#include <cmath>
#include <map>
#include <bit>
#include <cstdio>
#include <cstring>
#include <functional>

#include "gpu/block_linear.h"
#include "gpu/formats.h"
#include "gpu/storage_image.h"
#include "gpu/texture.h"
#include "gpu/gpu.h"
#include "gpu/renderer.h"
#include "gpu/shader/cache.h"
#include "gpu/shader/cfg.h"

namespace nexus::gpu {

#include "gpu/method_tables.inc"

namespace {

std::string Hex(u64 v) {
    char b[24];
    std::snprintf(b, sizeof b, "0x%llx", static_cast<unsigned long long>(v));
    return b;
}
u32 Bits(u32 v, unsigned hi, unsigned lo) { return (v >> lo) & ((hi - lo == 31) ? ~0u : ((1u << (hi - lo + 1)) - 1)); }

template <size_t N> const char* Lookup(const MethodName (&t)[N], u32 m) {
    const char* best = nullptr;
    u32 best_base = 0;
    for (const MethodName& e : t) {
        if (e.stride == 0 && e.offset == m) return e.name;
        if (e.stride && m >= e.offset && (m - e.offset) % e.stride == 0 && e.offset >= best_base) { best = e.name; best_base = e.offset; }
    }
    return best ? best : "?";
}
} // namespace

const char* MethodNameOf(u32 cls, u32 m) {
    switch (cls) {
    case 0xB197: return Lookup(kMaxwell3DMethods, m);
    case 0xB0B5: return Lookup(kDmaCopyMethods, m);
    case 0xA140: return Lookup(kInlineToMemoryMethods, m);
    case 0x902D: return Lookup(kTwoDMethods, m);
    case 0xB1C0: return Lookup(kComputeMethods, m);
    case 0xB06F: return Lookup(kGpfifoMethods, m);
    default: return "?";
    }
}

namespace {
// What a class's method does when no engine code handles it: looked up once per class, not per write.
enum class Plain : u8 { State, NoEffect, Unnamed, Acts };
bool NoEffect(const char* n);
bool IsState(const char* n);
std::vector<Plain> PlainMethods(u32 cls) {
    std::vector<Plain> t(0x1000);
    for (u32 i = 0; i < t.size(); ++i) {
        const char* n = MethodNameOf(cls, i * 4);
        t[i] = !std::strcmp(n, "?") ? Plain::Unnamed : IsState(n) ? Plain::State : NoEffect(n) ? Plain::NoEffect : Plain::Acts;
    }
    return t;
}
} // namespace

// ---------------- semaphores ----------------
namespace semaphore {
bool Reduce(AddressSpace& as, u64 addr, u32 payload, u32 op, bool is_signed) {
    u32 cur = 0;
    if (!as.Read(addr, &cur, 4)) return false;
    u32 r = cur;
    switch (op) {
    case 0: r = is_signed ? static_cast<u32>(std::min(static_cast<i32>(cur), static_cast<i32>(payload))) : std::min(cur, payload); break;
    case 1: r = is_signed ? static_cast<u32>(std::max(static_cast<i32>(cur), static_cast<i32>(payload))) : std::max(cur, payload); break;
    case 2: r = cur ^ payload; break;
    case 3: r = cur & payload; break;
    case 4: r = cur | payload; break;
    case 5: r = cur + payload; break;
    case 6: r = cur >= payload ? 0 : cur + 1; break;            // INC: wraps to 0 at the payload
    case 7: r = (cur == 0 || cur > payload) ? payload : cur - 1; break; // DEC: wraps to the payload
    default: return false;
    }
    return as.Write(addr, &r, 4);
}
bool Release(Gpu& gpu, AddressSpace& as, u64 addr, u32 payload, bool four_words) {
    if (!four_words) return as.Write(addr, &payload, 4);
    const u64 t = gpu.clock_ns ? gpu.clock_ns() : 0;
    const u32 w[4] = {payload, 0, static_cast<u32>(t), static_cast<u32>(t >> 32)};
    return as.Write(addr, w, sizeof w);
}
} // namespace semaphore

// SET_RENDER_ENABLE_A..C (a GPU address and MODE 2:0) with SET_RENDER_ENABLE_OVERRIDE: whether draws,
// clears, launches and copies are carried out. Modes: 0 never, 1 always, 2 when the value at the address
// is not zero, 3 and 4 when two reports, at the address and 16 bytes on, are equal or are not (nouveau's
// use of them for occlusion queries: the report before and the one after).
Exec RenderEnabled(const std::array<u32, 0x1000>& regs, u32 a, u32 override_method, Ctx& c, bool& on) {
    const u32 mode = regs[(a + 8) / 4] & 7, force = override_method ? regs[override_method / 4] & 3 : 0;
    if (force) { on = force == 1; return Exec::Done; }
    on = mode == 1;
    if (mode <= 1) return Exec::Done;
    if (mode > 4) return c.Gap("render enable mode " + std::to_string(mode));
    const u64 addr = (u64{regs[a / 4] & 0xFF} << 32) | regs[(a + 4) / 4];
    u64 v[3] = {};
    if (!c.as.Read(addr, v, mode == 2 ? 8 : 24)) return c.Gap("GPU channel error: render enable condition at unmapped GPU address " + Hex(addr));
    on = mode == 2 ? v[0] != 0 : (v[0] == v[2]) == (mode == 3);
    return Exec::Done;
}

// ---------------- inline to memory (3D, compute and KEPLER_INLINE_TO_MEMORY_B) ----------------
Exec InlineToMemory::Write(u32 method, u32 value, const std::array<u32, 0x1000>& regs, Ctx& c) {
    if (method == 0x1B0) { // LAUNCH_DMA
        const u64 n = u64{regs[0x180 / 4]} * std::max<u32>(regs[0x184 / 4], 1);
        if (regs[0x184 / 4] == 0 || regs[0x180 / 4] == 0) return c.Gap("inline-to-memory LAUNCH_DMA with an empty transfer");
        if (n > (64u << 20)) return c.Gap("inline-to-memory transfer of " + std::to_string(n) + " bytes");
        data_.clear();
        expected_ = n;
        active_ = true;
        return Exec::Done;
    }
    if (method == 0x1B4) { // LOAD_INLINE_DATA
        if (!active_) return c.Gap("GPU channel error: LOAD_INLINE_DATA without LAUNCH_DMA");
        for (int i = 0; i < 4 && data_.size() < expected_; ++i) data_.push_back(static_cast<u8>(value >> (8 * i)));
        if (data_.size() >= expected_) return Flush(regs, c);
        return Exec::Done;
    }
    return Exec::Done; // the parameter methods are recorded by the caller
}

Exec InlineToMemory::Flush(const std::array<u32, 0x1000>& regs, Ctx& c) {
    active_ = false;
    auto R = [&](u32 m) { return regs[m / 4]; };
    const u32 launch = R(0x1B0);
    const u32 line = R(0x180), lines = R(0x184);
    const u64 dst = (u64{R(0x188) & 0xFF} << 32) | R(0x18C);
    if (Bits(launch, 0, 0)) { // pitch
        for (u32 y = 0; y < lines; ++y)
            if (!c.as.Write(dst + u64{y} * R(0x190), data_.data() + u64{y} * line, line))
                return c.Gap("GPU channel error: inline-to-memory write to unmapped GPU address " + Hex(dst + u64{y} * R(0x190)));
    } else { // block linear
        const u32 bs = R(0x194);
        if (Bits(bs, 3, 0) != 0) return c.Gap("inline-to-memory block width other than one GOB");
        BlockLinear s;
        s.width_bytes = R(0x198);
        s.height = R(0x19C);
        s.depth = std::max<u32>(R(0x1A0), 1);
        s.block_height_log2 = Bits(bs, 7, 4);
        s.block_depth_log2 = Bits(bs, 11, 8);
        const u32 x0 = R(0x1A8), y0 = R(0x1AC), z = R(0x1A4);
        for (u32 y = 0; y < lines; ++y)
            for (u32 x = 0; x < line; ++x) {
                const u64 a = dst + s.Offset(x0 + x, y0 + y, z);
                if (!c.as.Write(a, &data_[u64{y} * line + x], 1)) return c.Gap("GPU channel error: inline-to-memory write to unmapped GPU address " + Hex(a));
            }
    }
    // completion: 0 flush disabled, 1 flush only, 2 release the semaphore at SET_I2M_SEMAPHORE_A/B/C
    const u32 completion = Bits(launch, 5, 4);
    if (completion == 2) {
        if (std::string e = c.gpu.Synchronise(c.as); !e.empty()) return c.Gap(e);
        const u64 sa = (u64{R(0x1DC) & 0xFF} << 32) | R(0x1E0);
        const bool one_word = Bits(launch, 12, 12);
        if (Bits(launch, 1, 1)) { // reduction
            static const u8 map[8] = {5, 0, 1, 6, 7, 3, 4, 2}; // RED_ADD MIN MAX INC DEC AND OR XOR -> Reduce's ops
            if (!semaphore::Reduce(c.as, sa, R(0x1E4), map[Bits(launch, 15, 13)], Bits(launch, 3, 2) == 1))
                return c.Gap("GPU channel error: semaphore at unmapped GPU address " + Hex(sa));
        } else if (!semaphore::Release(c.gpu, c.as, sa, R(0x1E4), !one_word)) {
            return c.Gap("GPU channel error: semaphore at unmapped GPU address " + Hex(sa));
        }
    } else if (completion == 3) {
        return c.Gap("inline-to-memory completion type 3");
    }
    data_.clear();
    return Exec::Done;
}

namespace {

// Actions that have no effect in NEXUS's model: caches are coherent, execution is in order, and
// zcull and performance monitoring are optimisations and counters NEXUS does not have.
bool NoEffect(const char* n) {
    static const char* const kNames[] = {
        "NO_OPERATION", "NOP", "WAIT_FOR_IDLE", "SEND_GO_IDLE", "PM_TRIGGER", "PM_TRIGGER_WFI", "PIPE_NOP", "INVALIDATE_SHADER_CACHES",
        "INVALIDATE_SHADER_CACHES_NO_WFI", "INVALIDATE_SAMPLER_CACHE", "INVALIDATE_SAMPLER_CACHE_ALL", "INVALIDATE_TEXTURE_HEADER_CACHE",
        "INVALIDATE_TEXTURE_HEADER_CACHE_ALL", "INVALIDATE_TEXTURE_HEADER_CACHE_NO_WFI", "INVALIDATE_TEXTURE_DATA_CACHE",
        "INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI", "FLUSH_PENDING_WRITES", "FLUSH_AND_INVALIDATE_ROP_MINI_CACHE", "TWOD_INVALIDATE_TEXTURE_DATA_CACHE",
        "PIXEL_SHADER_BARRIER", "FORCE_HEAVYWEIGHT_METHOD_SYNC", "INVALIDATE_ZCULL", "INVALIDATE_ZCULL_NO_WFI", "ZCULL_SYNC", "CLEAR_ZCULL_REGION", "LOAD_ZCULL", "STORE_ZCULL", "ASSIGN_ZCULL_SUBREGIONS", "INVALIDATE_SAMPLER_CACHE_NO_WFI",
        "DECOMPRESS_SURFACE", "DECOMPRESS_ZETA_SURFACE", // (NEXUS stores surfaces uncompressed)
        "INVALIDATE_CONSTANT_BUFFER_CACHE_A",
        "INVALIDATE_CONSTANT_BUFFER_CACHE_B", "INVALIDATE_CONSTANT_BUFFER_CACHE_C", "INVALIDATE_SKED_CACHES", "CHECK_CLASS_VERSION",
        "CHECK_SPH_VERSION", "CHECK_AAM_VERSION", "CHECK_COMPUTE_CLASS_VERSION", "CHECK_QMD_VERSION", "START_SHADER_PERFORMANCE_COUNTER",
        "STOP_SHADER_PERFORMANCE_COUNTER", "ACTIVATE_PERF_SETTINGS_FOR_COMPUTE_CONTEXT",
    };
    for (const char* k : kNames)
        if (!std::strcmp(k, n)) return true;
    return false;
}

// State methods: recorded, nothing else happens when they are written. Everything named SET_* is,
// except the ones below that start an operation or reach firmware.
bool IsState(const char* n) {
    // OGL_SET_CULL, OGL_SET_FRONT_FACE and OGL_SET_CULL_FACE (the only OGL_SET_ methods in clb197.h): state
    if (!std::strncmp(n, "OGL_SET_", 8)) return true;
    if (std::strncmp(n, "SET_", 4) != 0) return false;
    if (!std::strncmp(n, "SET_FALCON", 10)) return false;              // firmware method calls
    if (!std::strcmp(n, "SET_REPORT_SEMAPHORE_D")) return false;        // performs the report
    return true;
}

// ---------------- macro processor (MME) ----------------
// envytools envydis/macro.c: 32-bit instructions; bits 2:0 operation, 6:4 what is done with the
// result, 7 exit (with a delay slot), 10:8 destination register, 13:11 and 16:14 sources, 31:14
// signed immediate. Eight registers, r0 reads as zero; r1 holds the first parameter at launch.
// Branches have a delay slot unless "annul" (bit 5) is set; exit on a branch happens only if the
// branch is not taken. A "method address" (bits 11:0 dword address, 17:12 increment) is the target
// of "send".
class Mme {
public:
    std::array<u32, 0x800> code{};
    std::array<u32, 0x80> start{};

    using Send = std::function<Exec(u32 method, u32 value)>;
    using Read = std::function<u32(u32 method)>;
    Exec Run(u32 macro, const std::vector<u32>& params, const Send& send, const Read& read, Ctx& c) {
        u32 r[8] = {};
        r[1] = params[0];
        size_t next_param = 1;
        u32 maddr = 0, minc = 0;
        bool carry = false, carry_from_sub = false;
        u32 pc = start[macro & 0x7F];
        bool branch_pending = false, exit_pending = false;
        u32 branch_target = 0;
        auto param = [&](u32& out) -> bool {
            if (next_param >= params.size()) return false;
            out = params[next_param++];
            return true;
        };
        for (u64 steps = 0;; ++steps) {
            if (steps > (1u << 22)) return c.Gap("macro " + std::to_string(macro) + " ran more than 4M instructions");
            const u32 insn = code[pc % code.size()];
            u32 next = pc + 1;
            const bool in_delay_slot = branch_pending;
            const bool exit_after_slot = exit_pending;
            const u32 op = insn & 7, dmode = Bits(insn, 6, 4), rd = Bits(insn, 10, 8);
            const u32 a = r[Bits(insn, 13, 11)], b = r[Bits(insn, 16, 14)];
            const i32 imm = static_cast<i32>(insn) >> 14; // bits 31:14, sign-extended
            bool exit_now = Bits(insn, 7, 7);
            if (op == 7) { // branch: bit 4 0 = if zero, 1 = if not zero; bit 5 annul
                if (in_delay_slot) return c.Gap("GPU channel error: macro branch in a delay slot");
                const bool taken = Bits(insn, 4, 4) ? a != 0 : a == 0;
                if (exit_now) exit_now = !taken;
                if (taken) {
                    if (Bits(insn, 5, 5)) next = pc + imm;
                    else { branch_pending = true; branch_target = pc + imm; }
                }
            } else {
                u32 result = 0;
                switch (op) {
                case 0: { // ALU, bits 21:17
                    const u32 sub = Bits(insn, 21, 17);
                    switch (sub) {
                    case 0: { const u64 s = u64{a} + b; result = static_cast<u32>(s); carry = s >> 32; carry_from_sub = false; break; }
                    case 1: {
                        if (carry_from_sub) return c.Gap("macro ADC after a subtraction (carry meaning not documented)");
                        const u64 s = u64{a} + b + carry; result = static_cast<u32>(s); carry = s >> 32; break;
                    }
                    case 2: result = a - b; carry_from_sub = true; break;
                    case 3: return c.Gap("macro SBB (borrow semantics not documented)");
                    case 8: result = a ^ b; break;
                    case 9: result = a | b; break;
                    case 10: result = a & b; break;
                    case 11: result = a & ~b; break;
                    case 12: result = ~(a & b); break;
                    default: return c.Gap("GPU channel error: macro ALU operation " + std::to_string(sub));
                    }
                    break;
                }
                case 1: result = a + static_cast<u32>(imm); break; // add immediate
                case 2: { // bitfield insert: take r2, replace size bits at dstpos with size bits of r3 at srcpos
                    const u32 srcpos = Bits(insn, 21, 17), size = Bits(insn, 26, 22), dstpos = Bits(insn, 31, 27);
                    const u32 mask = size >= 32 ? ~0u : (1u << size) - 1;
                    result = (a & ~(mask << dstpos)) | (((b >> srcpos) & mask) << dstpos);
                    break;
                }
                case 3: { // size bits of r3 starting at bit r2, shifted left by dstpos
                    const u32 size = Bits(insn, 26, 22), dstpos = Bits(insn, 31, 27);
                    const u32 mask = size >= 32 ? ~0u : (1u << size) - 1;
                    result = ((a < 32 ? b >> a : 0) & mask) << dstpos;
                    break;
                }
                case 4: { // size bits of r3 starting at srcpos, shifted left by r2
                    const u32 srcpos = Bits(insn, 21, 17), size = Bits(insn, 26, 22);
                    const u32 mask = size >= 32 ? ~0u : (1u << size) - 1;
                    result = a < 32 ? ((b >> srcpos) & mask) << a : 0;
                    break;
                }
                case 5: // read a method register: only with the "mov" result mode
                    if (dmode != 1) return c.Gap("GPU channel error: macro read with result mode " + std::to_string(dmode));
                    result = read(((a + static_cast<u32>(imm)) & 0xFFF) * 4);
                    break;
                default: return c.Gap("GPU channel error: macro operation 6 (illegal)");
                }
                auto set_maddr = [&](u32 v) { maddr = v & 0xFFF; minc = (v >> 12) & 0x3F; };
                auto do_send = [&](u32 v) -> Exec {
                    const Exec e = send(maddr * 4, v);
                    maddr = (maddr + minc) & 0xFFF;
                    return e;
                };
                u32 pv = 0;
                Exec e = Exec::Done;
                switch (dmode) {
                case 0: if (!param(pv)) goto too_few; if (rd) r[rd] = pv; break;
                case 1: if (rd) r[rd] = result; break;
                case 2: set_maddr(result); if (rd) r[rd] = result; break;
                case 3: e = do_send(result); if (!param(pv)) goto too_few; if (rd) r[rd] = pv; break;
                case 4: e = do_send(result); if (rd) r[rd] = result; break;
                case 5: set_maddr(result); if (!param(pv)) goto too_few; if (rd) r[rd] = pv; break;
                case 6: set_maddr(result); if (rd) r[rd] = result; if (!param(pv)) goto too_few; e = do_send(pv); break;
                case 7: set_maddr(result); e = do_send((result >> 12) & 0x3F); if (rd) r[rd] = result; break;
                }
                if (e != Exec::Done) return e == Exec::Blocked ? c.Gap("a method sent by macro " + std::to_string(macro) + " waits (semaphore or syncpoint)") : e;
            }
            // the exit bit has no effect in the delay slot of a branch that is taken: deko3d's FillRegisters
            // macro loops with the exit bit on the slot instruction, and leaves when the branch falls through
            if (exit_now && !in_delay_slot) exit_pending = true;
            if (in_delay_slot) { branch_pending = false; next = branch_target; }
            if (exit_after_slot) break;
            pc = next;
        }
        if (next_param < params.size())
            return c.Gap("GPU channel error: macro " + std::to_string(macro) + " left " + std::to_string(params.size() - next_param) + " parameters unused");
        return Exec::Done;
    too_few:
        return c.Gap("macro " + std::to_string(macro) + " wants more parameters than the pushbuffer segment gave it");
    }
};

// A program's bytes: its header (header_bytes: 80 for graphics, 0 for compute) and the code up to
// the end of what its control flow reaches.
// The jump tables (BRX) it uses are read from the constant buffers bound to its stage, into `constants`.
bool ReadProgramCode(AddressSpace& as, u64 addr, u32 header_bytes, const ConstantBufferBinding* cbufs, std::vector<u8>& out, std::map<u32, u32>& constants, std::string& why) {
    shader::ConstantReader table = [&](u32 slot, u32 offset, u32& v) {
        offset &= 0xFFFF;
        if (slot >= 18 || !cbufs[slot].valid || offset + 4 > cbufs[slot].size || !as.Read(cbufs[slot].address + offset, &v, 4)) return false;
        constants[slot << 16 | offset] = v;
        return true;
    };
    shader::CodeReader read = [&as, addr, header_bytes](u32 o, u64& w) { return as.Read(addr + header_bytes + o, &w, 8); };
    const shader::Cfg cfg = shader::BuildCfg(read, 8, 1u << 20, table);
    u32 end = 0;
    for (const shader::Block& b : cfg.blocks) end = std::max(end, shader::CodeOffset(b.end));
    if (!cfg.error.empty()) end = std::max(end, cfg.error_offset + 8); // the compiler reports the error from these bytes
    end = (end + 31) & ~31u;
    out.resize(header_bytes + end);
    if (!as.Read(addr, out.data(), out.size())) { why = "unmapped GPU memory"; return false; }
    return true;
}
// The same, without the analysis when the code and the constants it depended on are still what they were
// at that address the last time (the usual case: programs are drawn with again and again).
bool ReadProgramCached(ProgramCodeCache& cache, AddressSpace& as, u64 addr, u32 header_bytes, const ConstantBufferBinding* cbufs, std::vector<u8>& out,
                       std::map<u32, u32>& constants, std::string& why) {
    auto it = cache.find({as.id(), addr});
    if (it != cache.end() && it->second.header_bytes == header_bytes) {
        out.resize(it->second.code.size());
        bool same = as.Read(addr, out.data(), out.size()) && out == it->second.code;
        for (auto [at, v] : it->second.constants) {
            const ConstantBufferBinding& b = cbufs[at >> 16];
            u32 now = 0;
            same = same && b.valid && (at & 0xFFFF) + 4 <= b.size && as.Read(b.address + (at & 0xFFFF), &now, 4) && now == v;
        }
        if (same) { constants = it->second.constants; return true; }
    }
    out.clear();
    constants.clear();
    if (!ReadProgramCode(as, addr, header_bytes, cbufs, out, constants, why)) return false;
    if (cache.size() >= 4096) cache.clear();
    cache[{as.id(), addr}] = {header_bytes, out, constants};
    return true;
}

// ---------------- MAXWELL_B (0xB197) ----------------
// What the compiler must know of the textures a compiled program uses: handles whose texture holds
// integers, and handles whose header is a buffer. (A texture that cannot be read is left to the
// renderer, which names the reason.) The program is then compiled again with them.
void TextureTypes(shader::StageInterface& iface, const shader::CompiledShader& sh, const u32* regs, const ConstantBufferBinding* cbufs, AddressSpace& as,
                  int sampler_via_header) {
    for (const auto& [handle, use] : sh.textures) {
        TextureDescriptors desc;
        std::string why;
        const bool element = sh.array_handles.count(handle); // of an array: it may be none the program reads
        if (!ReadTextureDescriptors(regs, cbufs, sh.handle_exprs, as, handle, desc, why, sampler_via_header)) {
            if (element) iface.texture_absent.insert(handle);
            continue;
        }
        const TextureHeader h = DecodeTic(desc.tic);
        if (element && !TextureFitsUse(h, use)) { iface.texture_absent.insert(handle); continue; }
        if (h.r_type == 3) iface.texture_kind[handle] = shader::AttrType::Sint;
        else if (h.r_type == 4) iface.texture_kind[handle] = shader::AttrType::Uint;
        if (h.type != TicType::D1Buffer && (!h.normalized_coords || DecodeTsc(desc.tsc).force_unnormalized)) iface.texture_rect.insert(handle);
        if (h.type == TicType::D1Buffer) iface.texture_buffer[handle] = h.source[0] | h.source[1] << 3 | h.source[2] << 6 | h.source[3] << 9;
    }
    iface.image_shape = ImageShapes(sh, regs, cbufs, as); // storage images: formats and layouts
}

class Maxwell3D final : public Engine {
public:
    // Registers start at zero, except the sample masks (SET_SAMPLE_MASK_X*_Y*), which start with every
    // sample on: a guest that never sets them expects its samples covered (deko3d and nouveau both
    // write 0xFFFF at start-up; the hardware's own reset value is not documented).
    // Rendering starts enabled for the same reason, and samples are counted.
    Maxwell3D() {
        for (u32 m = 0x0FBC; m < 0x0FCC; m += 4) regs_[m / 4] = shadow_[m / 4] = 0xFFFF;
        // (sRGB targets are written encoded and polygon edges are edges: deko3d draws to sRGB targets without ever
        // writing SET_SRGB_WRITE, and writes 1 to SET_EDGE_FLAG)
        for (u32 m : {0x1558u, 0x1514u, 0x15B8u, 0x15E4u}) regs_[m / 4] = shadow_[m / 4] = 1;
    }
    u32 Class() const override { return 0xB197; }

    Exec Write(u32 m, u32 v, Ctx& c) override {
        if (m >= 0x3800 && m < 0x3C00) { // CALL_MME_MACRO(j) / CALL_MME_DATA(j)
            const u32 j = (m - 0x3800) / 8;
            if ((m & 4) == 0) {
                if (const Exec e = FlushMacro(c); e != Exec::Done) return e;
                pending_ = true;
                pending_macro_ = j;
                params_.assign(1, v);
            } else {
                if (!pending_ || pending_macro_ != j) return c.Gap("GPU channel error: CALL_MME_DATA for macro " + std::to_string(j) + " without its call");
                params_.push_back(v);
            }
            return Exec::Done;
        }
        if (const Exec e = FlushMacro(c); e != Exec::Done) return e;
        return Method(m, v, c);
    }
    Exec EndOfSegment(Ctx& c) override {
        if (const Exec e = FlushMacro(c); e != Exec::Done) return e;
        return FlushDraw(c);
    }

private:
    inline static const std::vector<Plain> kPlain = PlainMethods(0xB197);

    // Instances of one draw arrive as draws of their own (BEGIN_INSTANCE_ID, usually from a macro's loop). A
    // draw of instance 0 is held back until something else happens; the same draw with the next instance number,
    // and no change of state between, joins it, and the renderer gets one draw with many instances.
    struct HeldDraw { u32 topology = 0, first = 0, count = 0, index_size = 0, instances = 0; } held_;
    static bool OnlyDraws(u32 m) { // methods that say what to draw, and change nothing the renderer reads
        return m == 0x1618 || m == 0x1614 || m == 0xD74 || m == 0xD78 || m == 0x17DC || m == 0x17E0 || m == 0x1214 || m == 0x1218 || (m >= 0x17E4 && m <= 0x17F8);
    }
    Exec FlushDraw(Ctx& c) {
        if (!held_.instances) return Exec::Done;
        const HeldDraw h = held_;
        held_.instances = 0;
        return Draw(h.topology, h.first, h.count, c, h.index_size, nullptr, 0, h.instances);
    }
    Exec QueueDraw(u32 topology, u32 first, u32 count, Ctx& c, u32 index_size) {
        if (held_.instances && held_.instances == instance_ && held_.topology == topology && held_.first == first && held_.count == count && held_.index_size == index_size &&
            held_.instances < 0x10000) {
            ++held_.instances;
            return Exec::Done;
        }
        if (const Exec e = FlushDraw(c); e != Exec::Done) return e;
        if (instance_ != 0 || (regs_[0x0744 / 4] & 1)) return Draw(topology, first, count, c, index_size, nullptr, instance_, 1); // (transform feedback counts each)
        held_ = {topology, first, count, index_size, 1};
        return Exec::Done;
    }

    // A draw: reads the enabled pipeline stages' programs from GPU memory (SET_PROGRAM_REGION_A/B +
    // SET_PIPELINE_PROGRAM(j): the 80-byte header, then the code), compiles them through the
    // shader cache and hands the draw to the renderer.
    Exec Draw(u32 topology, u32 first, u32 count, Ctx& c, u32 index_size, const std::vector<u32>* inline_indices, u32 instance, u32 instances) {
        bool on;
        if (const Exec e = RenderEnabled(regs_, 0x1550, 0x1944, c, on); e != Exec::Done || !on) return e;
        DrawCall d;
        d.topology = topology;
        d.first_vertex = first;
        d.vertex_count = count;
        if (index_size) {
            d.indexed = true;
            d.index_size = index_size;
            d.index_address = (u64{regs_[0x17C8 / 4] & 0xFF} << 32) | regs_[0x17CC / 4]; // SET_INDEX_BUFFER_A/B
            d.index_limit = (u64{regs_[0x17D0 / 4] & 0xFF} << 32) | regs_[0x17D4 / 4];   // SET_INDEX_BUFFER_C/D
            d.inline_indices = inline_indices;
        }
        d.instance = instance;
        d.instance_count = instances;
        const bool feedback = regs_[0x0744 / 4] & 1; // SET_STREAM_OUTPUT
        d.feedback_offset = feedback_offset_.data();
        d.regs = regs_.data();
        if (!c.gpu.shader_cache) c.gpu.shader_cache = std::make_shared<shader::ShaderCache>();
        const u64 region = (u64{regs_[0x1608 / 4] & 0xFF} << 32) | regs_[0x160C / 4];
        static const char* kSlot[6] = {"vertex A", "vertex", "tessellation init", "tessellation", "geometry", "pixel"};
        std::string summary;
        auto d_stage = [&](u32 j) { return Bits(regs_[(0x2000 + j * 64) / 4], 0, 0) != 0; };
        for (u32 j = 0; j < 6; ++j) {
            const u32 sh = regs_[(0x2000 + j * 64) / 4]; // SET_PIPELINE_SHADER(j): ENABLE 0:0, TYPE 7:4
            if (!Bits(sh, 0, 0)) continue;
            const u32 type = Bits(sh, 7, 4);
            if (j == 0 || type == 0) return c.Gap("draw: vertex program A (VERTEX_CULL_BEFORE_FETCH) is not supported yet");
            if (type > 5) return c.Gap("GPU channel error: pipeline program type " + std::to_string(type));
            static const shader::SpirvStage kStage[6] = {shader::SpirvStage::Vertex, shader::SpirvStage::Vertex, shader::SpirvStage::TessControl,
                                                         shader::SpirvStage::TessEval, shader::SpirvStage::Geometry, shader::SpirvStage::Fragment};
            DrawStage& st = d.stages[j];
            st.enabled = true;
            st.stage = kStage[type];
            st.program_address = region + regs_[(0x2004 + j * 64) / 4]; // SET_PIPELINE_PROGRAM(j)
            st.binding_group = Bits(regs_[(0x2010 + j * 64) / 4], 2, 0);   // SET_PIPELINE_BINDING(j)
            if (st.binding_group >= 5) return c.Gap("GPU channel error: binding group " + std::to_string(st.binding_group));
            st.cbufs = cbuf_bind_[st.binding_group];
            std::vector<u8> guest;
            std::string why;
            std::map<u32, u32> constants;
            if (!ReadProgramCached(c.gpu.program_code, c.as, st.program_address, shader::ShaderHeader::kSize, st.cbufs.data(), guest, constants, why)) return c.Gap("draw: " + std::string(kSlot[j]) + " program at " + Hex(st.program_address) + ": " + why);
            shader::StageInterface iface;
            iface.constants = std::move(constants);
            iface.cbuf_binding_base = j * 18;
            iface.texture_binding_base = 6 * 18 + j * kStageTextures; // after the 6 x 18 constant buffers
            iface.global_table_binding = 6 * 18 + 6 * kStageTextures + j;
            iface.image_binding = 6 * 18 + 6 * kStageTextures + 6 + j;
            // integer vertex attributes and render targets are integers to the shader
            static const shader::AttrType kKind[3] = {shader::AttrType::Float, shader::AttrType::Sint, shader::AttrType::Uint};
            for (u32 i = 0; i < 32; ++i) iface.vertex_input[i] = kKind[static_cast<int>(VertexAttributeKind(regs_[(0x1160 + 4 * i) / 4]))];
            const u32 ct = regs_[0x121C / 4]; // SET_CT_SELECT: shader output k goes to target TARGETk (3 bits each from bit 4)
            for (u32 k = 0; k < 8; ++k) {
                const u32 rt = (ct >> (4 + 3 * k)) & 7;
                iface.color_output[k] = kKind[static_cast<int>(ColorFormat(regs_[(0x0810 + rt * 64) / 4] & 0xFF).kind)];
            }
            // the alpha test (SET_ALPHA_TEST, SET_ALPHA_REF, SET_ALPHA_FUNC in OpenGL or D3D numbering) is
            // carried out by the pixel program
            if (st.stage == shader::SpirvStage::Fragment && (regs_[0x12EC / 4] & 1)) {
                const u32 fn = regs_[0x1314 / 4];
                if (fn >= 0x200 && fn <= 0x207) iface.alpha_func = fn - 0x200;
                else if (fn >= 1 && fn <= 8) iface.alpha_func = fn - 1;
                else return c.Gap("draw: alpha function " + Hex(fn));
                iface.alpha_ref = std::bit_cast<float>(regs_[0x1310 / 4]);
                if (iface.color_output[0] != shader::AttrType::Float) iface.alpha_func = 7; // (integers have no alpha test: OpenGL's rule)
            }
            if (st.stage == shader::SpirvStage::Fragment) iface.dual_source = DualSource();
            if (st.stage == shader::SpirvStage::Fragment) iface.color_saturate = regs_[0x13A8 / 4] & 0x33333333; // SET_PS_SATURATE
            // draws of points: the last program before rasterisation must write PointSize (Vulkan). From
            // the program when SET_ATTRIBUTE_POINT_SIZE (0x1910) is enabled, else SET_POINT_SIZE (0x1518)
            // (open-gpu-doc names; deko3d leaves the attribute on and sets the size register, so the
            // register decides unless the program writes a size)
            const u32 last_vtg = d_stage(4) ? 4u : d_stage(3) ? 3u : 1u;
            const bool points = j == 4 ? ReadOutputTopology(guest) == 1 : j == 3 ? Bits(regs_[0x320 / 4], 9, 8) == 0 : d.topology == 0;
            if (j == last_vtg) {
                if (feedback)
                    for (u32 b = 0; b < 4; ++b) { // SET_STREAM_OUT_BUFFER_ENABLE, _CONTROL_COMPONENT_COUNT, _STRIDE, _LAYOUT_SELECT
                        if (!(regs_[(0x0380 + 32 * b) / 4] & 1)) continue;
                        if (Bits(regs_[(0x0700 + 16 * b) / 4], 1, 0)) return c.Gap("transform feedback of a vertex stream other than 0");
                        const u32 n = Bits(regs_[(0x0704 + 16 * b) / 4], 7, 0);
                        iface.feedback_stride[b] = regs_[(0x0708 + 16 * b) / 4];
                        for (u32 k = 0; k < std::min(n, 128u); ++k)
                            iface.feedback[b << 16 | 4 * k] = 4 * Bits(regs_[(0x2800 + 128 * b + (k & ~3u)) / 4], 8 * (k % 4) + 7, 8 * (k % 4));
                    }
                iface.ignore_layer = !Bits(regs_[0x15CC / 4], 16, 16); // SET_RT_LAYER: V_SELECTS_LAYER
                iface.clip_planes = static_cast<u8>(regs_[0x1510 / 4]); // SET_USER_CLIP_ENABLE
                iface.position_swizzle = PositionSwizzle(regs_.data(), 0);
                if (points) {
                    const float ps = std::bit_cast<float>(regs_[0x1518 / 4]);
                    if (!(ps > 0.0f) || ps > 2048.0f) return c.Gap("draw: point size (SET_POINT_SIZE) " + Hex(regs_[0x1518 / 4]));
                    iface.point_size = ps;
                    iface.point_size_program = regs_[0x1910 / 4] & 1;
                }
            }
            if (st.stage == shader::SpirvStage::Fragment) iface.point_origin_bottom = !Bits(regs_[0x1604 / 4], 2, 2); // SET_POINT_SPRITE_SELECT ORIGIN
            // tessellation state (SET_TESSELLATION_PARAMETERS) and the geometry input primitive
            const u32 tp = regs_[0x320 / 4];
            iface.tess_domain = Bits(tp, 1, 0);
            const u32 spacing = Bits(tp, 5, 4);
            iface.tess_spacing = spacing == 1 ? 2 : spacing == 2 ? 1 : 0; // NV: integer, fractional odd, fractional even
            const u32 out_prims = Bits(tp, 9, 8);
            iface.tess_points = out_prims == 0;
            iface.tess_cw = out_prims == 2;
            if (st.stage == shader::SpirvStage::Geometry) {
                u32 nv;
                if (d.stages[3].enabled) nv = out_prims == 0 ? 1 : out_prims == 1 ? 2 : 3;
                else {
                    static const u32 kVerts[16] = {1, 2, 2, 2, 3, 3, 3, 0, 0, 0, 4, 4, 6, 6, 0, 0};
                    nv = kVerts[topology & 15];
                }
                if (nv == 0) return c.Gap("draw: a geometry program with topology " + std::to_string(topology));
                iface.geometry_input_vertices = nv;
            }
            st.shader = c.gpu.shader_cache->Get(st.stage, guest, iface);
            if (!st.shader->Ok()) return c.Gap("draw: " + std::string(kSlot[j]) + " program at " + Hex(st.program_address) + ": " + st.shader->error);
            // textures with integer formats are sampled with integer types: compiled again with their handles
            // (a texture that cannot be read is left to the renderer, which names the reason)
            TextureTypes(iface, *st.shader, regs_.data(), st.cbufs.data(), c.as, -1);
            if (!iface.texture_kind.empty() || !iface.texture_buffer.empty() || !iface.texture_rect.empty() || !iface.texture_absent.empty() || !iface.image_shape.empty()) {
                st.shader = c.gpu.shader_cache->Get(st.stage, guest, iface);
                if (!st.shader->Ok()) return c.Gap("draw: " + std::string(kSlot[j]) + " program at " + Hex(st.program_address) + ": " + st.shader->error);
            }
            summary += std::string(summary.empty() ? "" : ", ") + kSlot[j] + " " + Hex(st.program_address);
        }
        if (!d.stages[1].enabled) return c.Gap("draw without a vertex program");
        if (!c.gpu.renderer) return c.Gap("draw: shaders compiled (" + summary + "), but no renderer is attached yet (GPU step E)");
        if (std::string e = c.gpu.renderer->Draw(d, c.as); !e.empty()) return c.Gap("draw: " + e);
        return Exec::Done;
    }
    // Whether blending into colour target 0 uses the pixel program's second colour (SRC1 factors).
    bool DualSource() const {
        const u32 rt = regs_[0x121C / 4] >> 4 & 7;
        if (!(regs_[0x121C / 4] & 0xF) || !(regs_[(0x1360 + 4 * rt) / 4] & 1)) return false;
        const auto src1 = [&](u32 m) { const u32 f = regs_[m / 4]; return (f >= 0xC900 && f <= 0xC903) || (f >= 0x10 && f <= 0x13); };
        if (regs_[0x12E4 / 4] & 1) return src1(0x1E08 + 32 * rt) || src1(0x1E0C + 32 * rt) || ((regs_[(0x1E00 + 32 * rt) / 4] & 1) && (src1(0x1E14 + 32 * rt) || src1(0x1E18 + 32 * rt)));
        return src1(0x1344) || src1(0x1348) || ((regs_[0x133C / 4] & 1) && (src1(0x1350) || src1(0x1358)));
    }
    // A geometry program's OutputTopology (its header's bits 123:120).
    static u32 ReadOutputTopology(const std::vector<u8>& guest) { return guest.size() < shader::ShaderHeader::kSize ? 0 : guest[15] & 0xF; }
    // The header and the code up to the end of the last instruction the control-flow analysis
    // reaches (rounded up to a whole scheduling group); at most 1 MiB of code.

    bool in_draw_ = false;
    u32 topology_ = 0, instance_ = 0;
    struct Range { u32 first, count, index_size; }; // index_size 0: a vertex array
    std::vector<Range> ranges_;
    std::vector<u32> inline_;
    std::array<std::array<ConstantBufferBinding, 18>, 5> cbuf_bind_{};

    Exec FlushMacro(Ctx& c) {
        if (!pending_) return Exec::Done;
        pending_ = false;
        std::vector<u32> params;
        params.swap(params_);
        return mme_.Run(pending_macro_, params, [&](u32 m, u32 v) {
            if (m >= 0x3800) return c.Gap("a macro sent a macro call method " + Hex(m));
            return Method(m, v, c);
        }, [&](u32 m) { return shadow_[m / 4]; }, c);
    }

    Exec Method(u32 m, u32 v, Ctx& c) {
        if (m / 4 >= regs_.size()) return c.Gap("GPU channel error: 3D method " + Hex(m));
        // The macro shadow RAM (SET_MME_SHADOW_RAM_CONTROL, from the mode names and deko3d's use of them): a
        // copy of what was written, which macros read. METHOD_TRACK and METHOD_TRACK_WITH_FILTER keep it up
        // to date (what the filter leaves out is not documented: nothing is left out here), PASSTHROUGH
        // writes the register and not the copy, REPLAY writes the copy's value to the register whatever data
        // is sent (deko3d ends a clear so, to put back what it changed in passthrough).
        if (m < 0x114 || m > 0x124) {
            if (shadow_mode_ <= 1) shadow_[m / 4] = v;
            else if (shadow_mode_ == 3) v = shadow_[m / 4];
        }
        if (held_.instances && !OnlyDraws(m) && !(regs_[m / 4] == v && kPlain[m / 4] == Plain::State))
            if (const Exec e = FlushDraw(c); e != Exec::Done) return e;
        regs_[m / 4] = v;
        switch (m) {
        case 0x114: mme_ptr_ = v; return Exec::Done;                                              // LOAD_MME_INSTRUCTION_RAM_POINTER
        case 0x118: mme_.code[mme_ptr_++ % mme_.code.size()] = v; return Exec::Done;            // LOAD_MME_INSTRUCTION_RAM
        case 0x11C: start_ptr_ = v; return Exec::Done;                                            // LOAD_MME_START_ADDRESS_RAM_POINTER
        case 0x120: mme_.start[start_ptr_++ % mme_.start.size()] = v; return Exec::Done;         // LOAD_MME_START_ADDRESS_RAM
        case 0x124: shadow_mode_ = Bits(v, 1, 0); return Exec::Done;                              // SET_MME_SHADOW_RAM_CONTROL
        case 0x2310: return WriteHardwareRegister(v, c);                                          // SET_FALCON04
        case 0x2C8: { // INCREMENT_SYNC_POINT: INDEX 11:0
            const u32 id = Bits(v, 11, 0);
            if (!c.gpu.syncpoints.Valid(id)) return c.Gap("GPU channel error: INCREMENT_SYNC_POINT " + std::to_string(id));
            if (std::string e = c.gpu.Synchronise(c.as); !e.empty()) return c.Gap(e);
            c.gpu.syncpoints.Increment(id);
            return Exec::Done;
        }
        case 0x238C: cb_offset_ = v; return Exec::Done; // LOAD_CONSTANT_BUFFER_OFFSET
        case 0x1618: // BEGIN: OP 15:0, INSTANCE_ID 27:26 (first, subsequent, unchanged)
            if (in_draw_) return c.Gap("GPU channel error: BEGIN inside BEGIN/END");
            in_draw_ = true;
            topology_ = Bits(v, 15, 0);
            ranges_.clear();
            inline_.clear();
            if (Bits(v, 27, 26) == 0) instance_ = 0;
            else if (Bits(v, 27, 26) == 1) ++instance_;
            if (Bits(v, 30, 29)) return c.Gap("BEGIN split mode " + std::to_string(Bits(v, 30, 29)) + " (open begin/end)");
            return Exec::Done;
        case 0xD78: // DRAW_VERTEX_ARRAY: COUNT, from SET_VERTEX_ARRAY_START
            if (!in_draw_) return c.Gap("GPU channel error: DRAW_VERTEX_ARRAY outside BEGIN/END");
            ranges_.push_back({regs_[0xD74 / 4], v, 0});
            return Exec::Done;
        case 0x17E0: { // DRAW_INDEX_BUFFER: COUNT, from SET_INDEX_BUFFER_F with SET_INDEX_BUFFER_E's INDEX_SIZE 1:0
            if (!in_draw_) return c.Gap("GPU channel error: DRAW_INDEX_BUFFER outside BEGIN/END");
            const u32 size = Bits(regs_[0x17D8 / 4], 1, 0);
            if (size > 2) return c.Gap("GPU channel error: index size " + std::to_string(size));
            ranges_.push_back({regs_[0x17DC / 4], v, 1u << size});
            return Exec::Done;
        }
        // DRAW_INLINE_INDEX (one 32-bit index), _2X16 (EVEN 15:0 then ODD 31:16), _4X8 (INDEX0..3 from bit 0):
        // indices sent in the pushbuffer, drawn at END (each method is taken to add all its indices)
        case 0x15E8: case 0x15F0: case 0x1304:
            if (!in_draw_) return c.Gap("GPU channel error: inline indices outside BEGIN/END");
            if (inline_.size() > (16u << 20)) return c.Gap("more than 16M inline indices in one draw");
            if (m == 0x15E8) inline_.push_back(v);
            else if (m == 0x15F0) { inline_.push_back(v & 0xFFFF); inline_.push_back(v >> 16); }
            else for (u32 k = 0; k < 4; ++k) inline_.push_back((v >> (8 * k)) & 0xFF);
            return Exec::Done;
        case 0x1614: { // END
            if (!in_draw_) return c.Gap("GPU channel error: END without BEGIN");
            in_draw_ = false;
            if (!inline_.empty()) {
                if (!ranges_.empty()) return c.Gap("vertex arrays and inline indices in one BEGIN/END");
                {
                    if (const Exec e = FlushDraw(c); e != Exec::Done) return e;
                    return Draw(topology_, 0, static_cast<u32>(inline_.size()), c, 4, &inline_, instance_, 1);
                }
            }
            for (const Range& r : ranges_)
                if (const Exec e = QueueDraw(topology_, r.first, r.count, c, r.index_size); e != Exec::Done) return e;
            return Exec::Done;
        }
        case 0x1214: case 0x1218: // DRAW_VERTEX_ARRAY_BEGIN_END_INSTANCE_FIRST / _SUBSEQUENT: START 15:0, COUNT 27:16, TOPOLOGY 31:28
            instance_ = m == 0x1214 ? 0 : instance_ + 1;
            return QueueDraw(Bits(v, 31, 28), Bits(v, 15, 0), Bits(v, 27, 16), c, 0);
        // DRAW_INDEX_BUFFER{32,16,8}_BEGIN_END_INSTANCE_FIRST / _SUBSEQUENT: FIRST 15:0, COUNT 27:16, TOPOLOGY 31:28
        case 0x17E4: case 0x17E8: case 0x17EC: case 0x17F0: case 0x17F4: case 0x17F8: {
            instance_ = m <= 0x17EC ? 0 : instance_ + 1;
            static const u32 kSize[3] = {4, 2, 1};
            return QueueDraw(Bits(v, 31, 28), Bits(v, 15, 0), Bits(v, 27, 16), c, kSize[((m - 0x17E4) / 4) % 3]);
        }
        default: break;
        }
        if (m >= 0x2410 && m < 0x2410 + 5 * 32 && (m - 0x2410) % 32 == 0) { // BIND_GROUP_CONSTANT_BUFFER(j): VALID 0:0, SHADER_SLOT 8:4
            const u32 j = (m - 0x2410) / 32, slot = Bits(v, 8, 4);
            if (slot >= 18) return c.Gap("GPU channel error: constant buffer slot " + std::to_string(slot));
            ConstantBufferBinding& b = cbuf_bind_[j][slot];
            b.valid = Bits(v, 0, 0);
            b.address = (u64{regs_[0x2384 / 4] & 0xFF} << 32) | regs_[0x2388 / 4]; // SET_CONSTANT_BUFFER_SELECTOR_B/C
            b.size = Bits(regs_[0x2380 / 4], 16, 0);                               // SET_CONSTANT_BUFFER_SELECTOR_A
            return Exec::Done;
        }
        switch (m) {
        case 0x123C: { // DRAW_AUTO (inside BEGIN/END): the vertices that BYTE_COUNT bytes from SET_DRAW_AUTO_START hold
            const u32 stride = Bits(regs_[0x1318 / 4], 11, 0), start = regs_[0x13A4 / 4];
            if (!in_draw_) return c.Gap("GPU channel error: DRAW_AUTO outside BEGIN/END");
            if (!stride) return c.Gap("GPU channel error: DRAW_AUTO with a stride of 0");
            ranges_.push_back({0, v > start ? (v - start) / stride : 0, 0});
            return Exec::Done;
        }
        case 0x1530: return ClearCounter(v, c);
        case 0x1B0C: return ReportSemaphore(v, c);     // SET_REPORT_SEMAPHORE_D
        case 0x19D0: {                                  // CLEAR_SURFACE
            bool on;
            if (const Exec e = RenderEnabled(regs_, 0x1550, 0x1944, c, on); e != Exec::Done || !on) return e;
            if (!c.gpu.renderer) return c.Gap("CLEAR_SURFACE: no renderer is attached yet (GPU step E)");
            if (std::string e = c.gpu.renderer->Clear(ClearCall{v, regs_.data()}, c.as); !e.empty()) return c.Gap("clear: " + e);
            return Exec::Done;
        }
        default: break;
        }
        if (m >= 0x2800 && m < 0x2A00) return Exec::Done; // SET_STREAM_OUT_LAYOUT_SELECT(i, j): state (its two indices are not in the name table)
        if (m >= 0x0390 && m < 0x0410 && (m - 0x0390) % 32 == 0) { feedback_offset_[(m - 0x0390) / 32] = v; return Exec::Done; } // SET_STREAM_OUT_BUFFER_LOAD_WRITE_POINTER
        if (m >= 0x2390 && m < 0x23D0) { // LOAD_CONSTANT_BUFFER(i): writes at the selected buffer + offset
            const u32 size = Bits(regs_[0x2380 / 4], 16, 0);
            const u64 addr = (u64{regs_[0x2384 / 4] & 0xFF} << 32) | regs_[0x2388 / 4];
            if (cb_offset_ + 4 > size) return c.Gap("GPU channel error: LOAD_CONSTANT_BUFFER past the buffer's size");
            if (!c.as.Write(addr + cb_offset_, &v, 4)) return c.Gap("GPU channel error: constant buffer at unmapped GPU address " + Hex(addr + cb_offset_));
            cb_offset_ += 4;
            regs_[0x238C / 4] = cb_offset_;
            return Exec::Done;
        }
        if (i2m_.Handles(m)) return i2m_.Write(m, v, regs_, c);
        if (kPlain[m / 4] != Plain::Acts) return Exec::Done; // (a register the header does not name: recorded)
        const char* name = MethodNameOf(0xB197, m);
        return c.Gap(std::string("3D method ") + name + " (" + Hex(m) + "): drawing and the other 3D operations need the renderer");
    }

    // SET_FALCON04 (deko3d's FirmwareCall[4]): the graphics firmware writes the hardware register `address`
    // with the value and mask in SET_MME_SHADOW_SCRATCH(1) and (2), and sets SET_MME_SHADOW_SCRATCH(0) to 1
    // when it is done (deko3d's WriteHardwareReg macro waits for that). Registers deko3d's queue set-up
    // writes are accepted: they tune the hardware (their meaning is not documented) or are what NEXUS does
    // anyway. Any other one is refused by number.
    Exec WriteHardwareRegister(u32 address, Ctx& c) {
        const u32 value = shadow_[0x3404 / 4], mask = shadow_[0x3408 / 4];
        switch (address) {
        case 0x418800: // bits 24:23: how far conservative rasterisation dilates (dkCmdBufBindRasterizerState's caller)
        case 0x404468: case 0x419A04: case 0x419A08: case 0x419F78:
        case 0x418E40: case 0x418E44: case 0x418E58: case 0x418E5C: case 0x418E60: case 0x418E64: case 0x418E68: case 0x418E6C: break;
        default: return c.Gap("hardware register " + Hex(address) + " written through the graphics firmware (SET_FALCON04), value " + Hex(value) + ", mask " + Hex(mask));
        }
        u32& r = hardware_[address];
        r = (r & ~mask) | (value & mask);
        shadow_[0x3400 / 4] = regs_[0x3400 / 4] = 1;
        return Exec::Done;
    }

    // SET_REPORT_SEMAPHORE_D: OPERATION 1:0 (0 release, 1 acquire, 2 report only, 3 trap), COMPARISON
    // 16 (0 ==, 1 >=), REPORT 27:23, STRUCTURE_SIZE 28 (0 four words, 1 one word).
    Exec ReportSemaphore(u32 v, Ctx& c) {
        const u64 addr = (u64{regs_[0x1B00 / 4] & 0xFF} << 32) | regs_[0x1B04 / 4];
        const u32 payload = regs_[0x1B08 / 4], op = Bits(v, 1, 0), report = Bits(v, 27, 23);
        if (op == 0) {
            if (report != 0) return Counter(v, c); // (nouveau and deko3d ask for counters with REPORT_ONLY)
            if (std::string e = c.gpu.Synchronise(c.as); !e.empty()) return c.Gap(e);
            if (Bits(v, 3, 3)) { // REDUCTION: OP 11:9 (add, min, max, inc, dec, and, or, xor), FORMAT 18:17 (unsigned or signed 32 bits)
                static const u32 kReduce[8] = {5, 0, 1, 6, 7, 3, 4, 2}; // as semaphore::Reduce numbers them
                if (Bits(v, 18, 17) > 1) return c.Gap("3D report semaphore reduction of format " + std::to_string(Bits(v, 18, 17)));
                if (!semaphore::Reduce(c.as, addr, payload, kReduce[Bits(v, 11, 9)], Bits(v, 18, 17) == 1))
                    return c.Gap("GPU channel error: report semaphore at unmapped GPU address " + Hex(addr));
                return Exec::Done;
            }
            if (!semaphore::Release(c.gpu, c.as, addr, payload, !Bits(v, 28, 28)))
                return c.Gap("GPU channel error: report semaphore at unmapped GPU address " + Hex(addr));
            return Exec::Done;
        }
        if (op == 1) {
            u32 cur = 0;
            if (!c.as.Read(addr, &cur, 4)) return c.Gap("GPU channel error: report semaphore at unmapped GPU address " + Hex(addr));
            const bool ok = Bits(v, 16, 16) ? static_cast<i32>(cur - payload) >= 0 : cur == payload;
            return ok ? Exec::Done : Exec::Blocked;
        }
        if (op == 2) return Counter(v, c);
        return c.Gap("3D report semaphore operation " + std::to_string(op));
    }
    Exec Counter(u32 v, Ctx& c) { // the value (64 bits) and the time, or one word of the value
        ReportCall r;
        r.report = Bits(v, 27, 23);
        r.address = (u64{regs_[0x1B00 / 4] & 0xFF} << 32) | regs_[0x1B04 / 4];
        r.payload = regs_[0x1B08 / 4];
        r.four_words = !Bits(v, 28, 28);
        r.high_word = Bits(v, 21, 21);
        r.time = c.gpu.clock_ns ? c.gpu.clock_ns() : 0;
        if (Bits(v, 7, 5)) return c.Gap("3D report of vertex stream " + std::to_string(Bits(v, 7, 5)));
        if (c.gpu.renderer) {
            if (std::string e = c.gpu.renderer->Report(r, c.as); !e.empty()) return c.Gap("report: " + e);
            return Exec::Done;
        }
        if (r.report) return c.Gap("3D report " + std::to_string(r.report) + " (rendering counters need the renderer)");
        if (!semaphore::Release(c.gpu, c.as, r.address, r.payload, r.four_words)) return c.Gap("GPU channel error: report at unmapped GPU address " + Hex(r.address));
        return Exec::Done;
    }
    // CLEAR_REPORT_VALUE: TYPE 4:0, numbered differently from the reports.
    Exec ClearCounter(u32 v, Ctx& c) {
        u32 report = ~0u;
        switch (Bits(v, 4, 0)) {
        case 0x01: report = 2; break;   // samples passed
        case 0x02: report = 10; break;  // zcull statistics
        case 0x12: report = 1; break; case 0x13: report = 3; break; case 0x15: report = 5; break; case 0x16: report = 27; break; case 0x17: report = 29; break;
        case 0x18: report = 31; break; case 0x1A: report = 7; break; case 0x1B: report = 9; break; case 0x1C: report = 15; break; case 0x1D: report = 17; break;
        case 0x1E: report = 19; break; case 0x1F: report = 18; break;
        case 0x10: report = 11; break; case 0x11: report = 13; break; case 0x03: report = 30; break; case 0x04: report = 4; break;
        default: return c.Gap("CLEAR_REPORT_VALUE type " + std::to_string(Bits(v, 4, 0)));
        }
        if (!c.gpu.renderer) return Exec::Done; // nothing has been counted
        if (std::string e = c.gpu.renderer->ClearCounter(report); !e.empty()) return c.Gap("CLEAR_REPORT_VALUE: " + e);
        return Exec::Done;
    }

    std::array<u32, 4> feedback_offset_{};
    std::array<u32, 0x1000> shadow_{};
    u32 shadow_mode_ = 0;
    std::map<u32, u32> hardware_; // written through SET_FALCON04
    Mme mme_;
    u32 mme_ptr_ = 0, start_ptr_ = 0;
    bool pending_ = false;
    u32 pending_macro_ = 0;
    std::vector<u32> params_;
    u32 cb_offset_ = 0;
    InlineToMemory i2m_;
};

// ---------------- KEPLER_INLINE_TO_MEMORY_B (0xA140) ----------------
class InlineToMemoryClass final : public Engine {
public:
    u32 Class() const override { return 0xA140; }
    Exec Write(u32 m, u32 v, Ctx& c) override {
        if (m / 4 >= regs_.size()) return c.Gap("GPU channel error: inline-to-memory method " + Hex(m));
        regs_[m / 4] = v;
        if (i2m_.Handles(m)) return i2m_.Write(m, v, regs_, c);
        static const std::vector<Plain> kPlain = PlainMethods(0xA140);
        if (m / 4 >= kPlain.size() || kPlain[m / 4] != Plain::Acts) return Exec::Done;
        const char* name = MethodNameOf(0xA140, m);
        return c.Gap(std::string("inline-to-memory method ") + name + " (" + Hex(m) + ")");
    }

private:
    InlineToMemory i2m_;
};

// ---------------- MAXWELL_COMPUTE_B (0xB1C0) ----------------
class Compute final : public Engine {
public:
    Compute() { regs_[0x1558 / 4] = 1; } // rendering (launches) enabled
    u32 Class() const override { return 0xB1C0; }
    Exec Write(u32 m, u32 v, Ctx& c) override {
        if (m / 4 >= regs_.size()) return c.Gap("GPU channel error: compute method " + Hex(m));
        regs_[m / 4] = v;
        if (i2m_.Handles(m)) return i2m_.Write(m, v, regs_, c);
        if (m == 0x02B4) return Exec::Done;  // SEND_PCAS_A: the QMD address, used by the launch
        if (m == 0x02BC) { // SEND_SIGNALING_PCAS_B
            bool on;
            if (const Exec e = RenderEnabled(regs_, 0x1550, 0x1944, c, on); e != Exec::Done || !on) return e;
            return Launch(c);
        }
        static const std::vector<Plain> kPlain = PlainMethods(0xB1C0);
        if (m / 4 >= kPlain.size() || kPlain[m / 4] != Plain::Acts) return Exec::Done;
        const char* name = MethodNameOf(0xB1C0, m);
        return c.Gap(std::string("compute method ") + name + " (" + Hex(m) + ")");
    }

private:
    // The launch's QMD (queue meta data), version 01_07, at SEND_PCAS_A << 8 (fields: NVIDIA
    // open-gpu-doc clb1c0qmd.h, MIT). The program is at SET_PROGRAM_REGION + PROGRAM_OFFSET, with
    // no header. After the launch, the QMD's semaphore releases (without reductions) are written.
    Exec Launch(Ctx& c) {
        if (!c.gpu.renderer) return c.Gap("compute launch: no renderer is attached yet (GPU step E)");
        if (!c.gpu.shader_cache) c.gpu.shader_cache = std::make_shared<shader::ShaderCache>();
        const u64 qmd_addr = u64{regs_[0x02B4 / 4]} << 8;
        u32 q[64];
        if (!c.as.Read(qmd_addr, q, sizeof q)) return c.Gap("GPU channel error: QMD at unmapped GPU address " + Hex(qmd_addr));
        auto F = [&q](u32 hi, u32 lo) { return DescriptorBits(q, hi, lo); };
        const u32 major = F(583, 580), minor = F(579, 576);
        if (major != 1 || minor != 7) return c.Gap("compute launch: QMD version " + std::to_string(major) + "." + std::to_string(minor) + " (01_07 is supported)");
        if (F(1495, 1472)) return c.Gap("compute launch: SHADER_LOCAL_MEMORY_HIGH_SIZE (call-return stack memory)");
        const u64 region = (u64{regs_[0x1608 / 4] & 0xFF} << 32) | regs_[0x160C / 4];
        const u64 program = region + F(287, 256);
        std::vector<u8> guest;
        std::string why;
        ComputeCall call;
        for (u32 i = 0; i < 8; ++i) {
            ConstantBufferBinding& b = call.cbufs[i];
            b.valid = F(640 + i, 640 + i);
            b.address = (u64{F(967 + i * 64, 960 + i * 64)} << 32) | F(959 + i * 64, 928 + i * 64);
            b.size = F(991 + i * 64, 975 + i * 64);
        }
        shader::StageInterface iface;
        if (!ReadProgramCached(c.gpu.program_code, c.as, program, 0, call.cbufs.data(), guest, iface.constants, why)) return c.Gap("compute launch: program at " + Hex(program) + ": " + why);
        iface.cbuf_binding_base = 0;
        iface.texture_binding_base = 18;
        iface.global_table_binding = 18 + 32;
        iface.image_binding = 18 + 32 + 1;
        iface.compute_block[0] = F(607, 592);
        iface.compute_block[1] = F(623, 608);
        iface.compute_block[2] = F(639, 624);
        iface.compute_local_bytes = F(1463, 1440);
        iface.compute_shared_bytes = F(561, 544);
        call.regs = regs_.data();
        call.sampler_via_header = F(382, 382);
        call.shader = c.gpu.shader_cache->Get(shader::SpirvStage::Compute, guest, iface);
        if (!call.shader->Ok()) return c.Gap("compute launch: program at " + Hex(program) + ": " + call.shader->error);
        // integer textures are sampled with integer types: compiled again with their handles (as for draws)
        TextureTypes(iface, *call.shader, regs_.data(), call.cbufs.data(), c.as, call.sampler_via_header);
        if (!iface.texture_kind.empty() || !iface.texture_buffer.empty() || !iface.texture_rect.empty() || !iface.texture_absent.empty() || !iface.image_shape.empty()) {
            call.shader = c.gpu.shader_cache->Get(shader::SpirvStage::Compute, guest, iface);
            if (!call.shader->Ok()) return c.Gap("compute launch: program at " + Hex(program) + ": " + call.shader->error);
        }
        call.grid[0] = F(415, 384);
        call.grid[1] = F(431, 416);
        call.grid[2] = F(447, 432);
        if (std::string e = c.gpu.renderer->Dispatch(call, c.as); !e.empty()) return c.Gap("compute launch: " + e);
        // semaphore releases 0 and 1 (SEMAPHORE_RELEASE_ENABLE0/1)
        const struct { u32 enable, lo_hi, lo_lo, up_hi, up_lo, pay_hi, pay_lo, red, size; } rel[2] = {
            {202, 767, 736, 775, 768, 831, 800, 794, 799}, {203, 863, 832, 871, 864, 927, 896, 890, 895}};
        for (const auto& r : rel) {
            if (!F(r.enable, r.enable)) continue;
            if (F(r.red, r.red)) return c.Gap("compute launch: a semaphore release with a reduction");
            const u64 addr = (u64{F(r.up_hi, r.up_lo)} << 32) | F(r.lo_hi, r.lo_lo);
            if (std::string e = c.gpu.Synchronise(c.as); !e.empty()) return c.Gap(e);
            if (!semaphore::Release(c.gpu, c.as, addr, F(r.pay_hi, r.pay_lo), F(r.size, r.size) == 0))
                return c.Gap("GPU channel error: compute semaphore release at unmapped GPU address " + Hex(addr));
        }
        return Exec::Done;
    }

    InlineToMemory i2m_;
};

// ---------------- FERMI_TWOD_A (0x902D) ----------------
// Surface copies (PIXELS_FROM_MEMORY, started by writing SRC_Y0_INT), carried out on the CPU,
// pitch or block-linear. Registers: NVIDIA open-gpu-doc cl902d.h (MIT).
// - Position: destination pixel (x, y) samples the source at SRC_X0 + (x - DST_X0) * DU_DX (32.32
//   fixed point), likewise for y. With SAMPLE_MODE ORIGIN CORNER, source texel j covers [j, j + 1),
//   so point sampling takes floor(position): deko3d's blits (hardware-tested) program the 2D engine
//   so (CORNER, DU_DX = source / destination size, SRC_X0 = source start + DU_DX / 2). With ORIGIN
//   CENTER, texel j's centre is at position j: deko3d's multisample resolve uses it with bilinear
//   filtering, SRC_X0 = (samples_x - 1) / 2 and a step of samples_x, which averages a pixel's samples
//   only if that holds. Point sampling then takes the nearest texel, floor(position + 1/2) (inferred;
//   which way a tie goes is not confirmed).
// - Formats: the same format, or conversions that are exact: R and B swapped between A8R8G8B8 and
//   A8B8G8R8 (and their sRGB forms), and half floats widened to floats (RGBA, RG, R).
// - Bilinear filtering (SAMPLE_MODE FILTER BILINEAR) with either origin: the usual weights
//   between the four texels around the position, edges clamped, computed in float and rounded to
//   the destination format. The hardware's weight precision is not documented, so results may
//   differ from a Switch by one step of the format (docs/stage2/RENDERER.md). For 8-bit RGBA/BGRA
//   UNORM and 16- and 32-bit float formats with the same number of components.
// - Gaps: bilinear with other formats (sRGB, integer), other conversions
//   (narrowing, sRGB and linear mixed, X8 formats), ROP/blend, colour keys, negative steps.
class TwoD final : public Engine {
public:
    TwoD() { regs_[0x026C / 4] = 1; } // rendering (copies) enabled
    u32 Class() const override { return 0x902D; }
    Exec Write(u32 m, u32 v, Ctx& c) override {
        if (m / 4 >= regs_.size()) return c.Gap("GPU channel error: 2D method " + Hex(m));
        regs_[m / 4] = v;
        if (m == 0x08DC) { // PIXELS_FROM_MEMORY_SRC_Y0_INT
            bool on;
            if (const Exec e = RenderEnabled(regs_, 0x0264, 0x02DC, c, on); e != Exec::Done || !on) return e;
            return Copy(c);
        }
        static const std::vector<Plain> kPlain = PlainMethods(0x902D);
        if (m / 4 >= kPlain.size() || kPlain[m / 4] != Plain::Acts) return Exec::Done;
        const char* name = MethodNameOf(0x902D, m);
        return c.Gap(std::string("2D method ") + name + " (" + Hex(m) + ")");
    }

private:
    u32 R(u32 m) const { return regs_[m / 4]; }
    struct Surf {
        u32 format = 0, bpp = 0, width = 0, height = 0, depth = 1, layer = 0, pitch = 0;
        bool linear = false;
        u64 base = 0;
        BlockLinear bl;
        u64 Address(u32 x, u32 y) const { return linear ? base + u64{y} * pitch + u64{x} * bpp : base + bl.Offset(x * bpp, y, layer); }
    };
    // base: SET_DST_FORMAT (0x200) or SET_SRC_FORMAT (0x230); the other registers follow in the same order,
    // except the source has no LAYER (it is SET_SRC_DEPTH's neighbour at 0x240, which invalidates a cache)
    bool Read(Surf& s, bool dst, Ctx& c) {
        const u32 b = dst ? 0x200 : 0x230;
        s.format = R(b) & 0xFF;
        s.linear = R(b + 4) & 1;
        const u32 block = R(b + 8);
        s.depth = std::max<u32>(R(b + 0xC), 1);
        s.layer = dst ? R(0x210) : 0;
        s.pitch = dst ? R(0x214) : R(0x244);
        s.width = dst ? R(0x218) : R(0x248);
        s.height = dst ? R(0x21C) : R(0x24C);
        s.base = dst ? (u64{R(0x220) & 0xFF} << 32) | R(0x224) : (u64{R(0x250) & 0xFF} << 32) | R(0x254);
        const ColorFormatInfo f = ColorFormat(s.format);
        if (!f.name) { c.Gap("2D copy of surface format " + Hex(s.format)); return false; }
        s.bpp = f.bytes;
        if (!s.linear) s.bl = BlockLinear{s.width * s.bpp, s.height, s.depth, Bits(block, 6, 4), Bits(block, 10, 8)};
        if (!s.linear && s.layer >= s.depth) { c.Gap("2D copy to layer " + std::to_string(s.layer) + " of a surface of depth " + std::to_string(s.depth)); return false; }
        return true;
    }
    // A conversion NEXUS carries out exactly (see above), or none.
    enum class Conv { None, SwapRB, Half4, Half2, Half1, Unsupported };
    static Conv Conversion(u32 sf, u32 df) {
        if (sf == df) return Conv::None;
        auto pair = [&](u32 a, u32 b) { return (sf == a && df == b) || (sf == b && df == a); };
        if (pair(0xCF, 0xD5) || pair(0xD0, 0xD6)) return Conv::SwapRB;  // A8R8G8B8 / A8B8G8R8, sRGB alike
        if (sf == 0xCA && df == 0xC0) return Conv::Half4;               // RF16_GF16_BF16_AF16 -> RF32_GF32_BF32_AF32
        if (sf == 0xDE && df == 0xCB) return Conv::Half2;               // RF16_GF16 -> RF32_GF32
        if (sf == 0xF2 && df == 0xE5) return Conv::Half1;               // RF16 -> RF32
        return Conv::Unsupported;
    }
    static float Half(u16 h) { // IEEE half to float (exact)
        const u32 sign = u32(h >> 15) << 31, e = (h >> 10) & 0x1F, m = h & 0x3FF;
        u32 bits;
        if (e == 0) {
            if (!m) bits = sign;
            else { // subnormal: normalise
                u32 mm = m, ee = 113;
                while (!(mm & 0x400)) { mm <<= 1; --ee; }
                bits = sign | (ee << 23) | ((mm & 0x3FF) << 13);
            }
        } else if (e == 31) {
            bits = sign | 0x7F800000u | (m << 13);
        } else {
            bits = sign | ((e + 112) << 23) | (m << 13);
        }
        return std::bit_cast<float>(bits);
    }
    static void Convert(Conv k, const u8* in, u8* out, u32 out_bytes) {
        switch (k) {
        case Conv::None: std::memcpy(out, in, out_bytes); return;
        case Conv::SwapRB: out[0] = in[2]; out[1] = in[1]; out[2] = in[0]; out[3] = in[3]; return;
        default: {
            const u32 n = k == Conv::Half4 ? 4 : k == Conv::Half2 ? 2 : 1;
            for (u32 i = 0; i < n; ++i) {
                u16 hv;
                std::memcpy(&hv, in + 2 * i, 2);
                const float f = Half(hv);
                std::memcpy(out + 4 * i, &f, 4);
            }
            return;
        }
        }
    }
    // Formats bilinear filtering handles: components, and how each texel is stored.
    enum class FKind { None, Unorm8, Unorm8Bgra, F16, F32 };
    static FKind FilterKind(u32 f, u32& comps) {
        switch (f) {
        case 0xD5: comps = 4; return FKind::Unorm8;     // A8B8G8R8: bytes R, G, B, A
        case 0xCF: comps = 4; return FKind::Unorm8Bgra; // A8R8G8B8: bytes B, G, R, A
        case 0xCA: comps = 4; return FKind::F16;
        case 0xDE: comps = 2; return FKind::F16;
        case 0xF2: comps = 1; return FKind::F16;
        case 0xC0: comps = 4; return FKind::F32;
        case 0xCB: comps = 2; return FKind::F32;
        case 0xE5: comps = 1; return FKind::F32;
        default: comps = 0; return FKind::None;
        }
    }
    static void Decode(FKind k, u32 n, const u8* in, float out[4]) {
        for (u32 i = 0; i < n; ++i) {
            switch (k) {
            case FKind::Unorm8: out[i] = in[i] / 255.0f; break;
            case FKind::Unorm8Bgra: out[i] = in[i == 3 ? 3 : 2 - i] / 255.0f; break;
            case FKind::F16: { u16 h; std::memcpy(&h, in + 2 * i, 2); out[i] = Half(h); break; }
            case FKind::F32: std::memcpy(&out[i], in + 4 * i, 4); break;
            default: break;
            }
        }
    }
    static u16 ToHalf(float f) { // round to nearest even
        const u32 b = std::bit_cast<u32>(f), sign = (b >> 16) & 0x8000;
        const i32 e = i32((b >> 23) & 0xFF) - 127 + 15;
        u32 m = b & 0x7FFFFF;
        if (((b >> 23) & 0xFF) == 0xFF) return u16(sign | 0x7C00 | (m ? 0x200 : 0));
        if (e >= 31) return u16(sign | 0x7C00);
        if (e <= 0) {
            if (e < -10) return u16(sign);
            m |= 0x800000;
            const u32 shift = u32(14 - e), half = 1u << (shift - 1), rest = m & ((1u << shift) - 1);
            u32 r = m >> shift;
            if (rest > half || (rest == half && (r & 1))) ++r;
            return u16(sign | r);
        }
        u32 r = (u32(e) << 10) | (m >> 13);
        const u32 rest = m & 0x1FFF;
        if (rest > 0x1000 || (rest == 0x1000 && (r & 1))) ++r;
        return u16(sign | r);
    }
    static void Encode(FKind k, u32 n, const float in[4], u8* out) {
        for (u32 i = 0; i < n; ++i) {
            switch (k) {
            case FKind::Unorm8: case FKind::Unorm8Bgra: {
                const float v = std::clamp(in[i], 0.0f, 1.0f);
                out[k == FKind::Unorm8Bgra && i != 3 ? 2 - i : i] = static_cast<u8>(std::lround(v * 255.0f));
                break;
            }
            case FKind::F16: { const u16 h = ToHalf(in[i]); std::memcpy(out + 2 * i, &h, 2); break; }
            case FKind::F32: std::memcpy(out + 4 * i, &in[i], 4); break;
            default: break;
            }
        }
    }
    Exec Copy(Ctx& c) {
        if (R(0x2AC) != 3 && R(0x2AC) != 0) return c.Gap("2D operation " + std::to_string(R(0x2AC)) + " (ROP and blending)");
        if (R(0x29C) & 1) return c.Gap("2D copy with a colour key");
        if (R(0x88C) & 0x10) return Filtered(c);
        const bool corner = R(0x88C) & 1; // SET_PIXELS_FROM_MEMORY_SAMPLE_MODE ORIGIN
        const u64 dudx = (u64{R(0x8C4)} << 32) | R(0x8C0), dvdy = (u64{R(0x8CC)} << 32) | R(0x8C8);
        const u64 sx_fix = (u64{R(0x8D4)} << 32) | R(0x8D0), sy_fix = (u64{R(0x8DC)} << 32) | R(0x8D8);
        if ((R(0x8C4) >> 31) || (R(0x8CC) >> 31)) return c.Gap("2D copy with a negative step (mirroring)");
        if (R(0x8C4) > 0xFFFF || R(0x8CC) > 0xFFFF) return c.Gap("2D copy with a step of 65536 pixels or more");
        const u64 bias = corner ? 0 : u64{1} << 31; // centre origin: the nearest texel, floor(position + 1/2)
        Surf src, dst;
        if (!Read(src, false, c) || !Read(dst, true, c)) return Exec::Stop;
        const Conv conv = Conversion(src.format, dst.format);
        if (conv == Conv::Unsupported) return c.Gap("2D copy between formats " + Hex(src.format) + " and " + Hex(dst.format) + " (this conversion is not supported yet)");
        const u32 dx0 = R(0x8B0), dy0 = R(0x8B4), w = R(0x8B8), h = R(0x8BC);
        u32 x0 = dx0, y0 = dy0, x1 = dx0 + w, y1 = dy0 + h;
        if (R(0x290) & 1) { // SET_CLIP_ENABLE: SET_CLIP_X0/Y0/WIDTH/HEIGHT
            x0 = std::max(x0, R(0x280)); y0 = std::max(y0, R(0x284));
            x1 = std::min(x1, R(0x280) + R(0x288)); y1 = std::min(y1, R(0x284) + R(0x28C));
        }
        if (u64{w} * h > (64u << 20)) return c.Gap("a 2D copy of more than 64M pixels");
        std::vector<u8> px(src.bpp), out(dst.bpp);
        for (u32 y = y0; y < y1; ++y)
            for (u32 x = x0; x < x1; ++x) {
                // the sample position (32.32): with the corner origin texel floor(position), otherwise a whole position
                const u64 sxp = sx_fix + u64{x - dx0} * dudx + bias, syp = sy_fix + u64{y - dy0} * dvdy + bias;
                const u64 sx = sxp >> 32, sy = syp >> 32;
                if (sx >= src.width || sy >= src.height || x >= dst.width || y >= dst.height)
                    return c.Gap("2D copy outside a surface (source " + std::to_string(sx) + "," + std::to_string(sy) + ")");
                if (!c.as.Read(src.Address(static_cast<u32>(sx), static_cast<u32>(sy)), px.data(), px.size())) return c.Gap("GPU channel error: 2D copy from unmapped GPU memory");
                Convert(conv, px.data(), out.data(), dst.bpp);
                if (!c.as.Write(dst.Address(x, y), out.data(), out.size())) return c.Gap("GPU channel error: 2D copy to unmapped GPU memory");
            }
        return Exec::Done;
    }
    // A bilinear copy (see above). The source rows it needs are read once each.
    Exec Filtered(Ctx& c) {
        const double half = (R(0x88C) & 1) ? 0.5 : 0.0; // corner: texel j's centre is at j + 0.5; centre: at j
        if ((R(0x8C4) >> 31) || (R(0x8CC) >> 31)) return c.Gap("2D copy with a negative step (mirroring)");
        if (R(0x8C4) > 0xFFFF || R(0x8CC) > 0xFFFF) return c.Gap("2D copy with a step of 65536 pixels or more");
        Surf src, dst;
        if (!Read(src, false, c) || !Read(dst, true, c)) return Exec::Stop;
        u32 sn = 0, dn = 0;
        const FKind sk = FilterKind(src.format, sn), dk = FilterKind(dst.format, dn);
        if (sk == FKind::None || dk == FKind::None || sn != dn)
            return c.Gap("2D copy with bilinear filtering between formats " + Hex(src.format) + " and " + Hex(dst.format) + " (not supported yet)");
        const double dudx = ((u64{R(0x8C4)} << 32) | R(0x8C0)) / 4294967296.0, dvdy = ((u64{R(0x8CC)} << 32) | R(0x8C8)) / 4294967296.0;
        const double sx0 = ((u64{R(0x8D4)} << 32) | R(0x8D0)) / 4294967296.0, sy0 = ((u64{R(0x8DC)} << 32) | R(0x8D8)) / 4294967296.0;
        const u32 dx0 = R(0x8B0), dy0 = R(0x8B4), w = R(0x8B8), h = R(0x8BC);
        u32 x0 = dx0, y0 = dy0, x1 = dx0 + w, y1 = dy0 + h;
        if (R(0x290) & 1) {
            x0 = std::max(x0, R(0x280)); y0 = std::max(y0, R(0x284));
            x1 = std::min(x1, R(0x280) + R(0x288)); y1 = std::min(y1, R(0x284) + R(0x28C));
        }
        if (u64{w} * h > (64u << 20)) return c.Gap("a 2D copy of more than 64M pixels");
        if (x1 > dst.width || y1 > dst.height) return c.Gap("2D copy outside the destination surface");
        if (!src.width || !src.height) return c.Gap("2D copy from an empty surface");
        std::map<u32, std::vector<float>> rows; // source row -> its texels decoded
        auto row = [&](u32 y, const std::vector<float>*& out) {
            auto it = rows.find(y);
            if (it == rows.end()) {
                std::vector<float> r(u64{src.width} * 4);
                std::vector<u8> px(src.bpp);
                for (u32 x = 0; x < src.width; ++x) {
                    if (!c.as.Read(src.Address(x, y), px.data(), px.size())) return false;
                    Decode(sk, sn, px.data(), &r[u64{x} * 4]);
                }
                it = rows.emplace(y, std::move(r)).first;
            }
            out = &it->second;
            return true;
        };
        std::vector<u8> out(dst.bpp);
        for (u32 y = y0; y < y1; ++y) {
            const double v = sy0 + (y - dy0) * dvdy - half;
            const double fy = std::floor(v);
            const float ty = static_cast<float>(v - fy);
            const u32 ya = static_cast<u32>(std::clamp<double>(fy, 0, src.height - 1)), yb = static_cast<u32>(std::clamp<double>(fy + 1, 0, src.height - 1));
            const std::vector<float>* ra;
            const std::vector<float>* rb;
            if (!row(ya, ra) || !row(yb, rb)) return c.Gap("GPU channel error: 2D copy from unmapped GPU memory");
            for (u32 x = x0; x < x1; ++x) {
                const double u = sx0 + (x - dx0) * dudx - half;
                const double fx = std::floor(u);
                const float tx = static_cast<float>(u - fx);
                const u32 xa = static_cast<u32>(std::clamp<double>(fx, 0, src.width - 1)), xb = static_cast<u32>(std::clamp<double>(fx + 1, 0, src.width - 1));
                float o[4];
                for (u32 k = 0; k < sn; ++k) {
                    const float top = (*ra)[xa * 4 + k] * (1 - tx) + (*ra)[xb * 4 + k] * tx;
                    const float bot = (*rb)[xa * 4 + k] * (1 - tx) + (*rb)[xb * 4 + k] * tx;
                    o[k] = top * (1 - ty) + bot * ty;
                }
                Encode(dk, dn, o, out.data());
                if (!c.as.Write(dst.Address(x, y), out.data(), out.size())) return c.Gap("GPU channel error: 2D copy to unmapped GPU memory");
            }
        }
        return Exec::Done;
    }
};

// ---------------- MAXWELL_DMA_COPY_A (0xB0B5) ----------------
class DmaCopy final : public Engine {
public:
    DmaCopy() { regs_[0x025C / 4] = 1; } // copies enabled
    u32 Class() const override { return 0xB0B5; }
    Exec Write(u32 m, u32 v, Ctx& c) override {
        if (m / 4 >= regs_.size()) return c.Gap("GPU channel error: copy method " + Hex(m));
        regs_[m / 4] = v;
        if (m == 0x300) {
            bool on;
            if (const Exec e = RenderEnabled(regs_, 0x0254, 0, c, on); e != Exec::Done || !on) return e; // (it has no override)
            return Launch(v, c);
        }
        static const std::vector<Plain> kPlain = PlainMethods(0xB0B5);
        if (m / 4 >= kPlain.size() || kPlain[m / 4] != Plain::Acts) return Exec::Done;
        const char* name = MethodNameOf(0xB0B5, m);
        if (!std::strncmp(name, "OFFSET_", 7) || !std::strncmp(name, "PITCH_", 6) || !std::strcmp(name, "LINE_LENGTH_IN") || !std::strcmp(name, "LINE_COUNT"))
            return Exec::Done; // copy parameters
        return c.Gap(std::string("copy method ") + name + " (" + Hex(m) + ")");
    }

private:
    u32 R(u32 m) const { return regs_[m / 4]; }

    struct Surface {
        bool pitch = true;
        u64 base = 0;
        u32 pitch_bytes = 0;
        BlockLinear bl;
        u32 x0 = 0, y0 = 0, z = 0; // origin (bytes, rows) and layer
        u64 Address(u32 x_bytes, u32 y) const {
            if (pitch) return base + u64{y} * pitch_bytes + x_bytes;
            return base + bl.Offset(x0 + x_bytes, y0 + y, z);
        }
    };

    bool BlockSurface(Surface& s, u32 block_size, u32 width, u32 height, u32 depth, u32 layer, u32 origin, u32 unit, Ctx& c) {
        if (Bits(block_size, 3, 0) != 0) { c.Gap("copy with a block width other than one GOB"); return false; }
        if (Bits(block_size, 15, 12) != 1) { c.Gap("copy with Tesla-style 4-row GOBs"); return false; }
        s.pitch = false;
        s.bl.width_bytes = width * unit;
        s.bl.height = height;
        s.bl.depth = std::max<u32>(depth, 1);
        s.bl.block_height_log2 = Bits(block_size, 7, 4);
        s.bl.block_depth_log2 = Bits(block_size, 11, 8);
        s.x0 = Bits(origin, 15, 0) * unit;
        s.y0 = Bits(origin, 31, 16);
        s.z = layer;
        return true;
    }

    // LAUNCH_DMA: DATA_TRANSFER_TYPE 1:0, SEMAPHORE_TYPE 4:3, INTERRUPT_TYPE 6:5, SRC/DST_MEMORY_LAYOUT 7/8
    // (1 pitch), MULTI_LINE_ENABLE 9, REMAP_ENABLE 10, SRC/DST_TYPE 12/13 (1 physical), SEMAPHORE_REDUCTION
    // 17:14, its SIGN 18 and ENABLE 19.
    Exec Launch(u32 v, Ctx& c) {
        if (Bits(v, 12, 12) || Bits(v, 13, 13)) return c.Gap("copy with physical addresses");
        if (Bits(v, 1, 0) != 0) {
            const bool remap = Bits(v, 10, 10), multi = Bits(v, 9, 9);
            const u32 rc = R(0x708);
            const u32 comp = Bits(rc, 17, 16) + 1, nsrc = Bits(rc, 21, 20) + 1, ndst = Bits(rc, 25, 24) + 1;
            const u32 src_unit = remap ? comp * nsrc : 1, dst_unit = remap ? comp * ndst : 1;
            const u32 count = R(0x418);              // bytes, or elements with remap
            const u32 lines = multi ? R(0x41C) : 1;
            Surface src, dst;
            src.base = (u64{R(0x400) & 0xFF} << 32) | R(0x404);
            dst.base = (u64{R(0x408) & 0xFF} << 32) | R(0x40C);
            src.pitch_bytes = R(0x410);
            dst.pitch_bytes = R(0x414);
            if (!Bits(v, 7, 7) && !BlockSurface(src, R(0x728), R(0x72C), R(0x730), R(0x734), R(0x738), R(0x73C), src_unit, c)) return Exec::Stop;
            if (!Bits(v, 8, 8) && !BlockSurface(dst, R(0x70C), R(0x710), R(0x714), R(0x718), R(0x71C), R(0x720), dst_unit, c)) return Exec::Stop;
            if (!multi && (!src.pitch || !dst.pitch)) return c.Gap("single-line copy with a block-linear surface");
            std::vector<u8> in(u64{count} * src_unit), out(u64{count} * dst_unit);
            for (u32 y = 0; y < lines; ++y) {
                if (src.pitch) {
                    if (!c.as.Read(src.Address(0, y), in.data(), in.size())) return c.Gap("GPU channel error: copy from unmapped GPU address " + Hex(src.Address(0, y)));
                } else {
                    for (u32 x = 0; x < in.size(); ++x)
                        if (!c.as.Read(src.Address(x, y), &in[x], 1)) return c.Gap("GPU channel error: copy from unmapped GPU address " + Hex(src.Address(x, y)));
                }
                if (remap) {
                    // destination component i takes source component (0-3), CONST_A (4), CONST_B (5) or
                    // is not written (6)
                    for (u32 x = 0; x < count; ++x)
                        for (u32 i = 0; i < ndst; ++i) {
                            const u32 sel = Bits(rc, 4 * i + 2, 4 * i);
                            u8* d = &out[(u64{x} * ndst + i) * comp];
                            if (sel <= 3) {
                                if (sel >= nsrc) return c.Gap("copy remap reading source component " + std::to_string(sel) + " of " + std::to_string(nsrc));
                                std::memcpy(d, &in[(u64{x} * nsrc + sel) * comp], comp);
                            } else if (sel == 4 || sel == 5) {
                                const u32 k = R(sel == 4 ? 0x700 : 0x704);
                                std::memcpy(d, &k, comp);
                            } else if (sel == 6) {
                                // NO_WRITE: keep the destination's bytes
                                const u64 a = dst.Address((x * ndst + i) * comp, y);
                                if (!c.as.Read(a, d, comp)) return c.Gap("GPU channel error: copy to unmapped GPU address " + Hex(a));
                            } else {
                                return c.Gap("copy remap selector " + std::to_string(sel));
                            }
                        }
                } else {
                    out = in;
                }
                if (dst.pitch) {
                    if (!c.as.Write(dst.Address(0, y), out.data(), out.size())) return c.Gap("GPU channel error: copy to unmapped GPU address " + Hex(dst.Address(0, y)));
                } else {
                    for (u32 x = 0; x < out.size(); ++x)
                        if (!c.as.Write(dst.Address(x, y), &out[x], 1)) return c.Gap("GPU channel error: copy to unmapped GPU address " + Hex(dst.Address(x, y)));
                }
            }
        }
        // semaphore after the copy: 1 one word, 2 four words (with a timestamp)
        const u32 st = Bits(v, 4, 3);
        if (st == 1 || st == 2) {
            const u64 sa = (u64{R(0x240) & 0xFF} << 32) | R(0x244);
            bool ok;
            if (Bits(v, 19, 19)) {
                const u32 red = Bits(v, 17, 14);
                if (red > 7) return c.Gap("copy semaphore reduction " + std::to_string(red));
                ok = semaphore::Reduce(c.as, sa, R(0x248), red, !Bits(v, 18, 18));
            } else {
                if (std::string e = c.gpu.Synchronise(c.as); !e.empty()) return c.Gap(e);
                ok = semaphore::Release(c.gpu, c.as, sa, R(0x248), st == 2);
            }
            if (!ok) return c.Gap("GPU channel error: copy semaphore at unmapped GPU address " + Hex(sa));
        } else if (st == 3) {
            return c.Gap("copy semaphore type 3");
        }
        return Exec::Done;
    }
};

} // namespace

std::unique_ptr<Engine> MakeEngine(u32 cls) {
    switch (cls) {
    case 0xB197: return std::make_unique<Maxwell3D>();
    case 0xB0B5: return std::make_unique<DmaCopy>();
    case 0xA140: return std::make_unique<InlineToMemoryClass>();
    case 0x902D: return std::make_unique<TwoD>();
    case 0xB1C0: return std::make_unique<Compute>();
    default: return nullptr;
    }
}

} // namespace nexus::gpu
