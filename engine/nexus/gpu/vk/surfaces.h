// SPDX-License-Identifier: GPL-3.0-or-later
// Render targets: colour targets (SET_COLOR_TARGET_*, chosen by SET_CT_SELECT) and the
// depth/stencil target (SET_ZT_*), kept as Vulkan images between operations. Original NEXUS code;
// register sources in surfaces.cpp.
//
// The surface cache (since 16 Dec 2026). A guest surface (address space, address, kind, format,
// size and layout) keeps one Vulkan image across draws and clears. What NEXUS knows of the guest
// bytes is kept as a shadow copy:
// - a surface that is not dirty is compared byte for byte with guest memory when it is used, and
//   uploaded only when they differ. Where guest memory can be watched (GuestMemory::Watch) the
//   comparison is only made when something was written there since the last one;
// - after a draw or clear the surface is dirty: the image is newer than guest memory. Where guest
//   memory can hold pages (GuestMemory::Hold), it stays so for as long as nobody looks: the first
//   access by the CPU, a service or a GPU engine, through any mapping, writes it back first. Without
//   that it is written back at the GPU's synchronisation points (semaphore releases, syncpoint
//   increments, the end of a submission's work), after which the console's CPU may look, and before any
//   GPU engine or the renderer itself reads or writes overlapping guest memory (the address space's
//   access hook, gpu/gpu.h).
// - Two surfaces at overlapping addresses (another format or size) stay correct: using one reads
//   guest memory, which first writes back the other if it is dirty, and the comparison then sees
//   the change.
// - A texture over a dirty surface is copied from its image on the device (gpu/vk/textures.h).
#pragma once

#include <algorithm>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <memory>
#include <string>
#include <vector>

#include "gpu/footprint.h"
#include "gpu/block_linear.h"
#include "gpu/gpu.h"
#include "gpu/renderer.h"
#include "gpu/vk/device.h"
#include "gpu/vk/device_pool.h"
#include "gpu/vk/ms_copy.h"


