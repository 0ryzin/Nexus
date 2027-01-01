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
#include <bitset>
#include <cstdio>
#include <cstring>
#include <functional>

#include "gpu/block_linear.h"
#include "gpu/formats.h"
#include "gpu/storage_image.h"
#include "gpu/pixel.h"
#include "gpu/surface_copy.h"
#include "gpu/texture.h"
#include "gpu/gpu.h"
#include "gpu/mme_turing.h"
#include "gpu/renderer.h"
#include "gpu/shader/ampere.h"
#include "gpu/shader/cache.h"
#include "gpu/shader/cfg.h"
#include "gpu/shader/fill_rectangle.h"

namespace nexus::gpu {

Exec Ctx::Gap(std::string what) {
    left_out = gpu.LeaveOut(what);
    if (left_out) return Exec::Done;
    stop = std::move(what);
    return Exec::Stop;
}


#include "gpu/method_tables.inc"
#include "gpu/draw_texture.inc"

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
    case 0xC797: return m == 0x560 ? "MME_DMA_READ_FIFOED" : Lookup(kAmpere3DMethods, m);
    case 0xC7B5: return Lookup(kAmpereDmaCopyMethods, m);
    case 0xC7C0: return m == 0x560 ? "MME_DMA_READ_FIFOED" : Lookup(kAmpereComputeMethods, m);
    case 0xC56F: return Lookup(kAmpereGpfifoMethods, m);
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
bool Reduce(Gpu& gpu, AddressSpace& as, u64 addr, u32 payload, u32 op, bool is_signed) {
    u32 cur = 0;
    u64 to_come = 0;
    const bool after = gpu.renderer && as.Find(addr) && as.Find(addr + 3) && gpu.renderer->ToCome(as, addr, 4, to_come); // (after a signal that is still to come there)
    if (after) cur = static_cast<u32>(to_come);
    else if (!as.Read(addr, &cur, 4)) return false;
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
    const auto write = [&gpu, &as, addr, r] {
        if (!as.Write(addr, &r, 4)) return false;
        gpu.semaphore_pages.Released(as, addr, 4);
        gpu.MeetWaiting(as);
        return true;
    };
    const u64 value = r;
    return (after && gpu.renderer->Later(as, addr, 4, [write] { write(); }, &value)) || write();
}
static bool Later(Gpu& gpu, AddressSpace& as, u64 addr, u32 bytes, u64 value, std::function<void()> f) { return gpu.renderer && as.Find(addr) && as.Find(addr + bytes - 1) && gpu.renderer->Later(as, addr, bytes, std::move(f), &value); }
static bool Release64Now(Gpu& gpu, AddressSpace& as, u64 addr, u64 payload, bool timestamp);
static bool ReleaseNow(Gpu& gpu, AddressSpace& as, u64 addr, u32 payload, bool four_words) {
    if (!four_words) {
        if (!as.Write(addr, &payload, 4)) return false;
        gpu.semaphore_pages.Released(as, addr, 4);
        gpu.MeetWaiting(as);
        return true;
    }
    const u64 t = gpu.clock_ns ? gpu.clock_ns() : 0;
    const u32 w[4] = {payload, 0, static_cast<u32>(t), static_cast<u32>(t >> 32)};
    if (!as.Write(addr, w, sizeof w)) return false;
    gpu.semaphore_pages.Released(as, addr, sizeof w);
    gpu.MeetWaiting(as);
    return true;
}
bool Release(Gpu& gpu, AddressSpace& as, u64 addr, u32 payload, bool four_words) {
    return Later(gpu, as, addr, four_words ? 16 : 4, payload, [&gpu, &as, addr, payload, four_words] { ReleaseNow(gpu, as, addr, payload, four_words); }) || ReleaseNow(gpu, as, addr, payload, four_words);
}
bool Release64(Gpu& gpu, AddressSpace& as, u64 addr, u64 payload, bool timestamp) {
    if (Later(gpu, as, addr, timestamp ? 16 : 8, payload, [&gpu, &as, addr, payload, timestamp] { Release64Now(gpu, as, addr, payload, timestamp); })) return true;
    return Release64Now(gpu, as, addr, payload, timestamp);
}
static bool Release64Now(Gpu& gpu, AddressSpace& as, u64 addr, u64 payload, bool timestamp) {
    const u64 w[2] = {payload, gpu.clock_ns ? gpu.clock_ns() : 0};
    if (!as.Write(addr, w, timestamp ? 16 : 8)) return false;
    gpu.semaphore_pages.Released(as, addr, timestamp ? 16 : 8);
    gpu.MeetWaiting(as);
    return true;
}
bool Acquire(Gpu& gpu, AddressSpace& as, u64 addr, u32 payload, u32 test, bool& met) {
    u32 v = 0;
    // A release before this one that is still to come: the card's own work goes on in its order, so its value is what this sees, and nobody
    // waits. (Read from memory, the processor waited for everything until then: in each picture of Ocarina of Time, 4,620 times.)
    if (u64 to_come = 0; gpu.renderer && gpu.renderer->ToCome(as, addr, 4, to_come)) v = static_cast<u32>(to_come);
    else {
        if (!as.Read(addr, &v, 4)) return false;
        v = gpu.semaphore_pages.Seen(as, addr, v);
    }
    switch (test) {
    case AcqEqual: met = v == payload; break;
    case AcqStrictGeq: met = v >= payload; break;
    case AcqCircularGeq: met = static_cast<i32>(v - payload) >= 0; break;
    case AcqAnd: met = (v & payload) != 0; break;
    default: met = (v & payload) == 0; break; // AcqNor
    }
    return true;
}
} // namespace semaphore

void SemaphorePages::Released(AddressSpace& as, u64 addr, u32 bytes) {
    if (regions_.empty()) return;
    const u64 page = addr & ~u64{0xFFF};
    if (regions_.count(page)) { // a first page: the word has a counter of its own
        for (u64 at = addr & ~u64{3}; at < addr + bytes; at += 4) { direct_.insert(at); apart_.erase(at); }
        return;
    }
    if (page < 0x1000 || !regions_.count(page - 0x1000)) return;
    for (u32 k = 0; k < bytes; k += 4) {
        const u64 to = addr + k - 0x1000;
        u32 v = 0, there = 0;
        if (!as.Read(addr + k, &v, 4)) return;
        if (!direct_.count(to & ~u64{3})) { as.Write(to, &v, 4); continue; }
        if (as.Read(to, &there, 4)) apart_[to & ~u64{3}] = {v, there};
    }
}
u32 SemaphorePages::Seen(AddressSpace&, u64 addr, u32 in_memory) {
    const auto it = apart_.find(addr & ~u64{3});
    if (it == apart_.end()) return in_memory;
    if (it->second.memory != in_memory) { apart_.erase(it); return in_memory; } // written since: newer
    return it->second.value;
}

namespace semaphore {
bool Test(Gpu& gpu, AddressSpace& as, u64 addr, u64 want, u32 test, bool wide, bool& met) {
    if (!wide) return Acquire(gpu, as, addr, static_cast<u32>(want), test, met);
    u64 now = 0;
    if (!(gpu.renderer && gpu.renderer->ToCome(as, addr, 8, now)) && !as.Read(addr, &now, 8)) return false;
    met = test == AcqEqual ? now == want : test == AcqStrictGeq ? now >= want : test == AcqCircularGeq ? static_cast<i64>(now - want) >= 0 : test == AcqAnd ? (now & want) != 0 : (now & want) == 0;
    return true;
}
Exec Await(Ctx& c, u64 addr, u64 want, u32 test, bool wide) {
    Channel::Waiting& w = c.ch.waiting;
    bool met = false;
    if (w.on && w.met && w.address == addr && w.want == want) met = true;
    else if (!Test(c.gpu, c.as, addr, want, test, wide, met)) return c.Gap("GPU channel error: semaphore acquire at unmapped GPU address " + Hex(addr));
    c.ch.push.words = 0; // (what follows may have been written while this waited)
    if (met) { w.on = false; return Exec::Done; }
    w = {true, false, wide, addr, want, test};
    return Exec::Blocked;
}
} // namespace semaphore
void Gpu::MeetWaiting(AddressSpace& as) {
    for (Channel* ch : channels_)
        if (Channel::Waiting& w = ch->waiting; w.on && !w.met) semaphore::Test(*this, as, w.address, w.want, w.test, w.wide, w.met);
}

