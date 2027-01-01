// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Vulkan renderer (GPU step E2): carries out the 3D engine's draws with the shaders NEXUS's
// compiler made. For each draw it reads the colour targets, vertex streams and constant buffers
// from guest GPU memory, draws with a pipeline built from the 3D engine's registers, and writes the
// colour targets back to guest memory, so the guest sees the pixels where the GPU would have put
// them. State this renderer does not carry out yet (textures, depth and stencil, blending, indexed
// and instanced draws, ...) stops the draw with a gap naming it; nothing is skipped silently.
//
// This first version is deliberately simple: every draw uploads and reads back its targets and
// waits for the GPU. Keeping surfaces on the GPU between draws comes with the texture cache (E3).
// Original NEXUS code.
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <set>
#include <memory>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "gpu/renderer.h"
#include "gpu/gpu.h"
#include "gpu/vk/device.h"
#include "gpu/vk/global_memory.h"
#include "gpu/vk/surfaces.h"
#include "gpu/vk/counters.h"
#include "gpu/vk/masked_clear.h"
#include "gpu/vk/pipelines.h"
#include "gpu/vk/stream_cache.h"
#include "gpu/vk/textures.h"
#include "gpu/vk/texture_pool.h"
#include "gpu/vk/recoder.h"
#include "gpu/vk/rect_mover.h"
#include "gpu/vk/tiler.h"
#include "gpu/vk/scene_log.h"