namespace nexus::gpu::vk {

// The layers of a target: an array (each layer a whole block-linear surface, `stride` bytes apart; the
// bytes between them, other mip levels for example, are not the target's), or the slices of a volume
// (one surface with depth).
struct SurfaceLayers {
    u32 count = 1;
    u64 stride = 0;
    bool volume = false;
    u32 first_slice = 0;
    u32 chunks() const { return volume ? 1 : count; } // separate guest ranges
    bool operator==(const SurfaceLayers&) const = default;
};

struct ColorSurface {
    u32 index = 0;           // colour target number (SET_COLOR_TARGET_*(index))
    u32 location = 0;        // the pixel program's output: the position in the CT_SELECT list
    u64 address = 0;
    u32 nv_format = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
    bool integer = false;
    u32 bpp = 0, width = 0, height = 0;
    bool pitch = false;
    u32 pitch_bytes = 0;
    BlockLinear bl;
    SurfaceLayers layers;
    u64 ChunkBytes() const { return pitch ? u64{pitch_bytes} * height : bl.used(); }
    bool operator==(const ColorSurface&) const = default;
};

// Depth formats: the guest packs depth and stencil in one word; Vulkan keeps them as two aspects.
enum class DepthLayout : u8 {
    Z16,      // 16-bit unorm depth
    ZF32,     // 32-bit float depth
    S8Z24,    // depth 23:0, stencil 31:24
    Z24S8,    // depth 31:8, stencil 7:0
    X8Z24,    // depth 23:0, bits 31:24 unused (kept)
    S8,       // stencil only; the Vulkan image has a depth of 0 beside it that nothing uses
    ZF32X24S8, // 32-bit float depth, then stencil in the second word's bits 7:0 (31:8 unused, kept)
};

struct DepthSurface {
    u64 address = 0;
    u32 nv_format = 0;
    DepthLayout layout = DepthLayout::Z16;
    VkFormat format = VK_FORMAT_UNDEFINED;
    bool stencil = false;    // the Vulkan format has a stencil aspect the guest format fills
    bool z24_as_float = false; // a 24-bit guest depth kept in a 32-bit float image (no D24 on the device)
    bool has_depth() const { return layout != DepthLayout::S8; }
    u32 bpp = 0, width = 0, height = 0;
    BlockLinear bl;
    SurfaceLayers layers;
    u64 ChunkBytes() const { return bl.used(); }
    bool operator==(const DepthSurface&) const = default;
};

// Guest memory that programs may have written in place (storage buffers and images), which nothing else
// notices: the last such ranges, numbered.
class InPlaceWrites {
public:
    // No place: anywhere. `rows`: through a pointer whose buffer has no known end, so that all of its mapping is noted; such a
    // write goes to data in rows, not to pictures in blocks (a program's storage images are noted by themselves).
    // `copied`: by a copy of the game's, which moves code as well.
    void Add(const AddressSpace::Place& p, bool rows = false, bool copied = false) {
        list_.push_back({++now_, p, rows, copied});
        if (p && !rows) recent_.Add(p.lo, p.hi);
        if (list_.size() > size_t{kRecent}) if (const Write& w = list_[list_.size() - 1 - size_t{kRecent}]; w.at && !w.rows) recent_.Remove(w.at.lo, w.at.hi);
        if (list_.size() > 4096) { forgotten_ = list_.front().n; list_.pop_front(); }
    }
    u64 now() const { return now_; }
    // Whether a program lately wrote right there (writes that can be anywhere do not count).
    bool Near(const AddressSpace::Place& p) const {
        if (!recent_.Maybe(p.lo, p.hi)) return false;
        return std::any_of(list_.end() - std::min<std::ptrdiff_t>(static_cast<std::ptrdiff_t>(list_.size()), kRecent), list_.end(), [&p](const Write& w) { return w.at && !w.rows && w.at.Overlaps(p); });
    }
    // Whether [p), a picture in blocks when `blocks`, may have been written after `since` (a value of now()).
    bool Over(const AddressSpace::Place& p, u64 since, bool blocks = false) const {
        if (since < forgotten_) return true;
        for (auto it = list_.rbegin(); it != list_.rend() && it->n > since; ++it) if (!(blocks && it->rows) && (!it->at || it->at.Overlaps(p))) return true;
        return false;
    }
    bool Copied(const AddressSpace::Place& p, u64 since) const {
        if (since < forgotten_) return true;
        for (auto it = list_.rbegin(); it != list_.rend() && it->n > since; ++it) if (it->copied && (!it->at || it->at.Overlaps(p))) return true;
        return false;
    }
private:
    struct Write { u64 n; AddressSpace::Place at; bool rows, copied; };
    static constexpr std::ptrdiff_t kRecent = 256;
    std::deque<Write> list_;
    Footprint recent_; // where the last kRecent of them are
    u64 now_ = 0, forgotten_ = 0;
};
// When a copy of guest bytes was last known to be the same as they are.
struct GuestStamp {
    AddressSpace::Stamp cpu;
    u64 in_place = 0;
};

// The guest memory behind a range that is in several pieces: these, at most kPieces of them: close ones are taken as one, with what is between.
constexpr size_t kPieces = 32;
std::vector<AddressSpace::Place> FewPlaces(const AddressSpace& in, u64 address, u64 size);
// f(place) for the one piece, or for each of them; for an empty place (it can be anywhere) when there is nothing.
template <typename F> void ForPlaces(const AddressSpace& in, u64 address, u64 size, F&& f) {
    if (const AddressSpace::Place p = in.Resolve(address, size)) return f(p);
    const auto pieces = FewPlaces(in, address, size);
    if (pieces.empty()) f(AddressSpace::Place{});
    for (const auto& p : pieces) f(p);
}

// One cached guest surface.
struct CachedSurface {
    u64 id = 0;              // never reused
    u64 writes = 0;          // draws and clears so far
    bool Nowhere() const { return !raw && !place && pieces.empty(); } // no memory is mapped there
    const char* refused = nullptr; // why the card could not write it back itself, for the log
    u64 written_at = 0;      // SurfaceCache::written_ then: the order in which surfaces were last written
    AddressSpace* as = nullptr;
    AddressSpace::Place place; // of all of it, when that is one piece of guest memory
    std::vector<AddressSpace::Place> pieces; // when it is in several: FewPlaces
    u64 placed_at = 0;         // the address space's generation that both are of
    void Locate(const AddressSpace& in); // finds them again when the mappings have changed
    template <typename F> bool AnyPlace(F&& f) const { if (place || pieces.empty()) return f(place); for (const auto& p : pieces) if (f(p)) return true; return false; }
    bool Over(const AddressSpace::Place& p) const { return AnyPlace([&](const AddressSpace::Place& mine) { return !mine || !p || mine.Overlaps(p); }); }
    std::vector<HeldRange> held; // while dirty, where guest memory can hold pages
    GuestStamp stamp;        // of `shadow`
    bool is_depth = false;
    ColorSurface color;
    DepthSurface depth;
    u64 as_id = 0, address = 0;
    SurfaceLayers layers;
    u64 chunk_bytes = 0;     // of one guest range; there are layers.chunks() of them, layers.stride apart
    u64 bytes = 0;           // from the first byte to the last
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageAspectFlags aspect = 0;
    u32 width = 0, height = 0;
    VkImage image = VK_NULL_HANDLE;
    ImageMemory memory;
    std::map<std::pair<u32, u32>, VkImageView> views; // attachment views by (first layer, layers)
    VkDeviceSize image_size = 0;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    // Multisampled surfaces: `width` x `height` count the guest's texels (one per sample); the image
    // has width >> x_log2 pixels a row. `flat` is the single-sample image the buffer copies use, and
    // the samples move between the two (gpu/vk/ms_copy.h).
    SampleCell cell;
    SampleKind kind = SampleKind::Float;
    VkImage flat = VK_NULL_HANDLE;
    ImageMemory flat_memory;
    std::vector<SampleCopier::Side> ms_side, flat_side; // by layer
    std::vector<u8> shadow;  // the guest ranges, one after another, as NEXUS last uploaded or wrote back (empty: the device did, see tiler.h)
    bool known = false;      // the image was made from them
    bool dirty = false;      // the image is newer than guest memory
    u64 last_use = 0;
    // during one operation
    bool upload = false;
    u64 device_address = 0;  // the upload comes from guest memory in place (Tiler::Address)
    // A mirror (SurfaceCache::Mirror) has no image: `mirror` holds the bytes of guest memory as they lie there.
    bool raw = false;
    bool buffer = false; // it was used as a buffer: pointers of unknown reach can go there as well (InPlaceWrites::Add, `rows`)
    DevicePool::Piece mirror;
    // What programs wrote into it since it became dirty: one picture (its layout), or kMixed. Beside the rows of a picture is nothing of it.
    static constexpr u64 kMixed = ~u64{0};
    u64 shape = kMixed, writes_shape = kMixed;
    static u64 Shape(const BlockLinear& b) { return u64{b.width_bytes} | u64{b.height} << 24 | u64{b.depth} << 40 | u64{b.block_height_log2} << 54 | u64{b.block_depth_log2} << 58; }
    VkDeviceSize staging_offset = 0, stencil_offset = 0;
};

class Tiler;
class Recoder;

class SurfaceCache final : public DeviceHolder {
public:
    explicit SurfaceCache(Device& dev) : dev_(dev), copier_(dev) {}
    SampleCopier& copier() { return copier_; }
    void set_budget(u64 b) { budget_ = b; }
    u64 image_bytes() const { return image_bytes_; }
    ~SurfaceCache() override;
    SurfaceCache(const SurfaceCache&) = delete;
    SurfaceCache& operator=(const SurfaceCache&) = delete;