// SET_RENDER_ENABLE_A..C (a GPU address and MODE 2:0) with SET_RENDER_ENABLE_OVERRIDE: whether draws,
// clears, launches and copies are carried out. Modes: 0 never, 1 always, 2 when the value at the address
// is not zero, 3 and 4 when two reports, at the address and 16 bytes on, are equal or are not (nouveau's
// use of them for occlusion queries: the report before and the one after).
const char* const kCountedBefore = "what is drawn only when enough of something else was seen goes by an earlier picture, or is drawn, while the graphics card has not counted that yet: nothing waits for it";
Exec RenderEnabled(const std::array<u32, 0x1000>& regs, u32 a, u32 override_method, Ctx& c, bool& on) {
    const u32 mode = regs[(a + 8) / 4] & 7, force = override_method ? regs[override_method / 4] & 3 : 0;
    if (force) { on = force == 1; return Exec::Done; }
    on = mode == 1;
    if (mode <= 1) return Exec::Done;
    if (mode > 4) return c.Gap("render enable mode " + std::to_string(mode));
    const u64 addr = (u64{regs[a / 4] & 0xFF} << 32) | regs[(a + 4) / 4];
    u64 v[3] = {};
    bool samples = false;
    if (c.gpu.renderer && c.gpu.renderer->AsItWillBe(c.as, addr, mode == 2 ? 8 : 24, v, c.gpu.clock_ns ? c.gpu.clock_ns() : 0, samples)) { if (samples) c.gpu.TellOnce(kCountedBefore); }
    else if (!c.as.Read(addr, v, mode == 2 ? 8 : 24)) return c.Gap("GPU channel error: render enable condition at unmapped GPU address " + Hex(addr));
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

bool InlineToMemory::Take(u64 address, u32 words, const std::array<u32, 0x1000>& regs, Ctx& c, Exec& r) {
    const u32 launch = regs[0x1B0 / 4];
    const u64 dst = (u64{regs[0x188 / 4] & 0xFF} << 32) | regs[0x18C / 4], n = expected_;
    if (!active_ || !data_.empty() || n > u64{words} * 4 || n + 4 <= u64{words} * 4 || !Bits(launch, 0, 0) || regs[0x184 / 4] != 1 || !c.gpu.renderer || !c.gpu.renderer->CopyBytes(address, dst, n, c.as)) return false;
    active_ = false;
    c.gpu.PutThere(dst, n, address);
    r = Finish(regs, c);
    return true;
}

Exec InlineToMemory::Flush(const std::array<u32, 0x1000>& regs, Ctx& c) {
    active_ = false;
    auto R = [&](u32 m) { return regs[m / 4]; };
    const u32 launch = R(0x1B0);
    const u32 line = R(0x180), lines = R(0x184);
    const u64 dst = (u64{R(0x188) & 0xFF} << 32) | R(0x18C);
    c.gpu.PutThere(dst, u64{line} * lines, 0);
    const AddressSpace::Reading what(c.as, "data that comes with the commands");
    std::string why;
    const auto tell = [&](u64 bytes) { // (what the processor then waits for)
        if (c.gpu.renderer && c.gpu.renderer->OnTheCard(c.as, dst, std::min<u64>(bytes, 4096)))
            c.gpu.TellOnce(std::string("data that comes with the commands is written by the processor over what the graphics card works on, which it waits for: ") + (bytes > 4096 ? "much" : "a little") + ": " + c.gpu.renderer->why_moved);
    };
    RectCopy r;
    r.dst.address = dst;
    r.row_bytes = line;
    r.rows = lines;
    r.data = data_.data();
    if (Bits(launch, 0, 0)) { // pitch
        r.dst.pitch_bytes = R(0x190);
        if (c.gpu.renderer && (lines == 1 || R(0x190) >= line) && c.gpu.renderer->CopyRect(r, c.as, why)) return Finish(regs, c);
        if (!why.empty()) return c.Gap("inline-to-memory: " + why);
        tell(u64{line} * lines);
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
        r.dst.pitch = false;
        r.dst.bl = s;
        r.dst.x = x0; r.dst.y = y0; r.dst.z = z;
        if (c.gpu.renderer && c.gpu.renderer->CopyRect(r, c.as, why)) return Finish(regs, c);
        if (!why.empty()) return c.Gap("inline-to-memory: " + why);
        tell(u64{line} * lines);
        if (c.gpu.renderer && !x0 && !y0 && !z && line == s.width_bytes && lines == s.height) c.gpu.renderer->Overwritten(c.as, dst, line, lines);
        if (!WriteRect(c.as, dst, s, {x0, y0, z, line, lines}, data_.data())) return c.Gap("GPU channel error: inline-to-memory write to unmapped GPU memory (surface " + Hex(dst) + ")");
    }
    return Finish(regs, c);
}

Exec InlineToMemory::Finish(const std::array<u32, 0x1000>& regs, Ctx& c) {
    auto R = [&](u32 m) { return regs[m / 4]; };
    const u32 launch = R(0x1B0);
    // completion: 0 flush disabled, 1 flush only, 2 release the semaphore at SET_I2M_SEMAPHORE_A/B/C
    const u32 completion = Bits(launch, 5, 4);
    if (completion == 2) {
        if (std::string e = c.gpu.BeforeSignal(c.as); !e.empty()) return c.Gap(e);
        const u64 sa = (u64{R(0x1DC) & 0xFF} << 32) | R(0x1E0);
        const bool one_word = Bits(launch, 12, 12);
        if (Bits(launch, 1, 1)) { // reduction
            static const u8 map[8] = {5, 0, 1, 6, 7, 3, 4, 2}; // RED_ADD MIN MAX INC DEC AND OR XOR -> Reduce's ops
            if (!semaphore::Reduce(c.gpu, c.as, sa, R(0x1E4), map[Bits(launch, 15, 13)], Bits(launch, 3, 2) == 1))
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
        "STOP_SHADER_PERFORMANCE_COUNTER", "ENABLE_SHADER_PERFORMANCE_SNAPSHOT_COUNTER", "DISABLE_SHADER_PERFORMANCE_SNAPSHOT_COUNTER",
        "FE_ATOMIC_SEQUENCE_BEGIN", "FE_ATOMIC_SEQUENCE_END", "INVALIDATE_RASTER_CACHE_NO_WFI", "THROTTLE_SM", "MME_DMA_SYSMEMBAR", "SCG_HYSTERESIS_CONTROL",
        "ACTIVATE_PERF_SETTINGS_FOR_COMPUTE_CONTEXT",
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
                        // (after a subtraction the bit says that nothing was borrowed)
                        const u64 s = u64{a} + b + (carry_from_sub ? !carry : carry); result = static_cast<u32>(s); carry = s >> 32; carry_from_sub = false; break;
                    }
                    // SUB then SBB: the second takes one more off when the first borrowed (a 64-bit subtraction)
                    case 2: result = a - b; carry = a < b; carry_from_sub = true; break;
                    case 3: {
                        const u64 s = u64{a} - b - (carry_from_sub ? carry : !carry); result = static_cast<u32>(s); carry = s >> 32 & 1; carry_from_sub = true; break;
                    }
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
bool ReadProgramCode(AddressSpace& as, u64 addr, u32 header_bytes, bool ampere, const ConstantBufferBinding* cbufs, std::vector<u8>& out, std::map<u32, u32>& constants, std::string& why) {
    shader::ConstantReader table = [&](u32 slot, u32 offset, u32& v) {
        offset &= 0xFFFF;
        if (slot >= 18 || !cbufs[slot].valid || offset + 4 > cbufs[slot].size || !cbufs[slot].Read(as, offset, &v, 4)) return false;
        constants[slot << 16 | offset] = v;
        return true;
    };
    shader::CodeReader read = [&as, addr, header_bytes](u32 o, u64& w) { return as.Read(addr + header_bytes + o, &w, 8); };
    const shader::Cfg cfg = ampere ? shader::BuildAmpereCfg(read, 1u << 20, table) : shader::BuildCfg(read, 8, 1u << 20, table);
    u32 end = 0;
    for (const shader::Block& b : cfg.blocks) end = std::max(end, shader::CodeOffset(b.end));
    if (!cfg.error.empty()) end = std::max(end, cfg.error_offset + (ampere ? 16 : 8)); // the compiler reports the error from these bytes
    end = (end + 31) & ~31u;
    out.resize(header_bytes + end);
    if (!as.Read(addr, out.data(), out.size())) { why = "unmapped GPU memory"; return false; }
    return true;
}
// The same, without the analysis when the code and the constants it depended on are still what they were
// at that address the last time (the usual case: programs are drawn with again and again).
// The code stays where it is until the next call.
const ProgramCode* ReadProgramCached(ProgramCodeCache& cache, AddressSpace& as, u64 addr, u32 header_bytes, bool ampere, const ConstantBufferBinding* cbufs, std::string& why) {
    auto it = cache.find({as.id(), addr});
    if (it != cache.end() && it->second.header_bytes == header_bytes) {
        const std::vector<u8>& code = it->second.code;
        static thread_local std::vector<u8> now_there; // (only ever grows: nothing is cleared at each draw)
        AccessObserver* const o = as.access_observer();
        bool same = o && o->SameCode(as, addr, code, it->second.stamp);
        if (!same) {
            if (now_there.size() < code.size()) now_there.resize(code.size());
            if (o) o->Mark(as, addr, code.size(), it->second.stamp); // first: a write from now on makes it look again
            same = as.Read(addr, now_there.data(), code.size()) && !std::memcmp(now_there.data(), code.data(), code.size());
        }
        for (auto [at, v] : it->second.constants) {
            const ConstantBufferBinding& b = cbufs[at >> 16];
            u32 now = 0;
            same = same && b.valid && (at & 0xFFFF) + 4 <= b.size && b.Read(as, at & 0xFFFF, &now, 4) && now == v;
        }
        if (same) return &it->second;
    }
    ProgramCode p;
    p.header_bytes = header_bytes;
    if (!ReadProgramCode(as, addr, header_bytes, ampere, cbufs, p.code, p.constants, why)) return nullptr;
    p.hash = shader::ShaderCache::HashCode(p.code);
    if (cache.size() >= 4096) cache.clear();
    return &(cache[{as.id(), addr}] = std::move(p));
}

// ---------------- MAXWELL_B (0xB197) ----------------
// Without a cache kept on disk: one of this run, whose programs are made for the renderer's device all the same.
void NeedShaderCache(Gpu& gpu) {
    if (!gpu.shader_cache && gpu.renderer) gpu.shader_cache = gpu.renderer->NewShaderCache();
    if (!gpu.shader_cache) gpu.shader_cache = std::make_shared<shader::ShaderCache>();
}
// Tells what the renderer put zeros for, and hands its answer on.
std::string Told(Gpu& gpu, std::string answer) {
    for (const std::string& what : gpu.renderer->notices) gpu.TellOnce(what);
    gpu.renderer->notices.clear();
    return answer;
}
// What the compiler must know of the textures a compiled program uses: handles whose texture holds
// integers, and handles whose header is a buffer. (A texture that cannot be read is left to the
// renderer, which names the reason.) The program is then compiled again with them.
// A binding that holds no texture the program can read: games leave them where the program's path does not
// go, so it reads as zeros, and is told once.
// The same for a program whose textures (every word of their headers and samplers) are those of an earlier draw: what came of them then,
// without working any of it out again. Most draws of a game are so.
struct StageMemo final : TextureMemo {
    std::shared_ptr<const shader::CompiledShader> first, last; // as it was compiled without knowing them, and with
    std::array<u32, shader::kVaryingWords> missing{};
    u64 space = 0;
    std::vector<u32> words;
};
class StageMemos {
public:
    static constexpr u32 kPlaces = 8192, kWays = 4;
    // Reads the textures of `sh` into `words_`; false: they cannot all be read, or it has too many.
    bool Read(const shader::CompiledShader& sh, const u32* regs, const ConstantBufferBinding* cbufs, AddressSpace& as, int sampler_via_header, const std::array<u32, shader::kVaryingWords>& missing) {
        ready_ = false;
        if ((sh.textures.empty() && sh.images.empty()) || sh.textures.size() > 48 || sh.images.size() > 16 || sh.uses_pool) return false;
        words_.resize(sh.textures.size() * 16 + sh.images.size() * 8);
        why_.clear();
        if (!ReadTextureWords(regs, cbufs, sh, as, sampler_via_header, words_.data(), why_)) return false;
        u64 h = reinterpret_cast<uintptr_t>(&sh) ^ as.generation() * 0x9E3779B97F4A7C15ull;
        for (size_t k = 0; k < words_.size(); k += 2) { u64 w; std::memcpy(&w, &words_[k], 8); h = (h ^ w) * 0xBF58476D1CE4E5B9ull; h ^= h >> 29; }
        for (const u32 m : missing) h = (h ^ m) * 0x9E3779B97F4A7C15ull;
        place_ = static_cast<u32>(h >> 40) & (kPlaces - 1) & ~(kWays - 1);
        missing_ = missing;
        space_ = as.generation() ^ u64{as.id()} << 44;
        shader_ = &sh;
        return ready_ = true;
    }
    std::shared_ptr<StageMemo> Find() const {
        if (!ready_ || places_.empty()) return nullptr;
        for (u32 k = 0; k < kWays; ++k) {
            const auto& m = places_[place_ + k];
            if (m && m->first.get() == shader_ && m->space == space_ && m->words == words_ && m->missing == missing_) return m;
        }
        return nullptr;
    }
    std::shared_ptr<StageMemo> Keep(std::shared_ptr<const shader::CompiledShader> first, std::shared_ptr<const shader::CompiledShader> last) {
        if (!ready_) return nullptr;
        if (places_.empty()) places_.resize(kPlaces);
        auto m = std::make_shared<StageMemo>();
        m->first = std::move(first);
        m->last = std::move(last);
        m->missing = missing_;
        m->space = space_;
        m->words = words_;
        return places_[place_ + (next_++ & (kWays - 1))] = std::move(m);
    }
private:
    bool ready_ = false;
    u32 place_ = 0, next_ = 0;
    u64 space_ = 0;
    const shader::CompiledShader* shader_ = nullptr;
    std::array<u32, shader::kVaryingWords> missing_{};
    std::vector<u32> words_;
    std::string why_;
    std::vector<std::shared_ptr<StageMemo>> places_;
};

void TextureTypes(Gpu& gpu, shader::StageInterface& iface, const shader::CompiledShader& sh, const u32* regs, const ConstantBufferBinding* cbufs, AddressSpace& as,
                  int sampler_via_header, ReadDescriptors& read) {
    read.of.clear();
    read.of.reserve(sh.textures.size());
    CloseReads close(as);
    for (const auto& [handle, use] : sh.textures) {
        TextureDescriptors desc;
        std::string why;
        const bool element = sh.array_handles.count(handle); // of an array: it may be none the program reads
        if (!ReadTextureDescriptors(regs, cbufs, sh.handle_exprs, close, handle, desc, why, sampler_via_header)) {
            iface.texture_absent.insert(handle);
            if (!element) gpu.TellOnce("a texture that a program names is read as zeros: " + why);
            continue;
        }
        read.of.emplace_back(handle, desc);
        std::array<u32, 17> key;
        std::copy(desc.tic, desc.tic + 8, key.begin());
        std::copy(desc.tsc, desc.tsc + 8, key.begin() + 8);
        key[16] = 1u << 31 | static_cast<u32>(use.dim) | u32{use.array} << 4 | u32{use.shadow} << 5 | u32{use.ms} << 6;
        if (gpu.texture_traits.empty()) gpu.texture_traits.resize(TextureTraits::kPlaces);
        TextureTraits& known = gpu.texture_traits[TextureTraits::Place(key)];
        const auto take = [&](const TextureTraits& t) {
            if (t.compare >= 0) iface.texture_compare[handle] = static_cast<u8>(t.compare);
            if (t.kind) iface.texture_kind[handle] = t.kind == 3 ? shader::AttrType::Sint : shader::AttrType::Uint;
            if (t.rect) iface.texture_rect.insert(handle);
            if (t.buffer >= 0) iface.texture_buffer[handle] = static_cast<u32>(t.buffer);
        };
        if (known.key == key && as.Find(known.address)) { take(known); continue; }
        const TextureHeader h = DecodeTic(desc.tic);
        const bool fits = TextureFitsUse(h, use), there = h.address && as.Find(h.address);
        if (!fits || !there) {
            iface.texture_absent.insert(handle);
            if (!element) gpu.TellOnce(!there ? "a texture that a program names is read as zeros: its header has " + (h.address ? "an unmapped address" : std::string("no address"))
                                              : "a texture that a program names is read as zeros: its header is of type " + std::to_string(static_cast<u32>(h.type)) + ", format " +
                                                std::to_string(h.components) + ", which the program's kind of sampling does not take");
            continue;
        }
        TextureTraits now;
        now.key = key;
        now.address = h.address;
        if (use.shadow) {
            const SamplerState sampler = DecodeTsc(desc.tsc);
            if (!sampler.depth_compare) now.compare = 8;
            else if (!IsDepthFormat(h.components)) now.compare = static_cast<i32>(sampler.compare_func & 7);
        }
        // what else the renderer cannot sample, such as a format that Vulkan has not
        shader::ir::TexBinding as_read = use;
        if (now.compare >= 0) as_read.shadow = false;
        if (const std::string e = gpu.renderer ? gpu.renderer->TextureProblem(desc.tic, as_read) : std::string(); !e.empty()) {
            iface.texture_absent.insert(handle);
            if (!element) gpu.TellOnce("a texture that a program names is read as zeros: " + e);
            continue;
        }
        now.kind = static_cast<u8>(SampledType(h));
        now.rect = h.type != TicType::D1Buffer && (!h.normalized_coords || DecodeTsc(desc.tsc).force_unnormalized);
        if (h.type == TicType::D1Buffer) now.buffer = static_cast<i32>(h.source[0] | h.source[1] << 3 | h.source[2] << 6 | h.source[3] << 9);
        take(now);
        known = now;
    }
    iface.image_shape = ImageShapes(sh, regs, cbufs, as); // storage images: formats and layouts
}

class Maxwell3D final : public Engine {
public:
    // Drivers count on what a new channel's registers hold: Mesa never says, for one, that a pixel program's constants
    // are group 4. Three sources: the list the Linux driver starts these chips with (start_values.inc); and, before
    // it, what deko3d (tested on the hardware) draws correctly without ever writing and what games were found to count
    // on, as the Lichii engine starts with (docs/stage2/RENDERER.md, "Start values"). Everything else is zero.
    // With `ampere`, the Switch 2's class (0xC797): the same methods but for programs by address, buffers by size, draws in
    // two methods, root tables and another macro processor (clc797.h).
    explicit Maxwell3D(bool ampere = false) : ampere_(ampere), plain_(ampere ? AmperePlain() : kPlain) {
        static constexpr struct { u32 method, count, stride, value; } kStart[] = {
#include "gpu/start_values.inc"
        };
        for (const auto& s : kStart) for (u32 k = 0; k < s.count; ++k) regs_[(s.method + k * s.stride) / 4] = shadow_[(s.method + k * s.stride) / 4] = s.value;
        const auto start = [this](u32 m, u32 v) { regs_[m / 4] = shadow_[m / 4] = v; };
        const auto each = [&](u32 m, u32 stride, u32 n, u32 v) { for (u32 k = 0; k < n; ++k) start(m + k * stride, v); };
        constexpr u32 one = 0x3F800000; // 1.0f
        each(0x0FBC, 4, 4, 0xFFFF);  // SET_SAMPLE_MASK_X*_Y*: every sample
        // rendering enabled, samples counted, sRGB targets written encoded, polygon edges are edges
        for (u32 m : {0x1558u, 0x1514u, 0x15B8u, 0x15E4u}) start(m, 1);
        // the rasteriser is on; each colour output has its own target; all components are written; the program chooses the layer
        start(0x037C, 1);
        start(0x0FAC, 1);
        each(0x1A00, 4, 8, 0x1111);
        start(0x15CC, 0x10000);
        // blending: add, one, zero
        for (u32 m : {0x1340u, 0x134Cu}) start(m, 1);
        for (u32 m : {0x1344u, 0x1350u}) start(m, 2);
        for (u32 m : {0x1348u, 0x1358u}) start(m, 1);
        for (u32 k = 0; k < 8; ++k) for (u32 w = 0; w < 6; ++w) start(0x1E04 + 32 * k + 4 * w, w % 3 == 1 ? 2 : 1);
        // stencil: keep, keep, keep, always, every bit; both faces have a state of their own
        for (u32 m : {0x1384u, 0x1598u}) { each(m, 4, 3, 1); start(m + 12, 0x207); }
        for (u32 m : {0x1398u, 0x139Cu, 0x0F58u, 0x0F5Cu}) start(m, 0xFFFFFFFF);
        start(0x1594, 1);
        start(0x130C, 0x207);        // SET_DEPTH_FUNC: always
        start(0x191C, 0x900);        // front faces clockwise, back faces culled (once culling is on)
        start(0x1920, 0x405);
        for (u32 m : {0x0DACu, 0x0DB0u}) start(m, 0x1B02); // polygons filled
        for (u32 m : {0x1518u, 0x13B0u, 0x13B4u}) start(m, one); // points and lines one pixel wide
        each(0x0C0C, 16, 16, one);   // SET_VIEWPORT_CLIP_MAX_Z (MIN_Z is 0)
        each(0x0A18, 32, 16, 0x6420); // SET_VIEWPORT_COORDINATE_SWIZZLE: x, y, z, w
        each(0x1160, 4, 32, 1u << 6); // SET_VERTEX_ATTRIBUTE SOURCE INACTIVE: constants
    }
    u32 Class() const override { return ampere_ ? 0xC797 : 0xB197; }

    Exec Write(u32 m, u32 v, Ctx& c) override {
        if (m >= 0x3800 && m < (ampere_ ? 0x4000u : 0x3C00u)) { // CALL_MME_MACRO(j) / CALL_MME_DATA(j)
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
        if (const Exec e = FlushDraw(c); e != Exec::Done) return e;
        return PutConstants(c);
    }

private:
    inline static const std::vector<Plain> kPlain = PlainMethods(0xB197);
    static const std::vector<Plain>& AmperePlain() { static const std::vector<Plain> p = PlainMethods(0xC797); return p; }
    const bool ampere_;
    const std::vector<Plain>& plain_;
    AmpereShared& Shared(Ctx& c) { if (!c.ch.ampere_shared) c.ch.ampere_shared = std::make_shared<AmpereShared>(); return *c.ch.ampere_shared; }
    std::deque<u32> fifo_; // the running macro's parameters
    std::shared_ptr<std::vector<u32>> roots_ = std::make_shared<std::vector<u32>>(8 * 64); // root tables: 8 of 256 bytes (constant buffers 24..31)
    u32 root_at_ = 0;          // the byte LOAD_ROOT_TABLE writes next
    bool roots_shared_ = false; // a draw may still read roots_
    // What the renderer reads from the Maxwell class's registers: the ends of the vertex and index buffers. Games do not set the index
    // buffer's size (Ocarina of Time: every index past the first byte was taken for 0, so nothing at all was drawn; Lichii does not
    // look at it either): it has no end here but its memory's.
    void EndsFromSizes() {
        const auto end = [this](u32 base, u32 size, u32 limit) {
            const u64 at = (u64{regs_[base / 4] & 0xFF} << 32) | regs_[base / 4 + 1], n = (u64{regs_[size / 4] & 0xFF} << 32) | regs_[size / 4 + 1], last = n ? at + n - 1 : at;
            regs_[limit / 4] = static_cast<u32>(last >> 32);
            regs_[limit / 4 + 1] = static_cast<u32>(last);
        };
        for (u32 k = 0; k < 32; ++k) end(0x1C04 + 16 * k, 0x0600 + 8 * k, 0x1F00 + 8 * k);
        regs_[0x17D0 / 4] = 0xFF;
        regs_[0x17D4 / 4] = 0xFFFFFFFF;
    }
    // One draw of `count` vertices or indices by SET_DRAW_CONTROL_A: TOPOLOGY 3:0, INSTANCE_ID 6:5 (first, subsequent,
    // unchanged), SPLIT_MODE 8:7, INSTANCE_ITERATE_ENABLE 9 (SET_DRAW_CONTROL_B instances), IGNORE_GLOBAL_BASE_VERTEX_INDEX 10,
    // IGNORE_GLOBAL_BASE_INSTANCE_INDEX 11.
    Exec DrawOnce(u32 first, u32 count, u32 index_size, Ctx& c) {
        const u32 v = regs_[0x260 / 4], which = Bits(v, 6, 5);
        if (Bits(v, 8, 7)) return c.Gap("a draw of split mode " + std::to_string(Bits(v, 8, 7)));
        if (which == 0) instance_ = 0;
        else if (which == 1) ++instance_;
        const u32 base_vertex = regs_[0x1434 / 4], base_instance = regs_[0x1438 / 4];
        const bool no_vertex = Bits(v, 10, 10) && base_vertex, no_instance = Bits(v, 11, 11) && base_instance;
        const auto draw = [&] {
            if (Bits(v, 9, 9)) {
                if (const Exec e = FlushDraw(c); e != Exec::Done) return e;
                const u32 n = regs_[0x264 / 4];
                return n ? Draw(Bits(v, 3, 0), first, count, c, index_size, nullptr, instance_, n) : Exec::Done;
            }
            return QueueDraw(Bits(v, 3, 0), first, count, c, index_size);
        };
        if (!no_vertex && !no_instance) return draw();
        if (const Exec e = FlushDraw(c); e != Exec::Done) return e;
        if (no_vertex) regs_[0x1434 / 4] = 0;
        if (no_instance) regs_[0x1438 / 4] = 0;
        Exec e = draw();
        if (e == Exec::Done) e = FlushDraw(c);
        regs_[0x1434 / 4] = base_vertex;
        regs_[0x1438 / 4] = base_instance;
        return e;
    }
    // The methods that only the Switch 2's class has. False: not one of them (or only recorded).
    bool AmpereMethod(u32 m, u32 v, Ctx& c, Exec& r) {
        AmpereShared& s = Shared(c);
        r = Exec::Done;
        switch (m) {
        case 0x114: s.graphics.PointCode(v); return true;
        case 0x118: if (!s.graphics.PutCode(v)) r = c.Gap("a macro past the instruction memory"); return true;
        case 0x11C: s.graphics.start_at = v; return true;
        case 0x120: if (!s.graphics.PutStart(v)) r = c.Gap("a macro number past 255"); return true;
        case 0x168: r = ReportExecute(v, c); return true;
        case 0x26C: r = DrawOnce(regs_[0x268 / 4], v, 1u << std::min(Bits(regs_[0x17D8 / 4], 1, 0), 2u), c); return true;
        case 0x274: r = DrawOnce(regs_[0x270 / 4], v, 0, c); return true;
        case 0x504: root_at_ = Bits(v, 2, 0) * 256 + Bits(v, 15, 8); return true;     // SET_ROOT_TABLE_SELECTOR
        case 0x508:                                                                     // LOAD_ROOT_TABLE
            if (root_at_ / 4 >= roots_->size()) { r = c.Gap("a root table word past the last table"); return true; }
            if ((*roots_)[root_at_ / 4] != v) {
                if (const Exec e = FlushDraw(c); e != Exec::Done) { r = e; return true; }
                if (roots_shared_) { roots_ = std::make_shared<std::vector<u32>>(*roots_); roots_shared_ = false; }
                (*roots_)[root_at_ / 4] = v;
            }
            root_at_ += 4;
            return true;
        case 0x268: case 0x270: case 0x7B0: case 0x1270: case 0x1274: return true;
        default: return TuringMmeDma(m, v, regs_, s, fifo_, c, r);
        }
    }
    // REPORT_SEMAPHORE_EXECUTE (0x168): the address and payload in 0x158..0x164. As SET_REPORT_SEMAPHORE_D, its fields elsewhere.
    Exec ReportExecute(u32 v, Ctx& c) {
        const u64 addr = (u64{regs_[0x164 / 4] & 0xFF} << 32) | regs_[0x160 / 4];
        const u32 op = Bits(v, 1, 0), report = Bits(v, 11, 7), size = Bits(v, 14, 13);
        if (op == 0 && Bits(v, 27, 27)) { // a payload of 64 bits
            if (Bits(v, 20, 20) || report) return c.Gap("a 64-bit report semaphore with a reduction or a report");
            if (std::string e = c.gpu.BeforeSignal(c.as); !e.empty()) return c.Gap(e);
            return semaphore::Release64(c.gpu, c.as, addr, u64{regs_[0x15C / 4]} << 32 | regs_[0x158 / 4], size == 0) ? Exec::Done : c.Gap("GPU channel error: report semaphore at unmapped GPU address " + Hex(addr));
        }
        if (size == 2 && (report || op)) return c.Gap("a report of two words");
        if (Bits(v, 17, 15)) return c.Gap("report " + std::to_string(report) + " of part " + std::to_string(Bits(v, 17, 15)));
        const std::array<u32, 3> kept = {regs_[0x1B00 / 4], regs_[0x1B04 / 4], regs_[0x1B08 / 4]};
        regs_[0x1B00 / 4] = regs_[0x164 / 4]; regs_[0x1B04 / 4] = regs_[0x160 / 4]; regs_[0x1B08 / 4] = regs_[0x158 / 4];
        const Exec e = ReportSemaphore(op | Bits(v, 20, 20) << 3 | Bits(v, 23, 21) << 9 | Bits(v, 25, 24) << 17 | report << 23 | (size ? 1u : 0u) << 28, c);
        regs_[0x1B00 / 4] = kept[0]; regs_[0x1B04 / 4] = kept[1]; regs_[0x1B08 / 4] = kept[2];
        return e;
    }
    std::bitset<0x4000 / 4> unnamed_; // told already

    // Instances of one draw arrive as draws of their own (BEGIN_INSTANCE_ID, usually from a macro's loop). A
    // draw of instance 0 is held back until something else happens; the same draw with the next instance number,
    // and no change of state between, joins it, and the renderer gets one draw with many instances.
    struct HeldDraw { u32 topology = 0, first = 0, count = 0, index_size = 0, instances = 0; } held_;
    bool OnlyDraws(u32 m) const { // methods that say what to draw, and change nothing the renderer reads
        return m == 0x1618 || m == 0x1614 || m == 0xD74 || m == 0xD78 || m == 0x17DC || m == 0x17E0 || m == 0x1214 || m == 0x1218 || (m >= 0x17E4 && m <= 0x17F8) || (ampere_ && m >= 0x260 && m <= 0x274);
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
        if (trying_) {
            trying_->draws.push_back({topology, first, count, index_size, instance, instances, regs_[0x1434 / 4], regs_[0x1438 / 4], regs_[0x1118 / 4]});
            trying_->other |= inline_indices != nullptr;
            return Exec::Done;
        }
        if (left_at_ && !counts_at_) {
            for (const u32 m : {0x1434u, 0x1118u, 0x1438u})
                if (u32& r = regs_[m / 4]; r == left_[m == 0x1438]) { u32 v = 0; if (c.as.Read(left_at_ + (m == 0x1438 ? 4 : 0), &v, 4)) r = v; }
            left_at_ = 0;
        }
        bool on;
        if (const Exec e = RenderEnabled(regs_, 0x1550, 0x1944, c, on); e != Exec::Done || !on) return e;
        if (regs_[0x1948 / 4] & 1) { // SET_PRIMITIVE_TOPOLOGY_CONTROL: the topology comes from SET_PRIMITIVE_TOPOLOGY
            u32 other;
            if (!SeparateTopology(regs_[0x1970 / 4] & 0xFFFF, topology, other)) return c.Gap("draw: SET_PRIMITIVE_TOPOLOGY " + Hex(regs_[0x1970 / 4]));
            topology = other;
        }
        if (ampere_) EndsFromSizes();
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
        d.indirect = counts_at_;
        d.ids_from_base = counts_at_ && ids_from_base_;
        const bool feedback = regs_[0x0744 / 4] & 1; // SET_STREAM_OUTPUT
        d.feedback_offset = feedback_offset_.data();
        d.regs = regs_.data();
        NeedShaderCache(c.gpu);
        // As in the renderer (`piece`): a part of the scene may be missing for a moment while its programs are compiled. (Whether one
        // writes to memory is not known before that: such a draw may come once too late.)
        const bool piece = c.gpu.shader_cache->background && c.gpu.renderer && !feedback && ((ampere_ && (regs_[0x114C / 4] & 1)) || u64{d.vertex_count} * std::max(d.instance_count, 1u) > 6);
        const bool scenery = (regs_[0x12CC / 4] & 1) && (regs_[0x121C / 4] & 0xF); // SET_DEPTH_TEST, SET_CT_SELECT TARGET_COUNT
        const auto program = [&](shader::SpirvStage stage, const std::vector<u8>& code, const shader::StageInterface& iface, u64 hash) {
            return piece ? c.gpu.shader_cache->GetOrLater(stage, code, iface, hash, !scenery) : c.gpu.shader_cache->Get(stage, code, iface, hash);
        };
        static const char* kSlot[6] = {"vertex A", "vertex", "tessellation init", "tessellation", "geometry", "pixel"};
        std::vector<u8> program_a; // vertex program A
        decltype(shader::CompiledShader::generic_outputs) written{}; // by the program before
        std::map<u32, u32> first_constants;
        auto d_stage = [&](u32 j) { return Bits(regs_[(0x2000 + j * 64) / 4], 0, 0) != 0 || (j == 4 && d.fills_rectangles); };
        // Task and mesh programs (the Switch 2's; which slot has which, and what the geometry program's header is for: docs/research/ENGINE_IDEAS.md)
        shader::StageInterface::Mesh mesh;
        if (ampere_ && (regs_[0x114C / 4] & 1)) { // SET_MESH_CONTROL
            if (!c.gpu.renderer || !c.gpu.renderer->HasMeshPrograms()) return c.Gap("draw: a mesh program (the graphics card has no mesh shaders)");
            if (d.indexed || feedback || d.first_vertex) return c.Gap("draw: a mesh program with indices, transform feedback or a first group");
            const u32 a = regs_[0x1150 / 4], i = regs_[0x1158 / 4], kind = Bits(a, 3, 0); // SET_MESH_SHADER_A, _B, SET_MESH_INIT_SHADER
            if (kind != 0 && kind != 1 && kind != 4) return c.Gap("draw: a mesh program that makes primitives of kind " + std::to_string(kind));
            d.mesh = true;
            d.topology = kind;
            mesh.vertices = Bits(a, 12, 4);
            mesh.primitives = Bits(a, 22, 13);
            mesh.corners = kind == 0 ? 1 : kind == 1 ? 2 : 3;
            if (d_stage(3)) mesh.payload_words = 32 * std::max(Bits(i, 20, 12), Bits(i, 30, 22));
            u32 words[20];
            shader::ShaderHeader h;
            if (d_stage(4)) {
                if (!c.as.Read(ProgramAt(4), words, sizeof words) || !shader::ParseShaderHeader(words, h).empty()) return c.Gap("draw: the geometry program's header beside a mesh program");
                mesh.of_primitive = shader::OutputMap(h);
            }
        }
        const bool own_control = !d.mesh && d_stage(3) && !d_stage(2); // tessellation with the levels of the registers
        d.fills_rectangles = !d.mesh && FillsRectangles(d, feedback, c);
        for (u32 j = 0; j < 6; ++j) {
            const bool ours = (j == 4 && d.fills_rectangles) || (j == 2 && own_control);
            const u32 sh = ours ? 1u | j << 4 : regs_[(0x2000 + j * 64) / 4]; // SET_PIPELINE_SHADER(j): ENABLE 0:0, TYPE 7:4
            if (!Bits(sh, 0, 0)) continue;
            const u32 type = Bits(sh, 7, 4);
            if ((j == 0) != (type == 0)) return c.Gap("GPU channel error: a program of type " + std::to_string(type) + " in pipeline slot " + std::to_string(j));
            if (type > 5) return c.Gap("GPU channel error: pipeline program type " + std::to_string(type));
            if (d.mesh && (j == 0 || j == 2)) return c.Gap("draw: a mesh program with a program in slot " + std::to_string(j));
            if (d.mesh && j == 4) continue; // (only its header counts)
            static const shader::SpirvStage kStage[6] = {shader::SpirvStage::Vertex, shader::SpirvStage::Vertex, shader::SpirvStage::TessControl,
                                                         shader::SpirvStage::TessEval, shader::SpirvStage::Geometry, shader::SpirvStage::Fragment};
            DrawStage& st = d.stages[j];
            st.enabled = true;
            st.stage = kStage[type];
            if (d.mesh && j < 5) st.stage = j == 1 && d_stage(3) ? shader::SpirvStage::Task : shader::SpirvStage::Mesh;
            st.program_address = ProgramAt(j);
            st.binding_group = Bits(regs_[(0x2010 + j * 64) / 4], 2, 0);   // SET_PIPELINE_BINDING(j)
            if (st.binding_group >= 5) return c.Gap("GPU channel error: binding group " + std::to_string(st.binding_group));
            st.cbufs = cbuf_bind_[st.binding_group];
            if (ampere_) { st.cbufs[shader::kRootTableSlot] = {true, 0, static_cast<u32>(roots_->size() * 4), roots_}; roots_shared_ = true; }
            std::vector<u8> made; // a program that is not one of the guest's as it is
            const std::vector<u8>* code = &made;
            u64 code_hash = 0;
            std::string why;
            std::map<u32, u32> constants;
            if (j == 4 && d.fills_rectangles) made = shader::FillRectangleProgram(written, FlatInputs(c.as), regs_[0x1684 / 4] & 1);
            else if (j == 2 && own_control) {
                std::array<u32, 6> levels;
                for (u32 k = 0; k < 6; ++k) levels[k] = regs_[0x324 / 4 + k]; // SET_TESSELLATION_LOD_*, _INTERIOR_*
                made = shader::PassControlProgram(written, std::clamp(regs_[0x0DCC / 4] & 0xFF, 1u, 32u), levels);
            } else if (const ProgramCode* p = ReadProgramCached(c.gpu.program_code, c.as, st.program_address, ampere_ ? shader::kAmpereHeader : shader::ShaderHeader::kSize, ampere_, st.cbufs.data(), why)) { code = &p->code; code_hash = p->hash; constants = p->constants; }
            else return c.Gap("draw: " + std::string(kSlot[j]) + " program at " + Hex(st.program_address) + ": " + why);
            if (j == 0) { // VERTEX_CULL_BEFORE_FETCH: compiled with the vertex program that follows it
                if (!d_stage(1)) return c.Gap("draw: vertex program A without a vertex program B");
                if (Bits(regs_[(0x2010 + 64) / 4], 2, 0) != st.binding_group) return c.Gap("draw: vertex programs A and B with different constant buffers");
                program_a = *code;
                first_constants = std::move(constants);
                st.enabled = false;
                continue;
            }
            shader::StageInterface iface;
            iface.ampere = ampere_ && !ours;
            iface.constants = std::move(constants);
            if (j == 1 && !program_a.empty()) {
                iface.first_program = static_cast<u32>(program_a.size());
                program_a.insert(program_a.end(), code->begin(), code->end());
                made = std::move(program_a);
                code = &made;
                code_hash = 0;
                iface.constants.merge(first_constants);
            }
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
                if (type == 5 && k < (ct & 0xF) && AlphaOnly(regs_[(0x0810 + rt * 64) / 4] & 0xFF)) iface.alpha_to_red |= 1u << k;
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
            if (st.stage == shader::SpirvStage::Fragment && (regs_[0x0F40 / 4] & 1)) { // SET_CONSTANT_COLOR_RENDERING, _RED .. _ALPHA
                iface.constant_color = true;
                iface.constant_targets = std::min(ct & 0xF, 8u);
                for (u32 k = 0; k < 4; ++k) iface.constant_rgba[k] = regs_[0x0F44 / 4 + k];
            }
            if (st.stage == shader::SpirvStage::Fragment) iface.dual_source = DualSource();
            if (st.stage == shader::SpirvStage::Fragment) iface.flat_colors = regs_[0x12D4 / 4] == 1 || regs_[0x12D4 / 4] == 0x1D00; // SET_SHADE_MODE
            if (st.stage == shader::SpirvStage::Fragment) iface.color_saturate = regs_[0x13A8 / 4] & 0x33333333; // SET_PS_SATURATE
            // draws of points: the last program before rasterisation must write PointSize (Vulkan). From
            // the program when SET_ATTRIBUTE_POINT_SIZE (0x1910) is enabled, else SET_POINT_SIZE (0x1518)
            // (open-gpu-doc names; deko3d leaves the attribute on and sets the size register, so the
            // register decides unless the program writes a size)
            if (d.mesh && j < 5) {
                iface.mesh = mesh;
                const bool task = st.stage == shader::SpirvStage::Task;
                iface.mesh.threads = task ? Bits(regs_[0x1158 / 4], 5, 0) : Bits(regs_[0x1154 / 4], 25, 20);
                iface.mesh.shared_bytes = task ? 0 : 128 * Bits(regs_[0x1154 / 4], 16, 8);
                if (task) iface.mesh.vertices = iface.mesh.primitives = 0, iface.mesh.of_primitive.clear();
            }
            if (d.mesh && j == 5)
                for (u32 at : mesh.of_primitive) if (shader::Varying(at)) iface.per_primitive[(at - 0x80) / 128] |= 1u << (at - 0x80) / 4 % 32;
            const u32 last_vtg = d.mesh ? (d_stage(3) ? 3u : 1u) : d_stage(4) ? 4u : d_stage(3) ? 3u : 1u;
            const bool points = d.mesh ? d.topology == 0 : j == 4 && !PassesThrough(*code) ? ReadOutputTopology(*code) == 1 : j == 3 ? Bits(regs_[0x320 / 4], 9, 8) == 0 : d.topology == 0;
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
                if (!(regs_[0x0D7C / 4] & 1) && (regs_[0x192C / 4] & 1) && c.gpu.renderer && c.gpu.renderer->HalvesDepth()) iface.position_swizzle |= kHalveDepth;
                if (!(regs_[0x192C / 4] & 1)) { // SET_VIEWPORT_SCALE_OFFSET
                    const WindowSize size = SizeOfWindow(regs_.data());
                    iface.window_width = static_cast<u16>(size.width);
                    iface.window_height = static_cast<u16>(size.height);
                }
                // SET_VIEWPORT_CLIP_CONTROL: no clipping in z, and the depth clamped (PIXEL_MIN_Z 3, PIXEL_MAX_Z 4) at one plane only
                const u32 clip = regs_[0x193C / 4], z_clip = Bits(clip, 13, 11);
                if (z_clip != 3 && z_clip != 5 && Bits(clip, 3, 3) != Bits(clip, 4, 4))
                    iface.clip_z = Bits(clip, 3, 3) ? shader::StageInterface::kClipFar : (regs_[0x0D7C / 4] & 1) || iface.window_width ? shader::StageInterface::kClipNear : shader::StageInterface::kClipNearW;
                if (points) {
                    const float ps = std::bit_cast<float>(regs_[0x1518 / 4]);
                    if (!(ps > 0.0f) || ps > 2048.0f) return c.Gap("draw: point size (SET_POINT_SIZE) " + Hex(regs_[0x1518 / 4]));
                    iface.point_size = ps;
                    iface.point_size_program = regs_[0x1910 / 4] & 1;
                }
            }
            iface.y_negate = regs_[0x13AC / 4] & 1; // SET_WINDOW_ORIGIN MODE LOWER_LEFT: what a program reads as the Y direction
            if (st.stage == shader::SpirvStage::Fragment && !(regs_[0x0FAC / 4] & 1) && (ct & 0xF) > 1) iface.color_broadcast = static_cast<u8>(std::min(ct & 0xF, 8u)); // SET_CT_MRT_ENABLE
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
                if (PassesThrough(*code)) // it lets its primitive through: a bit for each of the 256 words of attributes, set for one that does not go on
                    for (u32 k = 0; k < iface.passed.size(); ++k) iface.passed[k] = written[k] & ~regs_[0x1240 / 4 + 1 + k];
            }
            const auto counts_known = [&] { // (a program that needs a draw's first vertex or instance takes them from the card)
                if (!d.indirect || j != 1 || iface.indirect || !st.shader || !st.shader->Ok()) return false;
                const auto reads = [&](u32 word) { return word != ~0u && st.shader->cbufs_used >> (word >> 16) & 1 && st.shader->cbuf_bytes[word >> 16] > (word & 0xFFFF); };
                if (!st.shader->reads_vertex_id && !st.shader->reads_instance_id && !reads(WordOf(st, base_vertex_at_)) && !reads(WordOf(st, base_instance_at_))) return false;
                iface.indirect = true;
                iface.ids_keep_base = d.ids_from_base || (!d.indexed && (regs_[0x164C / 4] & 0x1000));
                iface.base_vertex_word = WordOf(st, base_vertex_at_);
                iface.base_instance_word = WordOf(st, base_instance_at_);
                return true;
            };
            if (!(st.shader = program(st.stage, *code, iface, code_hash))) return Exec::Done; // (this piece is missing for a moment)
            if (counts_known() && !(st.shader = program(st.stage, *code, iface, code_hash))) return Exec::Done;
            if (!st.shader->Ok()) return c.Gap("draw: " + std::string(kSlot[j]) + " program at " + Hex(st.program_address) + ": " + st.shader->error);
            // textures with integer formats are sampled with integer types: compiled again with their handles
            // (a texture that cannot be read is left to the renderer, which names the reason)
            const auto read = st.shader->generic_inputs;
            if (j > 1) for (u32 k = 0; k < read.size(); ++k) iface.missing_inputs[k] = read[k] & ~written[k];
            const bool remember = memos_.Read(*st.shader, regs_.data(), st.cbufs.data(), c.as, -1, iface.missing_inputs);
            if (const auto known = memos_.Find()) {
                st.shader = known->last;
                st.textures.memo = known;
                written = st.shader->generic_outputs;
                continue;
            }
            const auto plain = st.shader;
            TextureTypes(c.gpu, iface, *st.shader, regs_.data(), st.cbufs.data(), c.as, -1, st.textures);
            if (iface.missing_inputs != decltype(iface.missing_inputs){} || !iface.texture_kind.empty() || !iface.texture_buffer.empty() || !iface.texture_rect.empty() || !iface.texture_absent.empty() || !iface.texture_compare.empty() || !iface.image_shape.empty()) {
                if (!(st.shader = program(st.stage, *code, iface, code_hash))) return Exec::Done;
                if (!st.shader->Ok()) return c.Gap("draw: " + std::string(kSlot[j]) + " program at " + Hex(st.program_address) + ": " + st.shader->error);
            }
            if (remember) st.textures.memo = memos_.Keep(plain, st.shader);
            written = st.shader->generic_outputs;
        }
        if (!d.stages[1].enabled) return c.Gap("draw without a vertex program");
        if (!c.gpu.renderer) {
            std::string programs;
            for (u32 j = 0; j < 6; ++j) if (d.stages[j].enabled) programs += std::string(programs.empty() ? "" : ", ") + kSlot[j] + " " + Hex(d.stages[j].program_address);
            return c.Gap("draw: shaders compiled (" + programs + "), but no renderer is attached yet (GPU step E)");
        }
        std::string e = c.gpu.renderer->Draw(d, c.as);
        if (d.indirect && e == Renderer::kNotIndirect) { counts_refused_ = true; c.gpu.renderer->notices.clear(); return Exec::Done; }
        if (e = Told(c.gpu, std::move(e)); !e.empty()) return c.Gap("draw: " + e);
        return Exec::Done;
    }

    // ---- draws whose counts only the graphics card knows ----
    // A game's own programs on the card choose what is drawn, and how often: they write a draw's counts to memory, and the game has the
    // rest of the macro's parameters read from there. To read them here, the processor would wait for all of the card's work (in Final Fantasy
    // Resonance once or more in each picture, 2.6 ms each time). What the macro does with them is found out instead, on a copy of this engine:
    // it is run with numbers that are recognised, twice. When nothing but one draw comes of it, with each number in its place, the card
    // takes the draw's counts from where they are.
    struct Tried {
        struct One { u32 topology, first, count, index_size, instance, instances, base_vertex, base_instance, id_base; };
        std::vector<One> draws;
        std::vector<std::pair<u64, u32>> constants; // written to: address, value
        bool other = false;                         // something else that has an effect
    };
    Tried* trying_ = nullptr;
    u64 counts_at_ = 0, base_vertex_at_ = 0, base_instance_at_ = 0; // of the draw under way; where the macro writes the first ones to constants
    u64 left_at_ = 0; // where the values of registers that still have one of these marks are: the first vertex, then the first instance
    u32 left_[2] = {};
    bool counts_refused_ = false, ids_from_base_ = false;
    StageMemos memos_;
    // An address as a word of one of a stage's constant buffers; ~0: it is in none of them.
    static u32 WordOf(const DrawStage& st, u64 address) {
        if (address) for (u32 k = 0; k < st.cbufs.size(); ++k) if (const ConstantBufferBinding& b = st.cbufs[k]; b.valid && address >= b.address && address - b.address < std::min(b.size, 0x10000u)) return k << 16 | static_cast<u32>(address - b.address);
        return ~0u;
    }
    bool TakeInline(u64 address, u32 words, Ctx& c, Exec& r) override { return PutConstants(c) == Exec::Done && i2m_.Take(address, words, regs_, c, r); }
    bool TakeFromCard(u32 m, u64 address, u32 words, Ctx& c, Exec& r) override {
        const u32 j = (m - 0x3800) / 8;
        if (ampere_ || !(m & 4) || !pending_ || pending_macro_ != j || (words != 4 && words != 5) || (address & 3) || !c.gpu.renderer) return false;
        if (PutConstants(c) != Exec::Done) { r = Exec::Stop; return true; }
        const u32 n = words;
        const auto no = [&](const std::string& why) { ++c.gpu.renderer->counts_read; c.gpu.TellOnce("a draw's counts, which a program of the graphics card makes, are read by the processor, which waits for them: " + why); return false; };
        const std::array<std::array<u32, 5>, 2> marks = {{{0x3FF, 1, 0x3A52A5, 0x51B31B3, 0x611D11D}, {0x5FD, 2, 0x4C74C7, 0x5239239, 0x6157157}}};
        const auto given = [&](u32 turn) { std::vector<u32> p = params_; p.insert(p.end(), marks[turn].begin(), marks[turn].begin() + n); return p; };
        std::array<Tried, 2> tried;
        std::array<std::unique_ptr<Maxwell3D>, 2> after;
        for (u32 turn = 0; turn < 2; ++turn) {
            after[turn] = std::make_unique<Maxwell3D>(*this);
            Maxwell3D& e = *after[turn];
            e.held_.instances = 0;
            e.trying_ = &tried[turn];
            e.params_ = given(turn);
            Ctx aside{c.gpu, c.ch, c.as, {}};
            if (e.FlushMacro(aside) != Exec::Done || e.FlushDraw(aside) != Exec::Done || !aside.stop.empty()) return no("the macro stops: " + aside.stop);
            const Tried& t = tried[turn];
            const u32 first_instance = marks[turn][n - 1], base_vertex = n == 5 ? marks[turn][3] : 0;
            if (t.other || t.draws.size() != 1) return no(t.other ? "the macro does something else too" : std::to_string(t.draws.size()) + " draws");
            const Tried::One& one = t.draws[0];
            if (one.count != marks[turn][0] || one.instances != marks[turn][1] || one.first != marks[turn][2] || one.instance || (one.index_size != 0) != (n == 5) || one.base_vertex != base_vertex ||
                one.base_instance != first_instance || one.topology != tried[0].draws[0].topology || one.index_size != tried[0].draws[0].index_size) return no("the draw is another one");
        }
        for (u32 k = 0; k < regs_.size(); ++k) // what stays behind may depend on the counts only where the next draw says it anew
            if (after[0]->regs_[k] != after[1]->regs_[k] && !OnlyDraws(k * 4) && k != 0x1434 / 4 && k != 0x1438 / 4 && k != 0x1118 / 4 && plain_[k] != Plain::Acts) return no("register " + Hex(k * 4) + " keeps one of them");
        const u32 kFirst = n == 5 ? 3 : 2; // of the marks: a draw's base vertex, or its first one
        const u32 id0 = tried[0].draws[0].id_base, id1 = tried[1].draws[0].id_base;
        const bool ids_from_base = id0 == marks[0][kFirst] && id1 == marks[1][kFirst];
        if (!ids_from_base && id0 != id1) return no("its vertex ids start elsewhere");
        if (ids_from_base && n == 4 && (regs_[0x164C / 4] & 0x1000)) return no("its vertex ids have the first vertex twice");
        u64 vertex_at = 0, instance_at = 0;
        if (tried[0].constants.size() != tried[1].constants.size()) return no("other constants");
        for (size_t k = 0; k < tried[0].constants.size(); ++k) {
            const auto [at, a] = tried[0].constants[k];
            const auto [at2, b] = tried[1].constants[k];
            if (at != at2) return no("constants elsewhere");
            if (a == b) continue;
            if (a == marks[0][kFirst] && b == marks[1][kFirst] && !vertex_at) vertex_at = at;
            else if (a == marks[0][n - 1] && b == marks[1][n - 1] && !instance_at) instance_at = at;
            else return no("a constant is made of them");
        }
        after = {};
        if (const Exec e = FlushDraw(c); e != Exec::Done) { r = e; return true; }
        const std::vector<u32> fixed = params_;
        params_ = given(0);
        counts_at_ = address;
        base_vertex_at_ = vertex_at;
        base_instance_at_ = instance_at;
        ids_from_base_ = ids_from_base;
        counts_refused_ = false;
        r = FlushMacro(c);
        if (r == Exec::Done) r = FlushDraw(c);
        counts_at_ = base_vertex_at_ = base_instance_at_ = 0;
        if (r == Exec::Done && counts_refused_) { // the renderer needs them: once more, as they are
            pending_ = true;
            pending_macro_ = j;
            params_ = fixed;
            return no(std::string("the renderer needs them: ") + c.gpu.renderer->why_counts);
        }
        // What the macro leaves in the registers for the first ones: read when a later draw is made with it after all.
        left_at_ = 0;
        const u32 left[2] = {marks[0][kFirst], marks[0][n - 1]};
        if (regs_[0x1434 / 4] == left[0] || regs_[0x1118 / 4] == left[0] || regs_[0x1438 / 4] == left[1]) { left_at_ = address + 4 * kFirst; left_[0] = left[0]; left_[1] = left[1]; }
        ++c.gpu.renderer->counts_on_card;
        return true;
    }
    // Pipeline stage j's program: SET_PROGRAM_REGION_A/B + SET_PIPELINE_PROGRAM(j), or SET_PIPELINE_PROGRAM_ADDRESS_A/B(j).
    u64 ProgramAt(u32 j) const {
        if (ampere_) return (u64{regs_[(0x2014 + j * 64) / 4] & 0xFF} << 32) | regs_[(0x2018 + j * 64) / 4];
        return ((u64{regs_[0x1608 / 4] & 0xFF} << 32) | regs_[0x160C / 4]) + regs_[(0x2004 + j * 64) / 4];
    }
    // Whether NEXUS's own geometry program carries out SET_FILL_VIA_TRIANGLE_MODE_FILL_BBOX: filled triangles whose
    // programs do nothing that it would lose.
    bool FillsRectangles(const DrawCall& d, bool feedback, Ctx& c) const {
        if ((regs_[0x113C / 4] & 3) != 2 || feedback || (regs_[0x2000 / 4 + 4 * 16] & 1) || !c.gpu.renderer || !c.gpu.renderer->HasGeometryPrograms()) return false;
        for (u32 m : {0x0DACu, 0x0DB0u}) if (regs_[m / 4] != 0x1B02 && regs_[m / 4]) return false; // SET_FRONT_, SET_BACK_POLYGON_MODE
        const bool tess = regs_[0x2000 / 4 + 3 * 16] & 1;
        u32 words[20];
        shader::ShaderHeader h;
        if (!c.as.Read(ProgramAt(tess ? 3 : 1), words, sizeof words) || !shader::ParseShaderHeader(words, h).empty()) return false;
        if ((h.output_system_b & 2 && regs_[0x15CC / 4] >> 16 & 1) || h.output_system_b & 4 || h.output_system_c & regs_[0x1510 / 4] & 0xFF) return false; // layer, viewport, clip distances
        return tess ? Bits(regs_[0x320 / 4], 9, 8) >= 2 : d.topology >= 4 && d.topology <= 6;
    }
    // The pixel program's inputs that are not interpolated, a bit for each component.
    decltype(shader::CompiledShader::generic_inputs) FlatInputs(AddressSpace& as) const {
        decltype(shader::CompiledShader::generic_inputs) flat{};
        u32 words[20];
        shader::ShaderHeader h;
        if (!(regs_[(0x2000 + 5 * 64) / 4] & 1) || !as.Read(ProgramAt(5), words, sizeof words) || !shader::ParseShaderHeader(words, h).empty()) return flat;
        for (u32 k = 0; k < 4 * shader::kVaryingSlots; ++k)
            if (h.pixel_input_mode[k / 4][k % 4] == shader::PixelImap::Constant) flat[k / 32] |= 1u << (k % 32);
        return flat;
    }
    // SET_PRIMITIVE_TOPOLOGY's numbers (clb197.h) as BEGIN's; 0, never set, leaves BEGIN's.
    static bool SeparateTopology(u32 v, u32 begin, u32& out) {
        static constexpr u8 kPlainList[6] = {0, 0, 1, 3, 4, 5};              // POINTLIST, LINELIST, LINESTRIP, TRIANGLELIST, TRIANGLESTRIP
        if (v == 0) { out = begin; return true; }
        if (v <= 5) { out = kPlainList[v]; return true; }
        if (v >= 0xA && v <= 0xE) { out = v; return true; }                  // with adjacency, patches
        switch (v) { // LEGACY_*
        case 0x1001: out = 0; return true;
        case 0x1002: case 0x100F: out = 1; return true;
        case 0x1010: case 0x1011: out = 3; return true;
        case 0x1003: case 0x1012: out = 4; return true;
        case 0x1013: case 0x1014: out = 5; return true;
        case 0x1015: case 0x1016: case 0x1017: out = 6; return true;
        default: return false;
        }
    }
    // A texture drawn as a rectangle without the guest's programs (0x1080..0x10AC, which clb197.h leaves out: what the
    // registers hold is taken from the Lichii engine; the effect is OpenGL's GL_NV_draw_texture). X0, Y0, WIDTH, HEIGHT
    // of the rectangle in 1/4096 pixels; texels for each pixel in x and y, 32.32; sampler and texture header; the first
    // texel's X, Y in 1/4096. Writing the last draws. Blending, the write mask and the scissor apply; depth and stencil
    // tests and culling are left out.
    Exec DrawTexture(Ctx& c) {
        bool on;
        if (const Exec e = RenderEnabled(regs_, 0x1550, 0x1944, c, on); e != Exec::Done || !on) return e;
        if (!c.gpu.renderer) return c.Gap("DRAW_TEXTURE: no renderer is attached yet (GPU step E)");
        const auto fixed = [&](u32 m) { return static_cast<double>(static_cast<i32>(regs_[m / 4])) / 4096.0; };
        const auto step = [&](u32 m) { return static_cast<double>(static_cast<i64>(u64{regs_[m / 4 + 1]} << 32 | regs_[m / 4])) / 4294967296.0; };
        const double x0 = fixed(0x1080), w = fixed(0x1088), h = fixed(0x108C);
        const WindowRows rows(regs_.data());
        const double y0 = rows.lower_left ? rows.height - fixed(0x1084) : fixed(0x1084); // the picture's row
        const u32 texture = regs_[0x10A4 / 4], sampler = regs_[0x10A0 / 4];
        u32 tic[8];
        const u64 pool = (u64{regs_[0x1574 / 4] & 0xFF} << 32) | regs_[0x1578 / 4];
        if (texture > (regs_[0x157C / 4] & 0x3FFFFF) || !c.as.Read(pool + u64{texture} * 32, tic, 32)) return c.Gap("GPU channel error: DRAW_TEXTURE with texture header " + std::to_string(texture));
        const TextureHeader header = DecodeTic(tic);
        const double tw = header.normalized_coords ? header.width : 1.0, th = header.normalized_coords ? header.height : 1.0;
        const double u0 = fixed(0x10A8), v0 = fixed(0x10AC), u1 = u0 + step(0x1090) * w, v1 = v0 + step(0x1098) * h;
        const WindowSize window = SizeOfWindow(regs_.data());
        const float ww = static_cast<float>(window.width), wh = static_cast<float>(window.height);
        auto corners = std::make_shared<std::vector<u32>>(); // of a triangle strip: position, then coordinates
        for (u32 k = 0; k < 4; ++k) {
            const double x = k & 1 ? x0 + w : x0, y = k & 2 ? y0 + h : y0, row = rows.lower_left ? rows.height - y : y;
            for (double v : {x / ww * 2 - 1, row / wh * 2 - 1, 0.0, 1.0, (k & 1 ? u1 : u0) / tw, (k & 2 ? v1 : v0) / th, 0.0, 1.0}) corners->push_back(std::bit_cast<u32>(static_cast<float>(v)));
        }
        std::vector<u32> regs(regs_.begin(), regs_.end()); // the state as it is, but for the parts that the rectangle replaces
        const auto set = [&](u32 m, u32 v) { regs[m / 4] = v; };
        const auto setf = [&](u32 m, float v) { regs[m / 4] = std::bit_cast<u32>(v); };
        set(0x192C, 1); set(0x193C, 0); set(0x0D7C, 1); set(0x0A18, 0x6420);
        setf(0x0A00, ww / 2); setf(0x0A04, wh / 2); setf(0x0A08, 1); setf(0x0A0C, ww / 2); setf(0x0A10, wh / 2); setf(0x0A14, 0);
        for (u32 m : {0x12CCu, 0x1380u, 0x1918u, 0x0744u, 0x12ECu, 0x1510u, 0x1148u, 0x19BCu, 0x0DC0u, 0x0DC4u, 0x0DC8u}) set(m, 0); // depth and stencil test, culling, feedback, alpha test, clip planes, conservative raster, depth bounds, polygon offset
        set(0x037C, 1); set(0x0DAC, 0x1B02); set(0x0DB0, 0x1B02);
        for (u32 k = 0; k < 16; ++k) set(0x1C00 + 16 * k, 0);
        for (u32 k = 0; k < 32; ++k) set(0x1160 + 4 * k, 1u << 6);
        set(0x2608, 2);
        auto handle = std::make_shared<std::vector<u32>>(std::initializer_list<u32>{0, 0, 0, (texture & 0xFFFFF) | sampler << 20});
        DrawCall d;
        d.topology = 5;
        d.vertex_count = 4;
        d.instance_count = 1;
        d.regs = regs.data();
        NeedShaderCache(c.gpu);
        const auto program = [&](u32 j, shader::SpirvStage stage, const u32* words, size_t bytes, shader::StageInterface iface, u32 slot, std::shared_ptr<const std::vector<u32>> data) {
            DrawStage& st = d.stages[j];
            st.enabled = true;
            st.stage = stage;
            st.binding_group = j == 5 ? 4 : 0;
            st.cbufs[slot] = {true, 0, static_cast<u32>(data->size() * 4), data};
            iface.cbuf_binding_base = j * 18;
            iface.texture_binding_base = 6 * 18 + j * kStageTextures;
            iface.global_table_binding = 6 * 18 + 6 * kStageTextures + j;
            iface.image_binding = 6 * 18 + 6 * kStageTextures + 6 + j;
            const std::vector<u8> guest(reinterpret_cast<const u8*>(words), reinterpret_cast<const u8*>(words) + bytes);
            st.shader = c.gpu.shader_cache->Get(stage, guest, iface);
            if (!st.shader->Ok()) return false;
            TextureTypes(c.gpu, iface, *st.shader, regs.data(), st.cbufs.data(), c.as, -1, st.textures);
            if (!iface.texture_kind.empty() || !iface.texture_buffer.empty() || !iface.texture_rect.empty() || !iface.texture_absent.empty() || !iface.texture_compare.empty()) st.shader = c.gpu.shader_cache->Get(stage, guest, iface);
            return st.shader->Ok();
        };
        shader::StageInterface vertex, pixel;
        vertex.ignore_layer = true;
        const u32 ct = regs_[0x121C / 4];
        static const shader::AttrType kKind[3] = {shader::AttrType::Float, shader::AttrType::Sint, shader::AttrType::Uint};
        for (u32 k = 0; k < 8; ++k) pixel.color_output[k] = kKind[static_cast<int>(ColorFormat(regs_[(0x0810 + (ct >> (4 + 3 * k) & 7) * 64) / 4] & 0xFF).kind)];
        if ((ct & 0xF) > 1) pixel.color_broadcast = static_cast<u8>(std::min(ct & 0xF, 8u));
        if (!program(1, shader::SpirvStage::Vertex, kRectVertex, sizeof kRectVertex, vertex, 1, corners) || !program(5, shader::SpirvStage::Fragment, kRectPixel, sizeof kRectPixel, pixel, 2, handle))
            return c.Gap("DRAW_TEXTURE: " + (d.stages[5].shader ? d.stages[5].shader : d.stages[1].shader)->error);
        if (std::string e = Told(c.gpu, c.gpu.renderer->Draw(d, c.as)); !e.empty()) return c.Gap("DRAW_TEXTURE: " + e);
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
    static bool PassesThrough(const std::vector<u8>& guest) { return guest.size() >= shader::ShaderHeader::kSize && guest[3] & 1; } // (ShaderHeader::passes_through)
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
        if (ampere_) {
            AmpereShared& s = Shared(c);
            fifo_.assign(params.begin(), params.end());
            const std::function<Exec(u32, u32)> send = [&](u32 m, u32 v) { return m >= 0x3800 ? c.Gap("a macro sent a macro call method " + Hex(m)) : Method(m, v, c); };
            const std::function<u32(u32)> read = [&](u32 m) { return shadow_[m / 4]; };
            TuringMme::Machine x{fifo_, s.data, send, read};
            Exec stopped;
            const std::string why = s.graphics.Run(pending_macro_, x, stopped);
            fifo_.clear();
            if (stopped == Exec::Blocked) return c.Gap("a method sent by macro " + std::to_string(pending_macro_) + " waits (semaphore or syncpoint)");
            return stopped != Exec::Done ? stopped : why.empty() ? Exec::Done : c.Gap("3D macro " + std::to_string(pending_macro_) + " (from instruction " + std::to_string(s.graphics.start[pending_macro_ & 0xFF]) + ") " + why);
        }
        return mme_.Run(pending_macro_, params, [&](u32 m, u32 v) {
            if (m >= 0x3800) return c.Gap("a macro sent a macro call method " + Hex(m));
            return Method(m, v, c);
        }, [&](u32 m) { return shadow_[m / 4]; }, c);
    }

    // The words that LOAD_CONSTANT_BUFFER brought, all at once when something else comes. Programs of pictures before this one may still use that
    // memory: then the card writes it, in its turn.
    Exec PutConstants(Ctx& c) {
        if (loaded_.empty()) return Exec::Done;
        const std::vector<u32> words = std::exchange(loaded_, {});
        RectCopy r;
        r.dst.address = loaded_at_;
        r.row_bytes = static_cast<u32>(words.size() * 4);
        r.dst.pitch_bytes = r.row_bytes;
        r.rows = 1;
        r.data = reinterpret_cast<const u8*>(words.data());
        std::string why;
        if (c.gpu.renderer && c.gpu.renderer->CopyRect(r, c.as, why)) return Exec::Done;
        if (!why.empty()) return c.Gap("LOAD_CONSTANT_BUFFER: " + why);
        if (!c.as.Write(loaded_at_, words.data(), words.size() * 4)) return c.Gap("GPU channel error: constant buffer at unmapped GPU address " + Hex(loaded_at_));
        return Exec::Done;
    }
    std::vector<u32> loaded_; // of LOAD_CONSTANT_BUFFER, not written yet
    u64 loaded_at_ = 0;

    Exec Method(u32 m, u32 v, Ctx& c) {
        if (m / 4 >= regs_.size()) return c.Gap("GPU channel error: 3D method " + Hex(m));
        if (!loaded_.empty() && !(m >= 0x2390 && m < 0x23D0)) if (const Exec e = PutConstants(c); e != Exec::Done) return e;
        // The macro shadow RAM (SET_MME_SHADOW_RAM_CONTROL, from the mode names and deko3d's use of them): a
        // copy of what was written, which macros read. METHOD_TRACK and METHOD_TRACK_WITH_FILTER keep it up
        // to date (what the filter leaves out is not documented: nothing is left out here), PASSTHROUGH
        // writes the register and not the copy, REPLAY writes the copy's value to the register whatever data
        // is sent (deko3d ends a clear so, to put back what it changed in passthrough).
        if (m < 0x114 || m > 0x124) {
            if (shadow_mode_ <= 1) shadow_[m / 4] = v;
            else if (shadow_mode_ == 3) v = shadow_[m / 4];
        }
        if (held_.instances && !OnlyDraws(m) && !(regs_[m / 4] == v && plain_[m / 4] == Plain::State))
            if (const Exec e = FlushDraw(c); e != Exec::Done) return e;
        regs_[m / 4] = v;
        if (trying_ && !OnlyDraws(m)) { // (TakeFromCard: nothing outside of this copy may change)
            if (m >= 0x2390 && m < 0x23D0) {
                trying_->constants.push_back({((u64{regs_[0x2384 / 4] & 0xFF} << 32) | regs_[0x2388 / 4]) + cb_offset_, v});
                cb_offset_ += 4;
                regs_[0x238C / 4] = cb_offset_;
                return Exec::Done;
            }
            trying_->other |= m == 0x124 || (m >= 0x114 && m <= 0x120) || (plain_[m / 4] == Plain::Acts && m != 0x238C && m != 0x1434 && m != 0x1438);
            if (m != 0x238C) return Exec::Done;
        }
        if (ampere_) if (Exec r; AmpereMethod(m, v, c, r)) return r;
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
            if (std::string e = c.gpu.BeforeSignal(c.as); !e.empty()) return c.Gap(e);
            c.gpu.Increment(c.as, id);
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
            if (ampere_ && Bits(regs_[0x1618 / 4], 31, 31)) { // INSTANCE_ITERATE_ENABLE: SET_INSTANCE_COUNT instances
                const u32 n = regs_[0x220 / 4];
                if (const Exec e = FlushDraw(c); e != Exec::Done || !n) return e;
                for (const Range& r : ranges_) if (const Exec e = Draw(topology_, r.first, r.count, c, r.index_size, nullptr, instance_, n); e != Exec::Done) return e;
                return Exec::Done;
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
        case 0x10AC: return DrawTexture(c);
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
            if (!loaded_.empty() && loaded_at_ + loaded_.size() * 4 != addr + cb_offset_) if (const Exec e = PutConstants(c); e != Exec::Done) return e;
            if (loaded_.empty()) loaded_at_ = addr + cb_offset_;
            loaded_.push_back(v);
            cb_offset_ += 4;
            regs_[0x238C / 4] = cb_offset_;
            return Exec::Done;
        }
        if (i2m_.Handles(m)) return i2m_.Write(m, v, regs_, c);
        if (m >= 0x24B0 && m < 0x2800) return Exec::Done; // (bind groups past the five there are: the Switch 2's set-up clears them)
        if (plain_[m / 4] == Plain::Unnamed && v && !(m >= 0x1080 && m < 0x10B0) && !unnamed_[m / 4]) { // (DrawTexture reads those)
            unnamed_[m / 4] = true;
            if (c.gpu.on_unknown) c.gpu.on_unknown("3D method " + Hex(m) + ", which the class header does not name, written with " + Hex(v) + ": kept, its effect is not known");
        }
        if (plain_[m / 4] != Plain::Acts) return Exec::Done; // (a register the header does not name: recorded)
        const char* name = MethodNameOf(Class(), m);
        return c.Gap(std::string("3D method ") + name + " (" + Hex(m) + "): drawing and the other 3D operations need the renderer");
    }

    // SET_FALCON04 (deko3d's FirmwareCall[4]): the graphics firmware writes the hardware register `address`
    // with the value and mask in SET_MME_SHADOW_SCRATCH(1) and (2), and sets SET_MME_SHADOW_SCRATCH(0) to 1
    // when it is done (deko3d's WriteHardwareReg macro waits for that). Registers deko3d's queue set-up
    // writes are accepted: they tune the hardware (their meaning is not documented) or are what NEXUS does
    // anyway. Any other one is told by number and kept.
    Exec WriteHardwareRegister(u32 address, Ctx& c) {
        const u32 value = shadow_[0x3404 / 4], mask = shadow_[0x3408 / 4];
        switch (address) {
        case 0x418800: // bits 24:23: how far conservative rasterisation dilates (dkCmdBufBindRasterizerState's caller)
        case 0x404468: case 0x419A04: case 0x419A08: case 0x419F78:
        case 0x418E40: case 0x418E44: case 0x418E58: case 0x418E5C: case 0x418E60: case 0x418E64: case 0x418E68: case 0x418E6C: break;
        default: // (the Lichii engine ignores every one of them, and games run)
            if (!hardware_.count(address) && c.gpu.on_unknown)
                c.gpu.on_unknown("hardware register " + Hex(address) + " written through the graphics firmware (SET_FALCON04), value " + Hex(value) + ", mask " + Hex(mask) + ": kept, its effect is not known");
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
            if (std::string e = c.gpu.BeforeSignal(c.as); !e.empty()) return c.Gap(e);
            if (Bits(v, 3, 3)) { // REDUCTION: OP 11:9 (add, min, max, inc, dec, and, or, xor), FORMAT 18:17 (unsigned or signed 32 bits)
                static const u32 kReduce[8] = {5, 0, 1, 6, 7, 3, 4, 2}; // as semaphore::Reduce numbers them
                if (Bits(v, 18, 17) > 1) return c.Gap("3D report semaphore reduction of format " + std::to_string(Bits(v, 18, 17)));
                if (!semaphore::Reduce(c.gpu, c.as, addr, payload, kReduce[Bits(v, 11, 9)], Bits(v, 18, 17) == 1))
                    return c.Gap("GPU channel error: report semaphore at unmapped GPU address " + Hex(addr));
                return Exec::Done;
            }
            if (!semaphore::Release(c.gpu, c.as, addr, payload, !Bits(v, 28, 28)))
                return c.Gap("GPU channel error: report semaphore at unmapped GPU address " + Hex(addr));
            return Exec::Done;
        }
        if (op == 1) {
            return semaphore::Await(c, addr, payload, Bits(v, 16, 16) ? semaphore::AcqCircularGeq : semaphore::AcqEqual, false);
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
    bool TakeInline(u64 address, u32 words, Ctx& c, Exec& r) override { return i2m_.Take(address, words, regs_, c, r); }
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
    explicit Compute(bool ampere = false) : ampere_(ampere) { regs_[0x1558 / 4] = 1; } // rendering (launches) enabled
    u32 Class() const override { return ampere_ ? 0xC7C0 : 0xB1C0; }
    bool TakeInline(u64 address, u32 words, Ctx& c, Exec& r) override { return i2m_.Take(address, words, regs_, c, r); }
    Exec EndOfSegment(Ctx& c) override { return FlushMacro(c); }
    Exec Write(u32 m, u32 v, Ctx& c) override {
        if (Exec r; MacroCall(m, v, c, r)) return r;
        if (const Exec e = FlushMacro(c); e != Exec::Done) return e;
        return Method(m, v, c);
    }

private:
#include "gpu/ampere_compute.inc"
    Exec Method(u32 m, u32 v, Ctx& c) {
        if (m / 4 >= regs_.size()) return c.Gap("GPU channel error: compute method " + Hex(m));
        regs_[m / 4] = v;
        if (ampere_) if (Exec r; AmpereMethod(m, v, c, r)) return r;
        if (i2m_.Handles(m)) return i2m_.Write(m, v, regs_, c);
        if (m == 0x02B4) return Exec::Done;  // SEND_PCAS_A: the QMD address, used by the launch
        if (m == 0x02BC) { // SEND_SIGNALING_PCAS_B
            bool on;
            if (const Exec e = RenderEnabled(regs_, 0x1550, 0x1944, c, on); e != Exec::Done || !on) return e;
            return Launch(c);
        }
        static const std::vector<Plain> kPlain = PlainMethods(0xB1C0), kPlain2 = PlainMethods(0xC7C0);
        const std::vector<Plain>& plain = ampere_ ? kPlain2 : kPlain;
        if (m / 4 >= plain.size() || plain[m / 4] != Plain::Acts) return Exec::Done;
        const char* name = MethodNameOf(Class(), m);
        return c.Gap(std::string("compute method ") + name + " (" + Hex(m) + ")");
    }
    // A picture, stretched over a texture (`format`: the texture's; the picture has its own).
    bool Stretch(const BlitSurface& from, const TextureHeader& out, u32 format, Ctx& c) {
        const struct { u32 width, height; } in{from.x1 ? static_cast<u32>(from.x1) : from.width, from.y1 ? static_cast<u32>(from.y1) : from.height}; // (what of it is the picture)
        // through the 2D engine: on the device where the picture is there, and with its filter
        const std::unique_ptr<Engine> copy = MakeEngine(0x902D);
        const auto surface = [&](u32 b, u32 of, u64 address, u32 width, u32 height, bool pitch, u32 pitch_bytes, const BlockLinear& bl) {
            const std::pair<u32, u32> set[] = {{b, of}, {b + 4, pitch}, {b + 8, bl.block_height_log2 << 4 | bl.block_depth_log2 << 8}, {b + 0xC, 1}, {b + 0x14, pitch_bytes},
                                               {b + 0x18, width}, {b + 0x1C, height}, {b + 0x20, static_cast<u32>(address >> 32)}, {b + 0x24, static_cast<u32>(address)}};
            for (const auto& [m, v] : set) if (copy->Write(m, v, c) != Exec::Done) return false;
            return true;
        };
        if (!surface(0x230, from.format, from.address, from.width, from.height, from.pitch, from.pitch_bytes, from.bl) ||
            !surface(0x200, format, out.address, out.width, out.height, out.version == TicVersion::Pitch, out.pitch, BlockLinear{out.width * 4, out.height, 1, out.block_height_log2, out.block_depth_log2})) return false;
        const u64 du = (u64{in.width} << 32) / out.width, dv = (u64{in.height} << 32) / out.height;
        const bool same = in.width == out.width && in.height == out.height;
        const std::pair<u32, u32> go[] = {{0x290, 0}, {0x2AC, 3}, {0x88C, 1u | (same ? 0u : 0x10u)}, {0x8B0, 0}, {0x8B4, 0}, {0x8B8, out.width}, {0x8BC, out.height},
                                          {0x8C0, static_cast<u32>(du)}, {0x8C4, static_cast<u32>(du >> 32)}, {0x8C8, static_cast<u32>(dv)}, {0x8CC, static_cast<u32>(dv >> 32)},
                                          {0x8D0, static_cast<u32>(du / 2)}, {0x8D4, static_cast<u32>(du / 2 >> 32)}, {0x8D8, static_cast<u32>(dv / 2)}, {0x8DC, static_cast<u32>(dv / 2 >> 32)}};
        for (const auto& [m, v] : go) if (copy->Write(m, v, c) != Exec::Done) return false;
        return true;
    }
    static u32 PlainColours(const TextureHeader& h) { // a texture of four bytes of colours as a format of the 2D engine; 0: something else
        if (!h.address || (h.type != TicType::D2 && h.type != TicType::D2NoMipmap) || h.block_width_log2 || h.multi_sample_count) return 0;
        if (h.version != TicVersion::BlockLinear && h.version != TicVersion::Pitch) return 0;
        return h.components == 0x08 ? 0xD5 : h.components == 0x09 ? 0xD1 : h.components == 0x21 ? 0xE0 : 0; // A8B8G8R8, A2B10G10R10, BF10GF11RF11
    }
    static BlitSurface AsSurface(const TextureHeader& h, u32 format) {
        BlitSurface b;
        b.format = format;
        b.width = h.width;
        b.height = h.height;
        b.address = h.address;
        b.pitch = h.version == TicVersion::Pitch;
        b.pitch_bytes = h.pitch;
        if (!b.pitch) b.bl = BlockLinear{h.width * 4, h.height, 1, h.block_height_log2, h.block_depth_log2};
        return b;
    }
    // The same for a film, which such a network makes larger: the picture that a program before it wrote, or one that the last
    // pass itself reads, is stretched over the one that its launch covers. Which picture is which follows from the programs' own
    // images and textures.
    bool FilmStandIn(const ComputeCall& call, const shader::StageInterface& iface, Ctx& c) {
        if (iface.compute_block[1] < 2 && call.grid[1] < 2) return false; // (a pass over data, not a picture)
        const auto header = [&](u32 handle, TextureHeader& h) {
            u32 w[8];
            std::string why;
            if (!ReadTextureHeader(regs_.data(), call.cbufs.data(), call.shader->handle_exprs, c.as, handle, w, why)) return false;
            h = DecodeTic(w);
            return true;
        };
        std::vector<TextureHeader> images, textures;
        std::string seen;
        const auto note = [&](const char* what, const TextureHeader& h) { seen += std::string(seen.empty() ? "" : ", ") + what + " " + std::to_string(h.width) + "x" + std::to_string(h.height) + " format " + Hex(h.components) + " at " + Hex(h.address); };
        for (const auto& i : call.shader->images) if (TextureHeader h; !i.buffer && header(i.handle, h)) { images.push_back(h); note("image", h); }
        for (const auto& t : call.shader->textures) if (TextureHeader h; header(t.first, h)) { textures.push_back(h); note("texture", h); }
        const TextureHeader* out = nullptr;
        for (const TextureHeader& h : images) if (PlainColours(h) && Covers(call, iface, h.width, h.height)) out = &h;
        // (a pass may make several texels a thread, or only a part of them: then the largest picture that it could make)
        if (!out && call.grid[1] >= 2 && call.grid[2] == 1)
            for (const TextureHeader& h : images)
                if (PlainColours(h) && u64{h.width} * h.height <= 16 * u64{call.grid[0]} * iface.compute_block[0] * call.grid[1] * iface.compute_block[1] && (!out || u64{h.width} * h.height > u64{out->width} * out->height)) out = &h;
        c.gpu.TellOnce("a pass of a neural network over " + std::to_string(call.grid[0]) + "x" + std::to_string(call.grid[1]) + " blocks has: " + (seen.empty() ? "no pictures that are known" : seen));
        // Not a film but the game's own picture, made larger and smoothed in one pass whose blocks are not those of NetworkStandIn: what goes in
        // and what comes out are in the formats of colours that can be brighter than white. (Ocarina of Time's world: a film's last picture, or
        // one that was never drawn, was put there instead, and all but the map and the signs was black.)
        if (out && out->components == 0x21)
            for (const TextureHeader& h : textures) {
                if ((h.components != 0x20 && h.components != 0x21) || h.address == out->address || h.version != TicVersion::BlockLinear || h.block_width_log2 || h.multi_sample_count ||
                    (h.type != TicType::D2 && h.type != TicType::D2NoMipmap) || h.width > out->width || h.height > out->height || h.width < out->width / 4) continue;
                return ShowScene(h, *out, c);
            }
        const auto without = [&](const std::string& what) {
            std::string all = "the film that a neural network enlarges cannot be shown stretched: " + what + "; blocks of " + std::to_string(iface.compute_block[0]) + "x" + std::to_string(iface.compute_block[1]) + "; written before:";
            for (const BlitSurface& s : written_) if (s.address) all += " " + std::to_string(s.width) + "x" + std::to_string(s.height) + " format " + Hex(s.format) + " at " + Hex(s.address);
            for (const TextureHeader& h : images) all += "; image type " + std::to_string(static_cast<u32>(h.type)) + " version " + std::to_string(static_cast<u32>(h.version)) + " samples " + std::to_string(h.multi_sample_count);
            c.gpu.TellOnce(all);
            return false;
        };
        if (!out) return without("no picture that it would write");
        // The film: what a program wrote last of the same shape and format; else what the pass reads; else one of another format. (A
        // game keeps other pictures of the film's size beside it, for the network, in formats of their own: they are not it.)
        const auto fits = [&](const BlitSurface& s) { return s.address && s.address != out->address && s.width <= out->width && u64{s.width} * out->height == u64{s.height} * out->width; };
        const u32 format = PlainColours(*out);
        BlitSurface from;
        const auto noted = [&](const BlitSurface& s) { for (const BlitSurface& o : written_) if (o.address == s.address) return true; return false; };
        for (const bool same : {true, false}) {
            for (const BlitSurface& s : written_) if (!from.address && fits(s) && (s.format == format) == same) from = s;
            for (const TextureHeader& h : textures) if (const u32 f = PlainColours(h); !from.address && f && (f == format) == same && fits(AsSurface(h, f)) && h.width < out->width) from = AsSurface(h, f);
        }
        if (!from.address) return without("no picture that it would read");
        if (!Stretch(from, *out, format, c)) return without("the copy was refused (" + c.stop + ")");
        c.gpu.TellOnce("the film that is stretched is at " + Hex(from.address) + ", format " + Hex(from.format) + (noted(from) ? ", as a program wrote it" : ", a picture that the network reads: no program is known that wrote it"));
        c.gpu.TellOnce("the game enlarges a film with a neural network (" + std::to_string(from.width) + "x" + std::to_string(from.height) + " to " + std::to_string(out->width) + "x" + std::to_string(out->height) +
                       "), which NEXUS does not run yet: the film is stretched instead");
        return true;
    }
    // Whether a launch has a thread for each texel of a picture, or for each block of 2, 4 or 8 of them (`several`: a program that stores
    // several texels a thread, as the one that gives Ocarina of Time's film its colours: four, so half as many threads each way).
    static bool Covers(const ComputeCall& call, const shader::StageInterface& iface, u32 width, u32 height, u32 several = 1) {
        const auto one = [&](u32 n, u32 i, u32 texels) { const u64 all = u64{call.grid[i]} * iface.compute_block[i] * texels; return all >= n && all < u64{n} + iface.compute_block[i] * texels; };
        for (u32 x = 1; x <= several && x <= 4; x *= 2)
            for (u32 y = 1; x * y <= several && y <= 4; y *= 2)
                if (one(width, 0, x) && one(height, 1, y) && call.grid[2] == 1) return true;
        return false;
    }
    // The picture that a launch covered whole, for the network that may follow it.
    void NoteWritten(const ComputeCall& call, const shader::StageInterface& iface, Ctx& c) {
        if (!ampere_ || (call.grid[1] < 2 && iface.compute_block[1] < 2) || call.shader->global_images_written.empty()) return;
        for (const u32 k : call.shader->global_images_written) {
            u32 w[8];
            std::string why;
            if (k >= call.shader->images.size() || call.shader->images[k].buffer || !ReadTextureHeader(regs_.data(), call.cbufs.data(), call.shader->handle_exprs, c.as, call.shader->images[k].handle, w, why)) continue;
            const TextureHeader h = DecodeTic(w);
            const u32 f = PlainColours(h);
            if (!f || !Covers(call, iface, h.width, h.height, 8)) continue;
            size_t at = 0; // (its place, if it is there already; else the oldest one's)
            while (at + 1 < written_.size() && written_[at].address != h.address) ++at;
            std::copy_backward(written_.begin(), written_.begin() + static_cast<std::ptrdiff_t>(at), written_.begin() + static_cast<std::ptrdiff_t>(at) + 1);
            written_[0] = AsSurface(h, f);
        }
    }
    std::array<BlitSurface, 8> written_{}; // the newest first
    // A frame's picture through a neural network (anti-aliasing and scaling in one): its passes use the matrix units, which NEXUS
    // does not have yet. The last pass is the one that names two pictures in its constants, what goes in and what comes out; the
    // rest of the frame shows the second. NEXUS puts the game's own finished picture there (what was drawn last with the size
    // of what goes in), stretched where the sizes differ, and says so. The handles' places and which picture that is: facts from
    // the Lichii engine (docs/research/LICHII.md).
    bool NetworkStandIn(const ComputeCall& call, const shader::StageInterface& iface, Ctx& c) {
        const ConstantBufferBinding& k = call.cbufs[0];
        const u64 pool = (u64{regs_[0x1574 / 4] & 0xFF} << 32) | regs_[0x1578 / 4];
        const auto picture = [&](u32 at, TextureHeader& h) {
            u32 handle = 0, w[8];
            if (!k.valid || at + 4 > k.size || !k.Read(c.as, at, &handle, 4) || (handle & 0xFFFFF) > (regs_[0x157C / 4] & 0x3FFFFF)) return false;
            if (!c.as.Read(pool + u64{handle & 0xFFFFF} * 32, w, 32)) return false;
            h = DecodeTic(w);
            return h.address && h.version == TicVersion::BlockLinear && (h.type == TicType::D2 || h.type == TicType::D2NoMipmap) && !h.block_width_log2 && !h.multi_sample_count;
        };
        for (const u32 at : {0xC0u, 0x90u}) {
            TextureHeader in, out;
            if (!picture(at, in) || !picture(at + 0x10, out)) continue;
            constexpr u32 kFloats11 = 0x21, kSharedExponent = 0x20; // BF10GF11RF11, E5B9G9R9 (another way to read the same memory)
            if (out.components != kFloats11 || (in.components != kFloats11 && in.components != kSharedExponent)) continue;
            const auto covers = [&](u32 n, u32 i) { const u64 all = u64{call.grid[i]} * iface.compute_block[i]; return all >= n && all < u64{n} + iface.compute_block[i]; };
            if (!covers(out.width, 0) || !covers(out.height, 1)) continue;
            return ShowScene(in, out, c);
        }
        return FilmStandIn(call, iface, c);
    }
    // The finished picture, in this order: what was drawn last of that size, what a program wrote last of it, and only then what goes into
    // the network. (That may be anything: what Ocarina of Time's pass reads beside the picture is how each place of it moves.)
    bool ShowScene(const TextureHeader& in, const TextureHeader& out, Ctx& c) {
        BlitSurface from;
        from.format = 0xE0;
        from.width = in.width;
        from.height = in.height;
        const char* which = "the picture is shown as it was drawn";
        if (!c.gpu.renderer->LatestPicture(c.as, from, out.address)) {
            const BlitSurface* made = nullptr;
            for (const BlitSurface& s : written_) if (!made && s.address && s.address != out.address && s.format == 0xE0 && s.width == in.width && s.height == in.height) made = &s;
            if (made) {
                from = *made;
                which = "the picture is shown as a program made it";
            } else {
                from.address = in.address;
                from.bl = BlockLinear{in.width * 4, in.height, 1, in.block_height_log2, in.block_depth_log2};
                which = "what goes into it is shown";
            }
            c.gpu.TellOnce("no picture of " + std::to_string(in.width) + "x" + std::to_string(in.height) + " was drawn before a neural network; the last ones of its format: " + c.gpu.renderer->PictureSizes(c.as, 0xE0));
        }
        if (!Stretch(from, out, 0xE0, c)) return false;
        c.gpu.TellOnce("the game smooths its picture with a neural network (" + std::to_string(in.width) + "x" + std::to_string(in.height) + " to " + std::to_string(out.width) + "x" +
                       std::to_string(out.height) + "), which NEXUS does not run yet: " + which + (from.address == in.address ? ", which is what goes into it" : ""));
        return true;
    }
    // Compiles the program and runs it over the call's grid.
    Exec Start(u64 program, ComputeCall& call, shader::StageInterface& iface, Ctx& c) {
        if (!c.gpu.renderer) return c.Gap("compute launch: no renderer is attached yet (GPU step E)");
        NeedShaderCache(c.gpu);
        std::string why;
        const ProgramCode* const code = ReadProgramCached(c.gpu.program_code, c.as, program, 0, ampere_, call.cbufs.data(), why);
        if (!code) return c.Gap("compute launch: program at " + Hex(program) + ": " + why);
        iface.constants = code->constants;
        iface.cbuf_binding_base = 0;
        iface.global_table_binding = 18;
        iface.image_binding = 18 + 1;
        iface.texture_binding_base = 18 + 2; // the last: as many as the program has (they ran into the two above when there were more than 32)
        call.regs = regs_.data();
        call.program_address = program;
        call.shader = c.gpu.shader_cache->Get(shader::SpirvStage::Compute, code->code, iface, code->hash);
        // (how large the first launch was, for the report: later ones say the same words, which are told once)
        const auto refused = [&] {
            if (ampere_ && call.shader->error.find("a matrix instruction") != std::string::npos && NetworkStandIn(call, iface, c)) return Exec::Done;
            const std::string& size = sizes_.try_emplace(program, std::to_string(call.grid[0]) + "x" + std::to_string(call.grid[1]) + "x" + std::to_string(call.grid[2])).first->second;
            return c.Gap("compute launch: program at " + Hex(program) + " (" + size + " blocks): " + call.shader->error);
        };
        if (!call.shader->Ok()) return refused();
        // integer textures are sampled with integer types: compiled again with their handles (as for draws)
        const bool remember = memos_.Read(*call.shader, regs_.data(), call.cbufs.data(), c.as, call.sampler_via_header, {});
        const auto plain = call.shader;
        if (const auto known = memos_.Find()) {
            call.shader = known->last;
            call.textures.memo = known;
        } else TextureTypes(c.gpu, iface, *call.shader, regs_.data(), call.cbufs.data(), c.as, call.sampler_via_header, call.textures);
        if (call.textures.memo) {
        } else if (!iface.texture_kind.empty() || !iface.texture_buffer.empty() || !iface.texture_rect.empty() || !iface.texture_absent.empty() || !iface.texture_compare.empty() || !iface.image_shape.empty()) {
            call.shader = c.gpu.shader_cache->Get(shader::SpirvStage::Compute, code->code, iface, code->hash);
            if (!call.shader->Ok()) return refused();
        }
        if (remember && !call.textures.memo) call.textures.memo = memos_.Keep(plain, call.shader);
        std::string e = c.gpu.renderer->Dispatch(call, c.as);
        if (call.indirect && e == Renderer::kNotIndirect) { grid_refused_ = true; c.gpu.renderer->notices.clear(); return Exec::Done; }
        if (e = Told(c.gpu, std::move(e)); !e.empty()) return c.Gap("compute launch: " + e);
        if (call.indirect) return Exec::Done;
        NoteWritten(call, iface, c);
        return Exec::Done;
    }
    // The launch's QMD (queue meta data), version 01_07, at SEND_PCAS_A << 8 (fields: NVIDIA
    // open-gpu-doc clb1c0qmd.h, MIT). The program is at SET_PROGRAM_REGION + PROGRAM_OFFSET, with
    // no header. After the launch, the QMD's semaphore releases (without reductions) are written.
    Exec Launch(Ctx& c) {
        if (!c.gpu.renderer) return c.Gap("compute launch: no renderer is attached yet (GPU step E)");
        NeedShaderCache(c.gpu);
        const u64 qmd_addr = u64{regs_[0x02B4 / 4]} << 8;
        u32 q[64];
        // Its grid (bytes 48 to 53: 32, 16 and 16 bits) can come from a program of the graphics card, one word for each: then the rest is read,
        // and the card reads the grid where the program put it.
        u32 packed = 0;
        u64 third = 0;
        const u64 counts = c.gpu.renderer->OnTheCard(c.as, qmd_addr + 48, 6) ? c.gpu.GridFromCard(qmd_addr + 48, packed, third) : 0;
        const AddressSpace::Reading what(c.as, "the description of a launch");
        if (counts) std::memset(q, 0, sizeof q);
        if (counts ? !c.as.Read(qmd_addr, q, 48) || !c.as.Read(qmd_addr + 64, q + 16, sizeof q - 64) : !c.as.Read(qmd_addr, q, sizeof q)) return c.Gap("GPU channel error: QMD at unmapped GPU address " + Hex(qmd_addr));
        auto F = [&q](u32 hi, u32 lo) { return DescriptorBits(q, hi, lo); };
        const u32 major = F(583, 580), minor = F(579, 576);
        if (major != 1 || minor != 7) return c.Gap("compute launch: QMD version " + std::to_string(major) + "." + std::to_string(minor) + " (01_07 is supported)");
        if (F(1495, 1472)) return c.Gap("compute launch: SHADER_LOCAL_MEMORY_HIGH_SIZE (call-return stack memory)");
        const u64 region = (u64{regs_[0x1608 / 4] & 0xFF} << 32) | regs_[0x160C / 4];
        const u64 program = region + F(287, 256);
        ComputeCall call;
        for (u32 i = 0; i < 8; ++i) {
            ConstantBufferBinding& b = call.cbufs[i];
            b.valid = F(640 + i, 640 + i);
            b.address = (u64{F(967 + i * 64, 960 + i * 64)} << 32) | F(959 + i * 64, 928 + i * 64);
            b.size = F(991 + i * 64, 975 + i * 64);
        }
        shader::StageInterface iface;
        iface.compute_block[0] = F(607, 592);
        iface.compute_block[1] = F(623, 608);
        iface.compute_block[2] = F(639, 624);
        iface.compute_local_bytes = F(1463, 1440);
        iface.compute_shared_bytes = F(561, 544);
        call.sampler_via_header = F(382, 382);
        call.grid[0] = F(415, 384);
        call.grid[1] = F(431, 416);
        call.grid[2] = F(447, 432);
        const ComputeCall as_it_is = counts ? call : ComputeCall{};
        const shader::StageInterface its = counts ? iface : shader::StageInterface{};
        if (counts) {
            call.grid[0] = call.grid[1] = call.grid[2] = 1;
            call.indirect_third = third;
            if (u16 depth = 0; packed == 6 && !third) {
                if (!c.as.Read(qmd_addr + 54, &depth, 2)) return c.Gap("GPU channel error: QMD at unmapped GPU address " + Hex(qmd_addr));
                call.grid[2] = depth;
            }
            call.indirect = counts;
            call.indirect_packed = packed;
            grid_refused_ = false;
        }
        Exec e = Start(program, call, iface, c);
        if (counts && e == Exec::Done) {
            if (grid_refused_) { // the renderer needs it: read, for which the processor waits
                ++c.gpu.renderer->counts_read;
                c.gpu.TellOnce(std::string("a launch's grid, which a program of the graphics card makes, is read by the processor, which waits for it: the renderer needs it: ") + c.gpu.renderer->why_counts);
                call = as_it_is;
                iface = its;
                if (!c.as.Read(qmd_addr + 48, q + 12, 16)) return c.Gap("GPU channel error: QMD at unmapped GPU address " + Hex(qmd_addr));
                call.grid[0] = F(415, 384); call.grid[1] = F(431, 416); call.grid[2] = F(447, 432);
                e = Start(program, call, iface, c);
            } else ++c.gpu.renderer->counts_on_card;
        }
        if (e != Exec::Done) return e;
        // semaphore releases 0 and 1 (SEMAPHORE_RELEASE_ENABLE0/1)
        const struct { u32 enable, lo_hi, lo_lo, up_hi, up_lo, pay_hi, pay_lo, red, size; } rel[2] = {
            {202, 767, 736, 775, 768, 831, 800, 794, 799}, {203, 863, 832, 871, 864, 927, 896, 890, 895}};
        for (const auto& r : rel) {
            if (!F(r.enable, r.enable)) continue;
            if (F(r.red, r.red)) return c.Gap("compute launch: a semaphore release with a reduction");
            const u64 addr = (u64{F(r.up_hi, r.up_lo)} << 32) | F(r.lo_hi, r.lo_lo);
            if (std::string e = c.gpu.BeforeSignal(c.as); !e.empty()) return c.Gap(e);
            if (!semaphore::Release(c.gpu, c.as, addr, F(r.pay_hi, r.pay_lo), F(r.size, r.size) == 0))
                return c.Gap("GPU channel error: compute semaphore release at unmapped GPU address " + Hex(addr));
        }
        return Exec::Done;
    }

    InlineToMemory i2m_;
    std::map<u64, std::string> sizes_; // of refused programs
    bool grid_refused_ = false;
    StageMemos memos_;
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
// - Formats: the same format as it is; otherwise through floats (gpu/pixel.h), so sRGB values are decoded and
//   encoded, and values outside the destination's range are limited (how the hardware rounds is not confirmed).
// - Bilinear filtering (SAMPLE_MODE FILTER BILINEAR) with either origin: the usual weights
//   between the four texels around the position, edges clamped, computed in float and rounded to
//   the destination format. The hardware's weight precision is not documented, so results may
//   differ from a Switch by one step of the format (docs/stage2/RENDERER.md).
// - Positions outside the source take its nearest texel; destination pixels outside the surface are not written.
// - Gaps: filtering or converting integers, ROP and blending, colour keys.
class TwoD final : public Engine {
public:
    TwoD() {
        regs_[0x026C / 4] = 1; // rendering (copies) enabled
        // the surfaces a new channel holds (nouveau, ctxgf100.c, gf100_grctx_init_902d_0): linear, 256x256, A8R8G8B8
        for (const auto& [m, v] : {std::pair{0x200u, 0xCFu}, {0x204u, 1u}, {0x208u, 0x20u}, {0x20Cu, 1u}, {0x214u, 0x80u}, {0x218u, 0x100u}, {0x21Cu, 0x100u},
                                   {0x230u, 0xCFu}, {0x234u, 1u}, {0x238u, 0x20u}, {0x23Cu, 1u}, {0x244u, 0x80u}, {0x248u, 0x100u}, {0x24Cu, 0x100u}}) regs_[m / 4] = v;
    }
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
    static bool ReadRows(AddressSpace& as, const Surf& s, u32 x, u32 y, u32 w, u32 h, u8* out) {
        if (!s.linear) return ReadRect(as, s.base, s.bl, {x * s.bpp, y, s.layer, w * s.bpp, h}, out);
        for (u32 k = 0; k < h; ++k) if (!as.Read(s.Address(x, y + k), out + u64{k} * w * s.bpp, u64{w} * s.bpp)) return false;
        return true;
    }
    static bool WriteRows(AddressSpace& as, const Surf& s, u32 x, u32 y, u32 w, u32 h, const u8* in) {
        if (!s.linear) return WriteRect(as, s.base, s.bl, {x * s.bpp, y, s.layer, w * s.bpp, h}, in);
        for (u32 k = 0; k < h; ++k) if (!as.Write(s.Address(x, y + k), in + u64{k} * w * s.bpp, u64{w} * s.bpp)) return false;
        return true;
    }
    Exec Copy(Ctx& c) {
        const AddressSpace::Reading what(c.as, "a copy of the 2D engine");
        if (R(0x2AC) != 3 && R(0x2AC) != 0) return c.Gap("2D operation " + std::to_string(R(0x2AC)) + " (ROP and blending)");
        if (R(0x29C) & 1) return c.Gap("2D copy with a colour key");
        const bool corner = R(0x88C) & 1, bilinear = R(0x88C) & 0x10; // SET_PIXELS_FROM_MEMORY_SAMPLE_MODE ORIGIN, FILTER
        const auto fixed = [&](u32 m) { return static_cast<i64>((u64{R(m + 4)} << 32) | R(m)); }; // 32.32, signed: a negative step mirrors
        const i64 dudx = fixed(0x8C0), dvdy = fixed(0x8C8), su = fixed(0x8D0), sv = fixed(0x8D8);
        const auto large = [](i64 v) { return v >= (i64{1} << 48) || v <= -(i64{1} << 48); };
        if (large(dudx) || large(dvdy) || large(su) || large(sv)) return c.Gap("2D copy with a step or an origin of 65536 pixels or more");
        Surf src, dst;
        if (!Read(src, false, c) || !Read(dst, true, c)) return c.left_out ? Exec::Done : Exec::Stop;
        if (!src.width || !src.height) return c.Gap("2D copy from an empty surface");
        const u32 dx0 = R(0x8B0), dy0 = R(0x8B4), w = R(0x8B8), h = R(0x8BC);
        u64 x0 = dx0, y0 = dy0, x1 = u64{dx0} + w, y1 = u64{dy0} + h;
        if (R(0x290) & 1) { // SET_CLIP_ENABLE: SET_CLIP_X0/Y0/WIDTH/HEIGHT
            x0 = std::max<u64>(x0, R(0x280)); y0 = std::max<u64>(y0, R(0x284));
            x1 = std::min(x1, u64{R(0x280)} + R(0x288)); y1 = std::min(y1, u64{R(0x284)} + R(0x28C));
        }
        x1 = std::min<u64>(x1, dst.width); // pixels outside the destination are not written
        y1 = std::min<u64>(y1, dst.height);
        if (x0 >= x1 || y0 >= y1) return Exec::Done;
        const u32 dw = static_cast<u32>(x1 - x0), dh = static_cast<u32>(y1 - y0);
        if (u64{dw} * dh > (64u << 20) || w > 65536 || h > 65536) return c.Gap("a 2D copy of more than 64M pixels");
        const bool raw = !bilinear && src.format == dst.format;
        const PixelLayout sl = PixelLayoutOf(src.format), dl = PixelLayoutOf(dst.format);
        if (!raw && (sl.kind == PixelLayout::None || dl.kind == PixelLayout::None))
            return c.Gap(std::string("2D copy ") + (bilinear ? "with bilinear filtering " : "") + "between formats " + Hex(src.format) + " and " + Hex(dst.format) + " (integers)");
        if (c.gpu.renderer && !src.bl.depth_offset(src.layer) && !dst.bl.depth_offset(dst.layer)) { // on the device, when the source is newer there
            BlitCall b;
            const auto surface = [](const Surf& s, BlitSurface& o) {
                o.format = s.format; o.bpp = s.bpp; o.width = s.width; o.height = s.height;
                o.pitch = s.linear; o.pitch_bytes = s.pitch; o.address = s.base;
                o.bl = s.bl;
                o.bl.depth = 1;
            };
            surface(src, b.src);
            surface(dst, b.dst);
            b.linear = bilinear;
            b.load = !raw && u64{dw} * dh >= 1u << 15;
            b.dst.x0 = static_cast<i32>(x0); b.dst.x1 = static_cast<i32>(x1);
            b.dst.y0 = static_cast<i32>(y0); b.dst.y1 = static_cast<i32>(y1);
            // the source's edges: half a step before the first sample and after the last one, in whole texels
            const i64 centre = corner ? 0 : i64{1} << 31;
            const auto edges = [&](i64 start, i64 step, u64 from, u64 origin, u32 n, i32& lo, i32& hi) {
                i64 a = start + centre + static_cast<i64>(from - origin) * step - step / 2, z = a + static_cast<i64>(n) * step;
                // (a step such as 854 / 1920 has no end in binary: the last edge then misses its texel's by less than one of 2^32 parts a pixel)
                const auto whole = [&](i64& v) {
                    const i64 near = (v + (i64{1} << 31)) >> 32 << 32, miss = v - near;
                    if (miss > i64{n} + 2 || miss < -(i64{n} + 2)) return false;
                    v = near;
                    return true;
                };
                if (!whole(a) || !whole(z)) return false;
                if (!bilinear) // point samples on the edge of a texel (halving, for one): the device may take either side
                    for (u32 k = 0; k < n; ++k) {
                        const u32 part = static_cast<u32>(start + centre + static_cast<i64>(from - origin + k) * step);
                        if (part < 1u << 27 || part > ~(1u << 27)) return false;
                    }
                lo = static_cast<i32>(a >> 32);
                hi = static_cast<i32>(z >> 32);
                return true;
            };
            if (edges(su, dudx, x0, dx0, dw, b.src.x0, b.src.x1) && edges(sv, dvdy, y0, dy0, dh, b.src.y0, b.src.y1)) {
                std::string why;
                if (c.gpu.renderer->Blit(b, c.as, why)) return Exec::Done;
                if (!why.empty()) return c.Gap("2D copy: " + why);
            }
        }
        // where each column and row samples: the first texel, the second and its weight (point sampling: only the first).
        // Positions outside the source take its nearest texel.
        struct At { u32 a, b; float t; };
        const auto places = [&](i64 start, i64 step, u64 from, u64 origin, u32 n, u32 size) {
            std::vector<At> v(n);
            // bilinear, corner: texel j's centre is at j + 1/2; point, centre origin: the nearest texel, floor(position + 1/2)
            const i64 bias = bilinear ? (corner ? -(i64{1} << 31) : 0) : corner ? 0 : i64{1} << 31;
            for (u32 k = 0; k < n; ++k) {
                const i64 p = start + static_cast<i64>(from - origin + k) * step + bias;
                const i64 f = p >> 32;
                const auto limit = [&](i64 t) { return static_cast<u32>(std::clamp<i64>(t, 0, i64{size} - 1)); };
                v[k] = {limit(f), bilinear ? limit(f + 1) : limit(f), bilinear ? static_cast<float>(static_cast<u32>(p) / 4294967296.0) : 0.0f};
            }
            return v;
        };
        const std::vector<At> cx = places(su, dudx, x0, dx0, dw, src.width), cy = places(sv, dvdy, y0, dy0, dh, src.height);
        const auto span = [](const std::vector<At>& v) {
            u32 lo = ~0u, hi = 0;
            for (const At& p : v) { lo = std::min({lo, p.a, p.b}); hi = std::max({hi, p.a, p.b}); }
            return std::pair{lo, hi - lo + 1};
        };
        const auto [sx, sw] = span(cx);
        const auto [sy, sh] = span(cy);
        std::vector<u8> in(u64{sw} * sh * src.bpp), out(u64{dw} * dh * dst.bpp);
        if (!ReadRows(c.as, src, sx, sy, sw, sh, in.data())) return c.Gap("GPU channel error: 2D copy from unmapped GPU memory");
        const auto texel = [&, sx = sx, sy = sy, sw = sw](u32 x, u32 y) { return &in[(u64{y - sy} * sw + (x - sx)) * src.bpp]; };
        for (u32 y = 0; y < dh; ++y) {
            u8* o = &out[u64{y} * dw * dst.bpp];
            for (u32 x = 0; x < dw; ++x, o += dst.bpp) {
                if (raw) { std::memcpy(o, texel(cx[x].a, cy[y].a), dst.bpp); continue; }
                float v[4];
                DecodePixel(sl, texel(cx[x].a, cy[y].a), v);
                if (bilinear) {
                    float b[4], d[4], e[4];
                    DecodePixel(sl, texel(cx[x].b, cy[y].a), b);
                    DecodePixel(sl, texel(cx[x].a, cy[y].b), d);
                    DecodePixel(sl, texel(cx[x].b, cy[y].b), e);
                    const float s = cx[x].t, t = cy[y].t;
                    for (u32 k = 0; k < 4; ++k) v[k] = (v[k] * (1 - s) + b[k] * s) * (1 - t) + (d[k] * (1 - s) + e[k] * s) * t;
                }
                EncodePixel(dl, v, o);
            }
        }
        if (!WriteRows(c.as, dst, static_cast<u32>(x0), static_cast<u32>(y0), dw, dh, out.data())) return c.Gap("GPU channel error: 2D copy to unmapped GPU memory");
        return Exec::Done;
    }
};

// ---------------- MAXWELL_DMA_COPY_A (0xB0B5) ----------------
class DmaCopy final : public Engine {
public:
    explicit DmaCopy(bool ampere = false) : ampere_(ampere) { regs_[0x025C / 4] = 1; } // copies enabled
    u32 Class() const override { return ampere_ ? 0xC7B5 : 0xB0B5; }
    Exec Write(u32 m, u32 v, Ctx& c) override {
        if (m / 4 >= regs_.size()) return c.Gap("GPU channel error: copy method " + Hex(m));
        regs_[m / 4] = v;
        if (ampere_) { // SRC_ and DST_ORIGIN_X, _Y (32 bits each) or SET_SRC_, SET_DST_ORIGIN (16): what was written last
            if (m == 0x73C) { src_origin_ = Origin(v); return Exec::Done; }
            if (m == 0x720) { dst_origin_ = Origin(v); return Exec::Done; }
            if (m == 0x744 || m == 0x748) { src_origin_[(m - 0x744) / 4] = v; return Exec::Done; }
            if (m == 0x74C || m == 0x750) { dst_origin_[(m - 0x74C) / 4] = v; return Exec::Done; }
            if (m == 0x24C) return Exec::Done;
        }
        if (m == 0x300) {
            bool on;
            if (const Exec e = RenderEnabled(regs_, 0x0254, 0, c, on); e != Exec::Done || !on) return e; // (it has no override)
            return Launch(v, c);
        }
        static const std::vector<Plain> kPlain = PlainMethods(0xB0B5), kPlain2 = PlainMethods(0xC7B5);
        const std::vector<Plain>& plain = ampere_ ? kPlain2 : kPlain;
        if (m / 4 >= plain.size() || plain[m / 4] != Plain::Acts) return Exec::Done;
        const char* name = MethodNameOf(Class(), m);
        if (!std::strncmp(name, "OFFSET_", 7) || !std::strncmp(name, "PITCH_", 6) || !std::strcmp(name, "LINE_LENGTH_IN") || !std::strcmp(name, "LINE_COUNT"))
            return Exec::Done; // copy parameters
        return c.Gap(std::string("copy method ") + name + " (" + Hex(m) + ")");
    }

private:
    const bool ampere_;
    std::array<u32, 2> src_origin_{}, dst_origin_{}; // the Switch 2's class
    static std::array<u32, 2> Origin(u32 v) { return {v & 0xFFFF, v >> 16}; }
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

    static RectSide Side(const Surface& s) { RectSide r; r.pitch = s.pitch; r.address = s.base; r.pitch_bytes = s.pitch_bytes; r.bl = s.bl; r.x = s.x0; r.y = s.y0; r.z = s.z; return r; }

    bool BlockSurface(Surface& s, u32 block_size, u32 width, u32 height, u32 depth, u32 layer, std::array<u32, 2> origin, u32 unit, Ctx& c) {
        if (Bits(block_size, 3, 0) != 0) { c.Gap("copy with a block width other than one GOB"); return false; }
        if (Bits(block_size, 15, 12) != 1) { c.Gap("copy with Tesla-style 4-row GOBs"); return false; }
        s.pitch = false;
        s.bl.width_bytes = width * unit;
        s.bl.height = height;
        s.bl.depth = std::max<u32>(depth, 1);
        s.bl.block_height_log2 = Bits(block_size, 7, 4);
        s.bl.block_depth_log2 = Bits(block_size, 11, 8);
        s.x0 = origin[0] * unit;
        s.y0 = origin[1];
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
            bool plain = !remap || nsrc == ndst; // each element as it is
            for (u32 i = 0; remap && i < ndst; ++i) plain &= Bits(rc, 4 * i + 2, 4 * i) == i;
            // (a single line has no layout: it is a run of addresses, see below)
            if (multi && !Bits(v, 7, 7) && !BlockSurface(src, R(0x728), R(0x72C), R(0x730), R(0x734), R(0x738), ampere_ ? src_origin_ : Origin(R(0x73C)), src_unit, c)) return c.left_out ? Exec::Done : Exec::Stop;
            if (multi && !Bits(v, 8, 8) && !BlockSurface(dst, R(0x70C), R(0x710), R(0x714), R(0x718), R(0x71C), ampere_ ? dst_origin_ : Origin(R(0x720)), dst_unit, c)) return c.left_out ? Exec::Done : Exec::Stop;
            if (u64{count} * std::max(src_unit, dst_unit) * lines > (1ull << 30)) return c.Gap("a copy of more than 1 GiB");
            const AddressSpace::Reading what(c.as, "the source of a copy");
            // Elements of constants alone: a buffer that is cleared. On the card, when it still has something in hand there. (What the copy
            // would come from does not matter, and often is nowhere.)
            bool constant = remap;
            u8 element[16] = {};
            for (u32 i = 0; constant && i < ndst; ++i) {
                const u32 sel = Bits(rc, 4 * i + 2, 4 * i);
                constant = sel == 4 || sel == 5;
                const u32 k = R(sel == 4 ? 0x700 : 0x704);
                if (constant) std::memcpy(element + i * comp, &k, comp);
            }
            if (constant && c.gpu.renderer && dst.pitch && count && (lines == 1 || dst.pitch_bytes == count * dst_unit)) {
                u32 word = 0;
                for (u32 k = 0; k < 4; ++k) word |= u32{element[k % dst_unit]} << 8 * k;
                bool same = dst_unit == 1 || dst_unit == 2 || dst_unit % 4 == 0; // (each word of it is the same)
                for (u32 k = 0; same && k < dst_unit; ++k) same = element[k] == static_cast<u8>(word >> 8 * (k % 4));
                if (same && c.gpu.renderer->FillBytes(dst.Address(0, 0), u64{count} * dst_unit * lines, word, c.as)) return Signal(v, c);
            }
            // One line between memory of a block-linear kind (nvmap's or the mapping's) and pitch memory: the GPU shows
            // each 512-byte GOB of the former row by row, 16-byte pieces of the addresses change places (a game that
            // copies a texture into a buffer this way expects it; found in Lichii's MaxwellDMA::Launch).
            if (!multi && !remap && c.as.BlockKind(src.base) != c.as.BlockKind(dst.base)) {
                const bool from = c.as.BlockKind(src.base);
                // (whole GOBs are a picture of 64 bytes in a row: on the graphics card, if what is there is in its hands)
                if (std::string why; !ampere_ && !((src.base | dst.base | count) & 511) && count && c.gpu.renderer) {
                    RectSide gobs, rows;
                    gobs.pitch = false;
                    gobs.address = from ? src.base : dst.base;
                    gobs.bl = BlockLinear{64, count / 64, 1, 0, 0};
                    rows.address = from ? dst.base : src.base;
                    rows.pitch_bytes = 64;
                    if (c.gpu.renderer->CopyRect({from ? gobs : rows, from ? rows : gobs, 64, count / 64}, c.as, why)) return Signal(v, c);
                    if (!why.empty()) return c.Gap("copy: " + why);
                }
                const auto in_gob = [](u64 a) { return (a & ~u64{0x1F0}) | (a & 0x40) >> 2 | (a & 0x10) << 1 | (a & 0x180) >> 1 | (a & 0x20) << 3; };
                std::vector<u8> buf(count);
                const auto pieces = [&](u64 base, bool write) {
                    for (u64 k = 0; k < count;) {
                        const u64 a = base + k, n = std::min<u64>(16 - (a & 15), count - k);
                        if (!(write ? c.as.Write(in_gob(a), buf.data() + k, n) : c.as.Read(in_gob(a), buf.data() + k, n))) return false;
                        k += n;
                    }
                    return true;
                };
                if (!(from ? pieces(src.base, false) : c.as.Read(src.base, buf.data(), count))) return c.Gap("GPU channel error: copy from unmapped GPU address " + Hex(src.base));
                if (!(from ? c.as.Write(dst.base, buf.data(), count) : pieces(dst.base, true))) return c.Gap("GPU channel error: copy to unmapped GPU address " + Hex(dst.base));
            } else if (!remap && c.gpu.renderer && src.pitch && dst.pitch && (lines == 1 || (src.pitch_bytes == dst.pitch_bytes && src.pitch_bytes == count)) &&
                       c.gpu.renderer->CopyBytes(src.Address(0, 0), dst.Address(0, 0), u64{count} * lines, c.as)) { // data that programs on the graphics card make: there
            } else if (std::string why; plain && multi && c.gpu.renderer && c.gpu.renderer->CopyRect({Side(src), Side(dst), count * src_unit, lines}, c.as, why)) {
            } else {
            if (!why.empty()) return c.Gap("copy: " + why);
            if (c.gpu.renderer && count && (c.gpu.renderer->OnTheCard(c.as, src.Address(0, 0), std::min<u64>(u64{count} * src_unit, 4096)) || c.gpu.renderer->OnTheCard(c.as, dst.Address(0, 0), std::min<u64>(u64{count} * dst_unit, 4096))))
                c.gpu.TellOnce(std::string("a copy of what a program of the graphics card makes is made by the processor, which waits for it: ") + (multi ? "lines" : "one line") + (src.pitch ? ", from rows" : ", from blocks") + (dst.pitch ? " to rows" : " to blocks") +
                               (remap ? plain ? ", elements as they are" : ", elements changed" : "") + (c.as.Resolve(src.Address(0, 0), count) ? "" : ", from several pieces of memory") + (c.as.Resolve(dst.Address(0, 0), count) ? "" : ", to several pieces of memory") +
                               ((count * src_unit | src.Address(0, 0) | dst.Address(0, 0)) & 3 ? ", not in whole words" : "") + (multi && plain ? std::string("; ") + c.gpu.renderer->why_moved : std::string()));
            // block-linear sides are read and written as a whole, the lines between them one after the other
            const u64 in_row = u64{count} * src_unit, out_row = u64{count} * dst_unit;
            std::vector<u8> all_in, all_out, line_in, line_out;
            if (!src.pitch) {
                all_in.resize(in_row * lines);
                if (!constant && !ReadRect(c.as, src.base, src.bl, {src.x0, src.y0, src.z, static_cast<u32>(in_row), lines}, all_in.data()))
                    return c.Gap("GPU channel error: copy from unmapped GPU memory (surface " + Hex(src.base) + ")");
            }
            if (!dst.pitch) all_out.resize(out_row * lines);
            else if (remap || src.pitch) line_out.resize(out_row);
            if (src.pitch && (remap || dst.pitch)) line_in.resize(in_row);
            for (u32 y = 0; y < lines; ++y) {
                u8* in = !src.pitch ? all_in.data() + y * in_row : !remap && !dst.pitch ? all_out.data() + y * out_row : line_in.data();
                u8* out = !dst.pitch ? all_out.data() + y * out_row : remap ? line_out.data() : in;
                if (src.pitch && !constant && !c.as.Read(src.Address(0, y), in, in_row))
                    return c.Gap("GPU channel error: copy from unmapped GPU address " + Hex(src.Address(0, y)));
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
                } else if (out != in) {
                    std::memcpy(out, in, out_row);
                }
                if (dst.pitch && !c.as.Write(dst.Address(0, y), out, out_row)) return c.Gap("GPU channel error: copy to unmapped GPU address " + Hex(dst.Address(0, y)));
            }
            if (c.gpu.renderer && !dst.pitch && !dst.x0 && !dst.y0 && !dst.z && out_row == dst.bl.width_bytes && lines == dst.bl.height) c.gpu.renderer->Overwritten(c.as, dst.base, out_row, lines);
            if (!dst.pitch && !WriteRect(c.as, dst.base, dst.bl, {dst.x0, dst.y0, dst.z, static_cast<u32>(out_row), lines}, all_out.data()))
                return c.Gap("GPU channel error: copy to unmapped GPU memory (surface " + Hex(dst.base) + ")");
            }
        }
        return Signal(v, c);
    }
    Exec Signal(u32 v, Ctx& c) { // semaphore after the copy: 1 one word, 2 four words (with a timestamp)
        const u32 st = Bits(v, 4, 3);
        if (st == 1 || st == 2) {
            const u64 sa = (u64{R(0x240) & 0xFF} << 32) | R(0x244);
            bool ok;
            if (Bits(v, 19, 19)) {
                const u32 red = Bits(v, 17, 14);
                if (red > 7) return c.Gap("copy semaphore reduction " + std::to_string(red));
                ok = semaphore::Reduce(c.gpu, c.as, sa, R(0x248), red, !Bits(v, 18, 18));
            } else {
                if (std::string e = c.gpu.BeforeSignal(c.as); !e.empty()) return c.Gap(e);
                ok = ampere_ && Bits(v, 27, 27) ? semaphore::Release64(c.gpu, c.as, sa, u64{R(0x24C)} << 32 | R(0x248), st == 2) : semaphore::Release(c.gpu, c.as, sa, R(0x248), st == 2);
            }
            if (!ok) return c.Gap("GPU channel error: copy semaphore at unmapped GPU address " + Hex(sa));
        } else if (st == 3) {
            return c.Gap("copy semaphore type 3");
        }
        return Exec::Done;
    }
};

} // namespace

bool TuringMmeDma(u32 method, u32 value, const std::array<u32, 0x1000>& regs, AmpereShared& s, std::deque<u32>& params, Ctx& c, Exec& result) {
    const u64 addr = (u64{regs[0x550 / 4] & 0x1FFFF} << 32) | regs[0x554 / 4]; // SET_MME_MEM_ADDRESS_A/B
    const u32 at = regs[0x558 / 4];                                             // SET_MME_DATA_RAM_ADDRESS
    const auto unmapped = [&](const char* what) { result = c.Gap(std::string("GPU channel error: a macro ") + what + " unmapped GPU address " + Hex(addr)); return true; };
    const auto wrong = [&] { result = c.Gap("a macro's transfer of " + std::to_string(value) + " words at " + std::to_string(at) + " of its data memory"); return true; };
    result = Exec::Done;
    // (The reads wait for the graphics card by themselves, when it still has something to write right there: AccessObserver.)
    switch (method) {
    case 0x55C: case 0x560: { // MME_DMA_READ: to the data memory; _FIFOED: after the macro's parameters
        const bool queue = method == 0x560;
        if (value > 0x10000 || (!queue && (at >= s.data.size() || value > s.data.size() - at))) return wrong();
        std::vector<u32> w(value);
        bool samples = false;
        if (const AddressSpace::Reading what(c.as, "what a macro asks for"); value && value <= 64 && c.gpu.renderer && c.gpu.renderer->AsItWillBe(c.as, addr, value * 4, w.data(), c.gpu.clock_ns ? c.gpu.clock_ns() : 0, samples)) { if (samples) c.gpu.TellOnce(kCountedBefore); }
        else if (value && !c.as.Read(addr, w.data(), size_t{value} * 4)) return unmapped("reads from");
        if (queue) params.insert(params.end(), w.begin(), w.end());
        else std::copy(w.begin(), w.end(), s.data.begin() + at);
        return true;
    }
    case 0x564: // MME_DMA_WRITE
        if (at >= s.data.size() || value > s.data.size() - at) return wrong();
        if (value && !c.as.Write(addr, &s.data[at], size_t{value} * 4)) return unmapped("writes to");
        c.gpu.semaphore_pages.Released(c.as, addr, value * 4);
        return true;
    case 0x568: { // MME_DMA_REDUCTION: REDUCTION_OP 2:0, _FORMAT 5:4 (signed), _SIZE 8 (8 bytes); the operand in the data memory
        const bool wide = value >> 8 & 1, sign = (value >> 4 & 3) == 1;
        if (at + wide >= s.data.size()) return wrong();
        static constexpr u32 kReduce[8] = {5, 0, 1, 6, 7, 3, 4, 2};
        if (!wide) return semaphore::Reduce(c.gpu, c.as, addr, s.data[at], kReduce[value & 7], sign) || unmapped("changes");
        u64 now = 0;
        const u64 by = u64{s.data[at + 1]} << 32 | s.data[at];
        if (!c.as.Read(addr, &now, 8)) return unmapped("changes");
        switch (value & 7) {
        case 0: now += by; break;
        case 1: now = sign ? static_cast<u64>(std::min(static_cast<i64>(now), static_cast<i64>(by))) : std::min(now, by); break;
        case 2: now = sign ? static_cast<u64>(std::max(static_cast<i64>(now), static_cast<i64>(by))) : std::max(now, by); break;
        case 3: now = now >= by ? 0 : now + 1; break;
        case 4: now = !now || now > by ? by : now - 1; break;
        case 5: now &= by; break;
        case 6: now |= by; break;
        default: now ^= by; break;
        }
        c.as.Write(addr, &now, 8);
        return true;
    }
    case 0x570: // MME_DMA_SYNC: a word that says the transfers before it are done
        if (at >= s.data.size()) return wrong();
        s.data[at] = value;
        return true;
    default: return false;
    }
}

std::unique_ptr<Engine> MakeEngine(u32 cls) {
    switch (cls) {
    case 0xB197: return std::make_unique<Maxwell3D>();
    case 0xB0B5: return std::make_unique<DmaCopy>();
    case 0xA140: return std::make_unique<InlineToMemoryClass>();
    case 0x902D: return std::make_unique<TwoD>();
    case 0xB1C0: return std::make_unique<Compute>();
    case 0xC797: return std::make_unique<Maxwell3D>(true);
    case 0xC7C0: return std::make_unique<Compute>(true);
    case 0xC7B5: return std::make_unique<DmaCopy>(true);
    default: return nullptr;
    }
}

} // namespace nexus::gpu