namespace nexus::gpu::vk {

struct GuestFrame; // gpu/vk/presenter.h

struct CopiedConstants { u64 address = 0, as_id = 0; u32 size = 0, seen = 0; bool watched = false; MemoryStamp stamp; VkDescriptorBufferInfo at{}; };

class VulkanRenderer final : public Renderer, public AccessObserver {
public:
    explicit VulkanRenderer(Device& device) : dev_(device), view_(device), surfaces_(device), masked_clear_(device), textures_(device), streams_(device, surfaces_), counters_(device), pipelines_(device) {
        surfaces_.pending_so_far = [this] { return counters_.ever(); };
        surfaces_.pending = [this](const AddressSpace& as, u64 lo, u64 hi) { return dev_.busy() && counters_.Pending(as, lo, hi); };
        surfaces_.on_dirty = counters_.on_waiting = [this] { ++changes; };
        surfaces_.tiler = &tiler_;
        surfaces_.recoder = &recoder_;
        surfaces_.used_in_place = [this](const AddressSpace::Place& at, bool write) {
            if (!batch_in_place_) uses_.Clear();
            batch_in_place_ = true;
            NoteInPlace(at, write);
        };
    }
    ~VulkanRenderer() override;
    std::string Draw(const DrawCall& draw, AddressSpace& as) override;
    std::string Clear(const ClearCall& clear, AddressSpace& as) override;
    bool Blit(const BlitCall& blit, AddressSpace& as, std::string& why) override;
    bool CopyPieces(u64 from, u64 to, u64 size, AddressSpace& as);
    bool CopyBytes(u64 from, u64 to, u64 size, AddressSpace& as) override;
    bool FillBytes(u64 to, u64 size, u32 word, AddressSpace& as) override;
    u64 constants_reused = 0;
    u64 fills() const { return fills_; }
    u64 byte_copies() const { return byte_copies_; }
    const TexturePool* texture_pool() const { return pool_.get(); }
    u64 recoded() const { return recoder_.recoded; } // levels of textures made into BC
    bool LatestPicture(AddressSpace& as, BlitSurface& b, u64 other_than) override { return surfaces_.Latest(as, b, other_than); }
    std::string PictureSizes(AddressSpace& as, u32 format) override { return surfaces_.Sizes(as, format); }
    u64 blits() const { return blits_; }
    std::string Dispatch(const ComputeCall& call, AddressSpace& as) override;
    void Undescribed() { explained_.clear(); } // (tests)
    bool HalvesDepth() const override { return !dev_.caps().depth_clip_control; }
    bool HasGeometryPrograms() const override { return dev_.caps().geometry; }
    bool HasMeshPrograms() const override { return dev_.caps().mesh; }
    std::shared_ptr<shader::ShaderCache> NewShaderCache() override;
    std::string TextureProblem(const u32 tic[8], const shader::ir::TexBinding& use) override;
    std::string Report(const ReportCall& r, AddressSpace& as) override;
    std::string ClearCounter(u32 report) override { return counters_.Clear(report); }
    std::string Flush(AddressSpace& as) override;
    std::string Submit(AddressSpace& as, bool last) override;
    bool Holds() const override { return holds_; }
    u64 kept_busy() const { return kept_busy_; } // batches that went because the device had nothing to do
    u64 signals_held() const { return signals_held_; } // that did not start a batch of their own
    void Overwritten(AddressSpace& as, u64 address, u64 row_bytes, u32 rows) override { surfaces_.Overwritten(as, address, row_bytes, rows); }
    bool Later(AddressSpace& as, u64 address, u32 bytes, std::function<void()> f, const u64* value) override;
    std::map<u64, u32> compared_; // places that counts of samples were read from while new ones were to come: they have an earlier picture's
    bool AsItWillBe(AddressSpace& as, u64 address, u32 bytes, void* out, u64 now, bool& samples) override;
    bool ToCome(const AddressSpace& as, u64 address, u32 bytes, u64& value) const override { return counters_.ToCome(as, address, bytes, value); }
    bool Poll(u64 ns) override;
    // Why the renderer waited for the device: a synchronisation point, an engine's reads and writes, a change of mappings.
    struct Waits { std::atomic<u64> sync{0}, read{0}, write{0}, map{0}, report{0}; };
    const Waits& waits() const { return why_waited_; }
    bool distrust_tables = false; // (tests: as if every table came out as one colour)
    std::string BackMostFor() const { return surfaces_.BackMostFor(); }
    std::string FilledMost() const { return surfaces_.FilledMost(); }
    std::string WaitedMostFor() const; // the most frequent reasons to wait before a read, for the performance log
    std::atomic<u64> spared{0};        // reads in place that would have waited
    void SetConcurrent(bool on) override { surfaces_.lock = &lock; surfaces_.concurrent = on; }
    bool Untouched(const AddressSpace& as, u64 gpu_addr, u64 size, const u8* host) const override;
    void Mark(AddressSpace& as, u64 gpu_addr, u64 size, MemoryStamp& stamp) override;
    bool CopyRect(const RectCopy& r, AddressSpace& as, std::string& why) override;
    u64 rect_copies() const { return rect_copies_; }
    u64 rect_moves() const { return rect_moves_; }
    bool OnTheCard(AddressSpace& as, u64 address, u64 size) override;
    bool SameCode(AddressSpace& as, u64 gpu_addr, const std::vector<u8>& code, MemoryStamp& stamp) override;
    bool Same(AddressSpace& as, u64 gpu_addr, u64 size, MemoryStamp& stamp) override;
    // AccessObserver: render targets that overlap an engine's access are written back first
    bool BeforeAccess(AddressSpace& as, u64 gpu_addr, u64 size, Kind kind) override;
    void Destroyed(AddressSpace& as) override;
    const SurfaceCache& surface_cache() const { return surfaces_; }
    // The frame at this place in guest memory as an image, when a render target with exactly its layout is newer
    // than guest memory (gpu/vk/presenter.h): fills f's image fields. False: read guest memory.
    bool FindFrame(const GuestMemory& memory, u64 address, GuestFrame& f) const;
    TextureCache& texture_cache() { return textures_; }
    const StreamCache& stream_cache() const { return streams_; }
    // NEXUS_VK_TEXTURE_CACHE=0 turns the texture cache off (every operation uploads its textures)
    void set_texture_cache(bool on) { if (!on) textures_.Clear(); texture_cache_on_ = on; }
    const std::string& last_flush_error() const { return flush_error_; }
    u64 batches() const { return dev_.batches(); }