    // The cached surface for a description in address space `as_id`, created when new.
    std::string Get(AddressSpace& as, const ColorSurface& c, SampleCell cell, CachedSurface*& out);
    std::string Get(AddressSpace& as, const DepthSurface& z, SampleCell cell, CachedSurface*& out);
    // The volume of which `c` is one slice, drawn by itself: its slices then share one image, `slice` of which is meant. (Ocarina of
    // Time fills its tables of light so, a draw for each slice.)
    bool SliceOf(const AddressSpace& as, ColorSurface& c, u32& slice);
    // A framebuffer for `pass` over layers [first, first + count) of the surfaces (cached).
    std::string Framebuffer(VkRenderPass pass, const std::vector<CachedSurface*>& s, u32 w, u32 h, u32 first, u32 count, VkFramebuffer& out);
    // Guest memory [address, address + size) that programs use as storage images, in the graphics card's own memory, in the guest's
    // layout: reading and writing it across the bus takes tens of times as long. It holds the newest bytes afterwards.
    // Like a render target it is dirty once a program wrote it (WroteMirror), and goes back when somebody looks at that memory.
    // `by_device`: the device copies what is in guest memory, whoever wrote it (it could as well have used it there).
    std::string Mirror(AddressSpace& as, u64 address, u64 size, CachedSurface*& out, bool by_device = false);
    void WroteMirror(CachedSurface* s);
    void Uses(CachedSurface* mirror) { mirror->last_use = serial_; } // this operation: it stays
    // The mirror that alone has the newest bytes of a piece of guest memory, or null: they are in guest memory, or in an image.
    CachedSurface* NewestMirror(const AddressSpace& as, u64 address, u64 size) const;
    // Whether anything but mirrors is newer than guest memory over a place.
    bool OnlyMirrors(const AddressSpace::Place& p) const { if (!MaybeDirty(p)) return true; const auto over = DirtyOver(p); return std::all_of(over.begin(), over.end(), [](const CachedSurface* s) { return s->raw; }); }
    // A target is about to become the newest of all of its memory: mirrors that have nothing but what is in its image are void, others go back
    // to guest memory first.
    std::string Supersede(AddressSpace& as, const CachedSurface& by);
    u64 mirrored = 0, mirror_uploads = 0; // uses of mirrors; how often one was filled
    // Writes back the dirty surfaces of `as` that overlap [lo, hi) (all of them by default).
    std::string Flush(AddressSpace& as, u64 lo = 0, u64 hi = ~u64{0});
    // A synchronisation point: writes back the dirty surfaces of `as` that guest memory does not hold.
    std::string Synchronise(AddressSpace& as);
    // Writes back the dirty surfaces over a place, whatever address they were drawn through.
    // For work in `as` that uses guest memory in place: what can be is written as part of the recorded work, without waiting.
    // `rows`: as InPlaceWrites::Add; targets in blocks stay as they are.
    std::string FlushPlace(const AddressSpace::Place& p, AddressSpace* as = nullptr, bool rows = false);
    Tiler* tiler = nullptr;
    Recoder* recoder = nullptr; // for the textures
    std::function<void(const AddressSpace::Place&, bool write)> used_in_place; // told what the recorded work does there
    u64 TileAddress(AddressSpace& as, const CachedSurface& s); // for that; 0: through the host
    bool Tiled(const CachedSurface& s) const; // whether the tiler can move it
    void BeforeHeldAccess(const u8* host, u64 size) override;
    // Why a write-back made for someone else's access failed (once), or empty.
    std::string TakeError() { std::string e; e.swap(late_error_); return e; }
    // For memory in several pieces: nothing newer on the device over any of them, nothing written since `stamp`.
    bool Quiet(AddressSpace& as, u64 address, u64 size, const std::vector<AddressSpace::Place>& pieces, GuestStamp& stamp, bool blocks = false) const {
        if (pieces.empty() || !stamp.cpu.valid) return false;
        for (const auto& p : pieces) if (!OnlyMirrors(p) || in_place.Over(p, stamp.in_place, blocks)) return false;
        return Unchanged(as, address, size, pieces[0], stamp, blocks); // (it looks at all of the memory, and at the first piece once more)
    }
    // The dirty surfaces over a place, other than `except`.
    std::vector<CachedSurface*> DirtyOver(const AddressSpace::Place& p, const CachedSurface* except = nullptr) const;
    // Whether guest bytes last known at `stamp` are still the same (false: they must be compared), and
    // stamping them now.
    bool Unchanged(AddressSpace& as, u64 address, u64 size, const AddressSpace::Place& p, GuestStamp& stamp, bool blocks = false) const;
    void Stamp(AddressSpace& as, u64 address, u64 size, GuestStamp& stamp) const;
    InPlaceWrites in_place;
    bool concurrent = false; // guest cores run while the renderer does:
    WorkLock* lock = nullptr; // what they take to get their pages back
    // Results still to be written to guest memory by recorded work (counters); set by the renderer.
    std::function<bool(const AddressSpace&, u64, u64)> pending;
    std::function<u64()> pending_so_far; // how many there have been: the same number, none has come
    // All that can make a texture's image old, anywhere: nothing of it moved since a texture was looked at, it is as it was. (The
    // looks at each texture of each draw were a third of the work for a draw, and most draws follow others that changed nothing.)
    struct News {
        const GuestMemory* memory = nullptr;
        u64 space = 0, maps = 0, writes = 0, dirty = 0, in_place = 0, pending = 0;
        bool operator==(const News&) const = default;
    };
    News Now(const AddressSpace& as, const GuestMemory* memory) const { // (the memory's writes first: one from now on is news)
        return {memory, as.generation(), memory->MapGeneration(), GuestWriteSerial().load(), became_dirty_ + left_, in_place.now(), pending_so_far ? pending_so_far() : 0};
    }
    // The dirty colour surface with one of whose layers a surface of the 2D engine coincides, or null.
    CachedSurface* FindDirty(const AddressSpace& as, const BlitSurface& b, u32& layer) const;
    // The dirty colour surface that a block-linear side of the copy engine's lies in, or null; `slice`: the layer of its image, or its slice.
    CachedSurface* FindDirty(const AddressSpace& as, const RectSide& r, u32 row_bytes, u32 rows, u32& slice) const;
    // The depth surface that the 2D engine's surface is, dirty or not, or null.
    CachedSurface* FindDepth(const AddressSpace& as, const BlitSurface& b) const;
    bool Latest(const AddressSpace& as, BlitSurface& b, u64 other_than) const; // Renderer::LatestPicture
    std::string Sizes(const AddressSpace& as, u32 format) const; // Renderer::PictureSizes
    // The picture at `address` gets new texels, all of them, from the processor: what is only in its image is not needed any more.
    void Overwritten(const AddressSpace& as, u64 address, u64 row_bytes, u32 rows);
    CachedSurface* Under(const AddressSpace& as, u64 address, u64 row_bytes, u32 rows) const; // which one that is (none: null)
    u64 overwritten = 0;
    bool any_dirty() const { return !dirty_.empty(); }
    bool MaybeDirty(u64 address, u64 size) const { return dirty_at_.Maybe(address, address + size); } // by the address it was drawn through
    bool Untouched(const AddressSpace::Place& p, u64 gpu_addr, const u8* host, u64 size) const; // nothing newer than guest memory is on the card, or on its way
    std::function<void()> on_dirty; // a surface has become newer than guest memory
    bool MaybeDirty(const AddressSpace::Place& p) const { return !dirty_.empty() && (placeless_ || !p || dirty_in_.Maybe(p.lo, p.hi)); }
    bool flushing() const { return flushing_; }
    // Drops every surface of an address space that is going away (dirty ones are lost with it).
    void Forget(u64 as_id);
    // Starts an operation: surfaces used from here on are kept from eviction until the next one.
    void BeginOperation() { ++serial_; }
    // Evicts the least recently used clean surfaces while the images exceed the budget.
    void Trim();

