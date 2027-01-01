// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS renderer interface: what the Maxwell 3D engine hands over for each draw, after it has read
// the shader programs from GPU memory and compiled them with NEXUS's shader compiler. The Vulkan
// renderer (GPU step E) implements it; tests implement it to observe draws. Original NEXUS code.
#pragma once

#include <algorithm>
#include <mutex>
#include <utility>
#include <atomic>
#include <array>
#include <memory>
#include <string>
#include <vector>

#include "common/types.h"
#include "gpu/block_linear.h"
#include "gpu/shader/cache.h"
#include "gpu/texture.h"

namespace nexus::gpu {

class AddressSpace;

struct ConstantBufferBinding {
    bool valid = false;
    u64 address = 0; // GPU virtual address
    u32 size = 0;    // bytes
    std::shared_ptr<const std::vector<u32>> host; // NEXUS's own data instead of guest memory (Maxwell3D::DrawTexture)
    // n bytes from `offset` on, which the caller has checked against the size. False: unmapped memory.
    bool Read(AddressSpace& as, u32 offset, void* to, size_t n) const;
};

struct DrawStage {
    bool enabled = false;
    shader::SpirvStage stage = shader::SpirvStage::Vertex;
    u64 program_address = 0;                              // the program's header
    std::shared_ptr<const shader::CompiledShader> shader; // compiled (Ok()) for every enabled stage
    u32 binding_group = 0;
    std::array<ConstantBufferBinding, 18> cbufs{};        // the group's constant buffers by shader slot
    ReadDescriptors textures;                             // what its textures are, as far as read
};

struct DrawCall {
    u32 topology = 0;          // BEGIN_OP / the packed draw's TOPOLOGY (NVB197 numbering)
    u32 first_vertex = 0, vertex_count = 0; // indexed: the first index and the index count
    bool indexed = false;      // DRAW_INDEX_BUFFER* (SET_INDEX_BUFFER_A..F; base vertex in SET_GLOBAL_BASE_VERTEX_INDEX)
    u32 index_size = 0;        // bytes per index: 1, 2 or 4
    u64 index_address = 0, index_limit = 0; // SET_INDEX_BUFFER_A/B and C/D (the last byte that may be read)
    const std::vector<u32>* inline_indices = nullptr; // DRAW_INLINE_INDEX*: the indices themselves (index_size 4)
    u32* feedback_offset = nullptr; // transform feedback: how many bytes each of the four buffers holds; the draw adds to it
    // Where the counts are when programs of the graphics card have just made them, and nobody but the card knows them: { count,
    // instances, first, base vertex (only when indexed), base instance }. The counts here say nothing then (but are not 0), nor do SET_GLOBAL_BASE_*.
    u64 indirect = 0;
    bool ids_from_base = false; // (SET_VERTEX_ID_BASE is the first or base vertex then, and says nothing here)
    u32 instance = 0;          // instance id of this draw's first instance (BEGIN_INSTANCE_ID first/subsequent)
    u32 instance_count = 1;
    std::array<DrawStage, 6> stages{}; // pipeline slots: 0 vertex A, 1 vertex B, 2 tessellation init,
                                       // 3 tessellation, 4 geometry, 5 pixel
    bool mesh = false;                // SET_MESH_CONTROL: stage 1 is a task program and stage 2 a mesh program, or stage 1 is a mesh program; vertex_count: of their groups
    bool fills_rectangles = false;    // stage 4 is NEXUS's own program for SET_FILL_VIA_TRIANGLE (gpu/shader/fill_rectangle.h)
    const u32* regs = nullptr;         // the 3D engine's method registers (0x1000 words), valid during Draw:
                                       // render targets, vertex streams, viewports and the rest of the state
};

// CLEAR_SURFACE: the method's value (Z, STENCIL, R/G/B/A enables, MRT_SELECT, RT_ARRAY_INDEX) and
// the 3D engine's registers (clear values, targets, clear rectangle and control).
struct ClearCall {
    u32 value = 0;
    const u32* regs = nullptr;
};

// A MAXWELL_COMPUTE_B launch (SEND_SIGNALING_PCAS_B of a QMD): the compiled program, the grid in
// thread blocks (CTA_RASTER_*), the QMD's eight constant buffers, and the compute engine's
// registers (texture pools, bindless texture slot).
struct ComputeCall {
    std::shared_ptr<const shader::CompiledShader> shader;
    u64 program_address = 0;
    u32 grid[3] = {1, 1, 1};
    std::array<ConstantBufferBinding, 18> cbufs{}; // slots 0..7 from the QMD; the rest not bound
    ReadDescriptors textures;
    const u32* regs = nullptr;
    bool sampler_via_header = false;               // QMD SAMPLER_INDEX: VIA_HEADER_INDEX
    // Not 0: only the graphics card knows the grid, three words there (`grid` is 1, 1, 1 then). Dispatch answers kNotIndirect when it cannot take it so.
    u64 indirect = 0;
    u32 indirect_packed = 0; // Gpu::GridFromCard; with 6, grid[2] is as it will be, unless `indirect_third` says where its two bytes are
    u64 indirect_third = 0;
};

// A copy of the 2D engine between whole texels: a rectangle of one surface to a rectangle of another.
struct BlitSurface {
    u32 format = 0, bpp = 0, width = 0, height = 0;
    bool pitch = false;
    u32 pitch_bytes = 0;
    u64 address = 0;  // of the slice, when block-linear and an array's layer; else of the surface
    BlockLinear bl;
    i32 x0 = 0, y0 = 0, x1 = 0, y1 = 0; // the rectangle (x1 < x0: mirrored; only the source's)
};
struct BlitCall {
    BlitSurface src, dst;
    bool linear = false; // bilinear filtering
    bool load = false;   // also when the source is not there yet as a picture: it is brought there (a large copy that converts or scales)
};

// A rectangle that the copy engine moves as it is. x and `row_bytes` in bytes; a side in rows has its origin in its address.
struct RectSide {
    bool pitch = true;
    u64 address = 0;
    u32 pitch_bytes = 0;
    BlockLinear bl;
    u32 x = 0, y = 0, z = 0;
};
struct RectCopy {
    RectSide src, dst;
    u32 row_bytes = 0, rows = 0;
    const u8* data = nullptr; // the rows, one right after the other, in place of `src`: they came with the commands
};

// SET_REPORT_SEMAPHORE_D: a counter (or, REPORT NONE, the payload) with the time, written to guest memory
// when the work before it has run.
struct ReportCall {
    u32 report = 0;          // SET_REPORT_SEMAPHORE_D REPORT
    u64 address = 0;
    u32 payload = 0;
    bool four_words = true;  // the 64-bit value and the 64-bit time; else one word of the value
    bool high_word = false;  // REPORT_DWORD_NUMBER
    u64 time = 0;
};

// Whoever uses the GPU's state holds this: the GPU's thread while it works, others for what they need from it.
// The thread offers it between two methods when somebody waits.
class WorkLock {
public:
    void Take() { waiting_.fetch_add(1); m_.lock(); waiting_.fetch_sub(1); }
    void Give() { m_.unlock(); }
    bool Try() { return m_.try_lock(); }
    // Between these, whoever works for long under the lock lets others have it at each opportunity.
    void Ask() { waiting_.fetch_add(1); }
    void Unask() { waiting_.fetch_sub(1); }
    bool Wanted() const { return waiting_.load(std::memory_order_relaxed) != 0; }

private:
    std::recursive_mutex m_; // (the renderer's own accesses to guest memory can come back to it)
    std::atomic<int> waiting_{0};
};

// How the last program before rasterisation must rearrange its position for viewport n: SET_VIEWPORT_COORDINATE_SWIZZLE
// (shader::StageInterface::position_swizzle; a register that was never written, 0, is taken as x, y, z, w), with x
// negated where the viewport's X scale is negative, which Vulkan's viewports cannot be.
constexpr u16 kHalveDepth = shader::StageInterface::kHalveDepth;
inline u16 PositionSwizzle(const u32* regs, u32 n) {
    const u32 s = regs[(0x0A18 + 32 * n) / 4] & 0x7777;
    return static_cast<u16>((s ? s : 0x6420u) ^ (regs[(0x0A00 + 32 * n) / 4] >> 31));
}

// SET_WINDOW_ORIGIN MODE LOWER_LEFT: window rows count upwards from the bottom of the surface clip, so row y is the
// picture's row height - y. That viewports, scissors and clears follow it is taken from what the Lichii renderer does
// with games (docs/stage2/RENDERER.md, "Window origin").
struct WindowRows {
    explicit WindowRows(const u32* regs) : lower_left(regs[0x13AC / 4] & 1), height(static_cast<int>((regs[0x0FF8 / 4] & 0xFFFF) + (regs[0x0FF8 / 4] >> 16))) {}
    bool lower_left;
    int height;
    std::pair<int, int> Range(u32 from, u32 to) const { // rows from .. to - 1, as the picture has them
        const int a = static_cast<int>(from), b = static_cast<int>(to);
        return lower_left ? std::pair(height - b, height - a) : std::pair(a, b);
    }
};
// The window that positions are pixels of when the viewport transform is off: the surface clip, or the first
// colour target where none is set.
struct WindowSize { u32 width, height; };
inline WindowSize SizeOfWindow(const u32* regs) {
    const u32 w = regs[0x0FF4 / 4] >> 16, h = regs[0x0FF8 / 4] >> 16;
    if (w && h) return {w, h};
    return {std::max(regs[0x0808 / 4] & 0xFFFF, 1u), std::max(regs[0x080C / 4] & 0xFFFF, 1u)};
}

class Renderer {
public:
    virtual ~Renderer() = default;
    WorkLock lock;
    // The GPU's work runs on a thread of its own from now on (or no longer).
    virtual void SetConcurrent(bool on) { (void)on; }
    // Runs a compute launch. Returns an empty string, or what NEXUS cannot do yet.
    virtual std::string Dispatch(const ComputeCall&, AddressSpace&) { return "this renderer does not run compute launches"; }
    // Copies bytes on the graphics card, when what is copied is only there so far, or what it goes over is still in use there. False: the caller copies.
    // Whether [address, address + size) has something that work on its way to the graphics card, or done there, wrote: to read it, the
    // processor would wait. And whether the card can take a draw's counts from there; what Draw answers when it cannot take this one.
    virtual bool OnTheCard(AddressSpace& as, u64 address, u64 size) { (void)as; (void)address; (void)size; return false; }
    static constexpr const char* kNotIndirect = "its counts are needed here";
    const char* why_counts = ""; // what for
    // Between a picture that is newer on the graphics card and other memory, or two of them, or memory that work there still writes or
    // uses: there. False when none of that is so, or not possible: the caller copies.
    virtual bool CopyRect(const RectCopy& r, AddressSpace& as, std::string& why) { (void)r; (void)as; (void)why; return false; }
    virtual bool CopyBytes(u64 from, u64 to, u64 size, AddressSpace&) { (void)from; (void)to; (void)size; return false; }
    // The same with one word again and again (`size` and `to` in whole words): buffers that are cleared.
    virtual bool FillBytes(u64 to, u64 size, u32 word, AddressSpace& as) { (void)to; (void)size; (void)word; (void)as; return false; }
    const char* why_moved = ""; // why the last CopyRect was left to the processor, for the log
    // The caller is about to write every texel of a picture there: what the renderer has of it need not go to guest memory first.
    virtual void Overwritten(AddressSpace&, u64 address, u64 row_bytes, u32 rows) { (void)address; (void)row_bytes; (void)rows; }
    // Carries out a copy on the device when its source is newer there than in guest memory. False: it has not (the
    // caller copies through guest memory), or, with `why` set, it failed.
    virtual bool Blit(const BlitCall&, AddressSpace&, std::string& why) { (void)why; return false; }
    // The render target of `b`'s format and size that was drawn last, except the one at `other_than`: where it is and how it lies.
    virtual bool LatestPicture(AddressSpace&, BlitSurface& b, u64 other_than) { (void)b; (void)other_than; return false; }
    virtual std::string PictureSizes(AddressSpace&, u32) { return {}; } // the large ones of a format, the newest first (for the log)
    // Clears targets as CLEAR_SURFACE asks. Returns an empty string, or what NEXUS cannot do yet.
    virtual std::string Clear(const ClearCall&, AddressSpace&) { return "this renderer does not clear surfaces"; }
    // Carries out the draw. Returns an empty string, or what NEXUS cannot do yet (the channel then
    // stops with that gap).
    virtual std::string Draw(const DrawCall& draw, AddressSpace& as) = 0;
    // The device cannot take clip depths from -w to w: the last program before rasterisation makes them 0 to w
    // (kHalveDepth in its position swizzle).
    // A shader cache whose programs suit this renderer's device (null: any does).
    virtual std::shared_ptr<shader::ShaderCache> NewShaderCache() { return nullptr; }
    virtual bool HalvesDepth() const { return false; }
    virtual bool HasGeometryPrograms() const { return false; }
    virtual bool HasMeshPrograms() const { return false; }
    // Why a texture (its header's eight words) cannot be sampled in this way; empty: it can.
    virtual std::string TextureProblem(const u32 tic[8], const shader::ir::TexBinding& use) { (void)tic; (void)use; return {}; }
    // What the last Draw or Dispatch put zeros for, for the user to be told of once; the caller empties it.
    std::atomic<u64> counts_on_card{0}, counts_read{0}; // draws whose counts were not read here (Engine::TakeFromCard); and those where they had to be
    std::vector<std::string> notices;
    // A counter's report, and CLEAR_REPORT_VALUE (named by its SET_REPORT_SEMAPHORE_D number). An empty
    // string, or what NEXUS cannot count.
    virtual std::string Report(const ReportCall&, AddressSpace&) { return "this renderer has no counters"; }
    virtual std::string ClearCounter(u32 report) { (void)report; return "this renderer has no counters"; }
    // Writes results the renderer still holds (render targets newer than guest memory) to guest
    // memory. Called at the GPU's synchronisation points: semaphore releases, syncpoint increments
    // and the end of a submission's work.
    virtual std::string Flush(AddressSpace& as) { (void)as; return {}; }
    // Before something that says "this far" (a semaphore's release, a syncpoint's increment), each of which then goes through
    // Later: as Flush, but the device may still be at work.
    // `last`: nothing more comes for now. Otherwise the renderer may keep the work a moment, so that signals close to each other
    // (a game can have hundreds in a picture) go to the device together; Holds: it does so.
    virtual std::string Submit(AddressSpace& as, bool last) { (void)last; return Flush(as); }
    virtual bool Holds() const { return false; }
    // Takes `f`, which writes `bytes` at `address` (none: it writes no guest memory), and runs it when the work before it is
    // done, in order. False: that is now, and the caller does it.
    // `value`: what it will be there, when that is a number that is known.
    virtual bool Later(AddressSpace& as, u64 address, u32 bytes, std::function<void()> f, const u64* value = nullptr) { (void)as; (void)address; (void)bytes; (void)f; (void)value; return false; }
    // The last number that is still to be written to exactly this place, by a release before now: false when there is none, or it is not known.
    virtual bool ToCome(const AddressSpace& as, u64 address, u32 bytes, u64& value) const { (void)as; (void)address; (void)bytes; (void)value; return false; }
    // Memory with the values of signals and reports that are still to come there in it, for work of the card's own (a macro, a condition): it goes on
    // in its order and does not wait for them. `samples`: some are counts of samples, which nobody knows yet: those
    // of an earlier picture at the same place, or the first time numbers of which each is another one, so that what hangs on them is drawn. False: nothing is to come there, or something else has to be waited for.
    virtual bool AsItWillBe(AddressSpace& as, u64 address, u32 bytes, void* out, u64 now, bool& samples) { (void)as; (void)address; (void)bytes; (void)out; (void)now; (void)samples; return false; }
    // Runs what Later took and is due; waits for at most `ns`. True: there is more to come.
    virtual bool Poll(u64 ns) { (void)ns; return false; }
};

} // namespace nexus::gpu