    u64 draws() const { return draws_; }
    bool fixed_budgets = false; // (tests: the caches' limits stay as they were set)
    u64 left_out() const { return left_out_; } // draws that did not wait for their pipeline (Pipelines::background)
    u64 clears() const { return clears_; }
    u64 dispatches() const { return dispatches_; }
    size_t pipelines() const { return pipelines_.size(); }
    Pipelines& pipeline_cache() { return pipelines_; }
    size_t samplers() const { return samplers_.size(); }
    size_t sampler_limit = 2000; // then all are made anew: a driver may allow 4000 (maxSamplerAllocationCount)
    // guest memory used in place by shaders (when the device can import host memory)
    const GuestMemoryView& guest_view() const { return view_; }
    const Tiler& tiler() const { return tiler_; }
    SceneLog& scene() { return scene_; }

private:
    void Attach(AddressSpace& as);
    static bool Overlapped();
    std::map<std::array<u32, 9>, std::string> texture_problems_; // what TextureProblem found
    bool FlushBatch(std::string& why);
    // Before programs reach guest memory in place: render targets there are written back. After: what they
    // may have written is noted.
    std::string PreparePool(AddressSpace& as, const u32* regs, int sampler_via_header);
    std::string BeforeInPlace(const GlobalWindows& gw, AddressSpace& as);
    void AfterInPlace(const GlobalWindows& gw, const AddressSpace& as);
    bool batch_in_place_ = false; // recorded work that is not done uses guest memory in place (global memory)
    // Where: an engine's own access has to wait for that work only when they touch the same bytes and one writes.
    struct InPlaceUse { // (no place: anywhere)
        AddressSpace::Place at;
        bool write = false;
        u64 batch = 0; // the last one that uses it
        u64 program = 0;
        u64 written = 0; // the last one that writes it: who only reads need not wait for those that read it after that
        u64 Until(bool writes_only) const { return writes_only ? written : batch; }
    };
    // Vertices and constants that work before this operation, not known to have ended, writes in place: they are read in place as
    // well, instead of waiting for that work to copy them. False: the usual way.
    bool CopyDepth(const BlitCall& b, AddressSpace& as, std::string& why); // a depth target as it is, to another one
    u64 rect_copies_ = 0;
    bool CopyDrawnRect(const RectCopy& r, AddressSpace& as, std::string& why); // from or into the image of a target
    bool MoveRect(const RectCopy& r, AddressSpace& as, std::string& why);      // between memory that the graphics card writes or uses
    bool MoveInPieces(const RectCopy& r, u64 from_lo, u64 from_hi, u64 to_lo, u64 to_hi, AddressSpace& as, std::string& why);
    u64 fills_ = 0;
    void CopiedTo(AddressSpace& as, u64 to, u64 size, const AddressSpace::Place& out);
    static u64 Mapped(const AddressSpace& as, u64 address, u64 limit);
    bool ReadDirectly(AddressSpace& as, u64 address, u64 size, VkBuffer& buffer, VkDeviceSize& offset); // by the device, wherever the newest bytes are
    CopiedConstants* Copied(AddressSpace& as, u64 address, u32 size, bool& there);
    std::unordered_map<u64, CopiedConstants> copied_;
    u64 copied_batch_ = ~u64{0};
    bool ReadInPlace(AddressSpace& as, u64 address, u64 size, VkBuffer& buffer, VkDeviceSize& offset);
    // Storage images in the graphics card's memory (SurfaceCache::Mirror): their records get its addresses. For all programs
    // of an operation at once, since images can overlap.
    struct ImageRecordsOf { const shader::CompiledShader* shader; std::vector<u32>* words; };
    std::string MirrorImages(const std::vector<ImageRecordsOf>& of, AddressSpace& as, GlobalWindows& gw);
    // The same for buffers of a known size that programs read or write by pointers (GlobalWindows::Reach): which ones it is worth for,
    // and the records that tell each program where its buffers are (SpirvResult::global_hints).
    void ChooseBuffers(GlobalWindows& gw, AddressSpace& as, std::vector<GlobalWindows::Reach*>& out);
    void FillHints(const shader::CompiledShader& sh, const GlobalWindows& gw, std::vector<u32>& words) const;
    struct BufferUse { u32 uses = 0, fills = 0; u64 not_before = 0; };
    std::map<std::pair<u64, u64>, BufferUse> buffer_uses_; // by address and size
    u64 buffer_turn_ = 0;
    struct LookedAt { u64 size = 0, until = 0; u32 times = 0; };
    std::map<u64, LookedAt> looked_at_; // by address: written by programs and read by the processor (SurfaceCache::looked_at)
    std::set<u64> untraced_told_;
    void TellUntraced(const shader::CompiledShader& sh, u64 program);
    std::vector<CachedSurface*> written_mirrors_; // by this operation
    void WroteMirrors();
    std::vector<AddressSpace::Place> read_in_place_; // of this operation; noted once it is recorded
    u64 program_ = 0;                                // the operation's (the pixel program, or the vertex program), for the reasons
    const char* reading_ = kCommands;                // what the renderer reads now
    static constexpr const char* kCommands = "commands, programs and copies";
    struct Reading { // (what is read next, until the operation ends)
        VulkanRenderer& r;
        ~Reading() { r.reading_ = kCommands; }
    };
    mutable std::mutex waited_lock_;
    struct Waited { u64 times = 0, ns = 0; std::string first; };
    std::map<std::tuple<std::string, u64, bool>, Waited> waited_for_; // what was read, the program that wrote, whether anywhere
    Waited* waited_last_ = nullptr;
    // Programs whose results the processor looks at: they go on their way at once, so that it waits for less.
    struct Awaited { u32 launches = 0, waits = 0; };
    std::map<u64, Awaited> awaited_;
    u64 byte_copies_ = 0;
    struct InPlaceUses { // of batches not known to have ended
        std::vector<InPlaceUse> list;
        InPlaceUse anywhere[2]; // reads, writes that can be anywhere (batch 0: none)
        Footprint all, writes;
        std::map<std::tuple<const void*, u64, u64>, size_t> by_place;
        size_t limit = 256;
        static std::tuple<const void*, u64, u64> Key(const AddressSpace::Place& p) { return {p.memory, p.lo, p.hi}; }
        void Clear();
        void Print(const InPlaceUse& u, bool on);
        void Forget(u64 done);
        // A use (a write) of what `at` covers, or of anywhere, in a batch after `done`.
        const InPlaceUse* Over(const AddressSpace::Place& at, bool writes_only, u64 done) const;
    } uses_;
    Waits why_waited_;
    bool HoldOn() const { return std::chrono::steady_clock::now() - kicked_ < std::chrono::microseconds(1000); }
    std::string KeepBusy(AddressSpace& as);
    u32 since_looked_ = 0;
    u64 kept_busy_ = 0;
    bool holds_ = false; // signals wait in the open batch
    std::chrono::steady_clock::time_point kicked_{};
    u64 signals_held_ = 0;
    bool signalling_ = false; // a signal is being written: what it says is done is not looked for
    std::string AfterWork(AddressSpace& as);
    void NoteInPlace(const AddressSpace::Place& at, bool write);
    const InPlaceUse* UseOver(const AddressSpace& as, u64 gpu_addr, u64 size, bool writes_only) const; // work on its way that uses some of it
    bool InTheWay(const AddressSpace& as, u64 gpu_addr, u64 size, Kind kind);
    Device& dev_;
    GuestMemoryView view_;
    Tiler tiler_{dev_, view_};
    RectMover mover_{dev_};
    Recoder recoder_{dev_};
    u64 rect_moves_ = 0;
    u32 small_moves_ = 0; // since the last submission, of a few words
    SceneLog scene_{dev_};
    std::map<u64, u32> tables_; // LogTable: how often each program's volumes were told
    // A table of colours that came out as one colour is worked out on the processor (gpu/vk/table_run.h).
    std::string MendTable(const DrawCall& d, const SurfaceSet& surf, AddressSpace& as);
    std::map<u64, bool> table_right_;                        // by program: whether what the graphics card drew was a table
    std::map<u64, std::vector<u8>> mended_;                  // by program and constants
    std::string ConstantsOf(const DrawCall& d, AddressSpace& as);
    // A draw that the report explains covers nothing on the card though the processor finds it in the picture: it is drawn again
    // (nothing is written) with parts of its state off, which says what loses it (Explain).
    struct Trial { bool on = false, no_cull = false, clamp = false, bare = false; u64 samples = 0; } trial_;
    std::string LookForLoss(const DrawCall& d, AddressSpace& as, bool inside, bool negative_one_to_one, bool depth_used);
    bool clamp_all_ = false; // depths are not clipped where nothing else uses them: this device lost such draws (LookForLoss)
    std::set<u64> explained_; // draws whose constants the report has
    void LogTable(const DrawCall& d, const SurfaceSet& surf, const TextureSet& textures, AddressSpace& as);
    void LogDispatch(const ComputeCall& c, const std::vector<u32>& images, const std::string& textures, AddressSpace& as);
    void TileImages(const ComputeCall& c, const std::vector<u32>& images, AddressSpace& as);
    SurfaceCache surfaces_;
    MaskedClear masked_clear_;
    TextureCache textures_; // sampled textures kept between operations (gpu/vk/textures.h)
    StreamCache streams_;   // vertex and index buffers kept between draws (gpu/vk/stream_cache.h)
    Counters counters_;
    bool texture_cache_on_ = TextureCacheDefault();
    static bool TextureCacheDefault();
    std::set<AddressSpace*> observed_;
    std::string flush_error_;
    Pipelines pipelines_;
    void TrimSamplers();
    std::map<std::vector<u32>, VkSampler> samplers_; // by TSC words and image type
    std::unique_ptr<TexturePool> pool_; // made when a program needs it
    static std::vector<u32> TargetsOf(const SurfaceSet& s); // GraphicsState::targets
    int face_pass_ = 0; // a draw whose two sides are filled in different ways: 1 its front faces, 2 its back faces
    std::chrono::steady_clock::time_point budget_looked_{};
    u64 blits_ = 0, draws_ = 0, left_out_ = 0, clears_ = 0, dispatches_ = 0;
};

} // namespace nexus::gpu::vk