    struct Stats {
        u64 created = 0, reused = 0;          // Get: new images, cache hits
        u64 uploads = 0, unchanged = 0;       // clean surfaces whose guest bytes differed / matched
        u64 write_backs = 0, flushes = 0, readback_buffers = 0;     // surfaces written back; Flush calls that wrote any
        u64 through_host = 0;                 // of the write-backs: those the processor did, which waits for the card
        u64 evictions = 0;
        u64 watched = 0;                      // clean surfaces known to be unchanged without a comparison
        u64 holds = 0;                        // dirty surfaces whose guest pages were held
        u64 copies = 0;                       // surfaces copied to textures on the device
        size_t surfaces = 0;
        u64 image_bytes = 0;
    };
    Stats stats() const;
    void MarkDirty(CachedSurface* s);
    void CountWatched() { ++stats_.watched; }
    void CountCopy() { ++stats_.copies; }
    void CountCompare(bool changed) { changed ? ++stats_.uploads : ++stats_.unchanged; }

    u64 budget_ = u64{1} << 30; // image memory kept for clean surfaces

private:
    std::string Create(CachedSurface& s);
    std::string MakeView(VkImage image, VkFormat format, VkImageAspectFlags aspect, u32 first, u32 count, VkImageView& out);
public:
    // Why pictures and buffers go back to the guest's memory through the processor, which waits for all the card's work each time.
    struct Because {
        SurfaceCache& c;
        const char* const before;
        // `processor`: 1 it reads, 2 it writes there
        Because(SurfaceCache& s, const char* why, int processor = 0) : c(s), before(s.because_) { if (!before) c.because_ = why, c.processor_ = processor; } // (the outermost)
        ~Because() { if (!before) c.because_ = nullptr, c.processor_ = 0; }
        void Now(const char* why) { if (!before) c.because_ = why; } // (more exactly)
        Because(const Because&) = delete;
        Because& operator=(const Because&) = delete;
    };
    std::string BackMostFor() const;
    std::string FilledMost() const; // what was brought into the card's memory for programs, for the log
    // Before a batch goes: the images that the game's own code reads in every picture are copied to its memory by the batch itself.
    // Whoever looks at one then waits for that batch at most, and mostly for nothing: the copy was asked for when it was read, the
    // graphics card stopped, and the copy made by the processor (9 times a picture in Final Fantasy Resonance).
    std::string SendAhead(AddressSpace& as);
    u64 sent_ahead = 0, no_longer_sent = 0;
    u64 unheld = 0; // written back through the host because their pages could not be held
    static constexpr u32 kSendBefore = 200, kGuesses = 12, kKeepToSee = 48; static constexpr u64 kSmall = u64{64} << 10; // times one is sent before it is kept once, and turns to wait for a reader
    // Buffers that programs write and the processor then read a part of: better left in the guest's memory. Taken by the renderer.
    std::vector<std::pair<u64, u64>> looked_at;
private:
    const char* because_ = nullptr;
    int processor_ = 0;
    struct Back { u64 times = 0, ns = 0, bytes = 0; std::string first; };
    std::map<std::pair<std::string, const char*>, Back> backs_;
    struct Filled { u32 times = 0; u64 bytes = 0; bool buffer = false, near = false; };
    std::map<u64, Filled> filled_; // by address
    mutable std::mutex backs_lock_;
    std::string WriteBack(const std::vector<CachedSurface*>& list);
    std::string WriteInPlace(AddressSpace& as, std::vector<CachedSurface*>& list, bool ahead = false); // takes the ones it wrote out of `list`
    void Clean(CachedSurface* s); // no longer dirty, no longer held
    std::string Get(std::vector<u64> key, CachedSurface&& fresh, CachedSurface*& out);
    void DestroySurface(CachedSurface& s);
    Device& dev_;
    SampleCopier copier_;
    std::map<std::vector<u64>, std::unique_ptr<CachedSurface>> surfaces_;
    std::map<std::vector<u64>, VkFramebuffer> framebuffers_; // (pass, views..., w, h, layers)
    std::vector<CachedSurface*> dirty_;
    struct Span { u64 lo, hi, as_id; CachedSurface* s; };
    std::vector<Span> dirty_spans_; // the same, by address, to be looked through
    u64 became_dirty_ = 0; // how often one did
    u64 left_ = 0;         // how often one was cleaned or went
public:
    // The targets that the last operation drew to. The next one with the same has them at once, while all of them are newer than the memory.
    struct Last {
        u64 as_id = 0, left = 0;
        VkRenderPass pass = VK_NULL_HANDLE;
        std::vector<ColorSurface> colors;
        DepthSurface depth;
        bool has_depth = false;
        SampleCell cell;
        u32 width = 0, height = 0, layers = 0, selected = 0, count = 0;
        std::vector<CachedSurface*> color_surfaces;
        CachedSurface* depth_surface = nullptr;
        u32 first_layer = 0;
        VkFramebuffer framebuffer = VK_NULL_HANDLE;
    } last;
    bool StillThere(const Last& l) const { return l.pass && l.left == left_; }
    void Remember(Last&& l) { l.left = left_; last = std::move(l); }
    void UsedAgain(CachedSurface* s) { s->last_use = serial_; ++stats_.reused; }
    // `f` with every dirty surface over `p`, until it says false; whether it never did. (DirtyOver without a list.)
    template <typename F> bool EachDirtyOver(const AddressSpace::Place& p, F&& f) const {
        if (!MaybeDirty(p)) return true;
        for (const auto& [at, s] : dirty_places_) if (at && p ? at.Overlaps(p) : s->Over(p)) if (!f(s)) return false;
        return true;
    }

private:
    std::vector<std::pair<AddressSpace::Place, CachedSurface*>> dirty_places_; // the same, to be looked through (thousands of times in a picture)
    // Where those are: by the address they were drawn through, and by their place in memory (`placeless_`: how many have none)
    Footprint dirty_at_, dirty_in_;
    u32 placeless_ = 0;
    DevicePool pool_{dev_};
    std::vector<std::unique_ptr<CachedSurface>> mirrors_;
    void DropMirror(CachedSurface* s);
    u64 written_ = 0;
    std::string late_error_;
    struct Leaving { std::shared_ptr<std::vector<HeldRange>> held; u64 batch = 0; };
    struct Wanted { u32 times = 0, sent = 0; u64 turn = 0, kept_since = 0; bool nobody = false; };
    std::unordered_map<u64, Wanted> wanted_; // by address: images that the processor looked at after programs had written them
    u64 turn_ = 0;
    struct Volume { u64 as, address, kind, size, used; };
    std::vector<Volume> volumes_; // the last ones that were drawn a slice at a time
    std::vector<Leaving> leaving_; // pages whose newer bytes recorded work is still to write
    u64 serial_ = 0, next_id_ = 0, image_bytes_ = 0;
    bool flushing_ = false;
    Device::Buffer readback_; // where pictures come back
    Stats stats_;
};

// The layout of a surface's image between operations, its access and its stages there.
VkImageLayout SurfaceLayout(const CachedSurface& s);
VkAccessFlags SurfaceAccess(const CachedSurface& s);
VkPipelineStageFlags SurfaceStages(const CachedSurface& s);

// The render targets of one draw or clear.
class SurfaceSet {
public:
    SurfaceSet(Device& dev, SurfaceCache& cache) : dev_(dev), cache_(cache) {}
    ~SurfaceSet() { Destroy(); }
    SurfaceSet(const SurfaceSet&) = delete;
    SurfaceSet& operator=(const SurfaceSet&) = delete;

    // Reads the targets the registers describe: colour targets at the CT_SELECT positions in
    // `positions` (all of them when empty and `all_colors`), and the depth target when `depth`.
    std::string Read(const u32* regs, bool all_colors, const std::vector<u32>& positions, bool depth);
    // The layers the framebuffer covers (after Read, before Acquire; at first all of them).
    void SelectLayers(u32 first, u32 count) { first_layer = first; layer_count = count; }
    // Finds the cached images, compares clean ones with guest memory and stages the ones that
    // changed, and gets the framebuffer for `render_pass`.
    std::string Acquire(AddressSpace& as, VkRenderPass render_pass);
    std::vector<std::string> notices; // what was done without (Renderer::notices)
    std::string RecordUpload(VkCommandBuffer cmd);   // changed surfaces uploaded; every surface ready to render to
    std::vector<CachedSurface*> targets() const { auto t = color_surfaces_; if (depth_surface_) t.push_back(depth_surface_); return t; }
    void Written();                           // after the operation: the targets are dirty
    void Destroy();

    std::vector<ColorSurface> colors;        // without the positions that have no target (format 0, DISABLED)
    u32 locations = 0;                       // positions in the CT_SELECT list that were read, those included
    bool has_depth = false;
    DepthSurface depth;
    SampleCell cell;                         // SET_ANTI_ALIAS: samples per pixel of every target
    u32 width = 0, height = 0;               // framebuffer, in pixels: the smallest target
    u32 layers = 1;                          // of the target with the fewest
    u32 first_layer = 0, layer_count = 1;
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
    u64 uploaded_bytes = 0;                  // this operation's uploads

private:
    Device& dev_;
    SurfaceCache& cache_;
    std::vector<CachedSurface*> color_surfaces_;
    CachedSurface* depth_surface_ = nullptr;
    Device::Buffer staging_;
    VkDeviceSize scratch_bytes_ = 0; // of the uploads the device makes from guest memory in place
    bool recorded_ = false;
};

} // namespace nexus::gpu::vk
