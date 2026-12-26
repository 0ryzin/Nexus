// SPDX-License-Identifier: GPL-3.0-or-later
// Vertex and index data kept between draws. Original NEXUS code.
//
// A draw's vertices and indices are copied from guest memory each time (gpu/vk/renderer.cpp). Meshes hardly
// ever change, so where guest memory can be watched (GuestMemory::Watch) a range that is used a second time
// without having been written gets a buffer of its own, and later draws bind that. A range that was written
// goes back to being copied; one that keeps changing (a dynamic buffer) is not watched for a while, since
// watching costs its writer a little. Buffers go when they are not used for long, past `Budget()` bytes.
#pragma once

#include <functional>
#include <map>
#include <string>
#include <tuple>
#include <vector>

#include "common/host_stats.h"
#include "gpu/gpu.h"
#include "gpu/vk/device.h"
#include "gpu/vk/surfaces.h"

namespace nexus::gpu::vk {

class StreamCache {
public:
    StreamCache(Device& dev, SurfaceCache& surfaces) : dev_(dev), surfaces_(surfaces) {}
    ~StreamCache() { Clear(); }
    StreamCache(const StreamCache&) = delete;
    StreamCache& operator=(const StreamCache&) = delete;

    static constexpr u64 kSmallest = 2048; // smaller ranges are not worth looking up
    // Of the computer's memory (Device::Kept): less where there is little of it.
    static u64 Budget() { static const u64 b = [] { const u64 ram = HostStats::Installed(); return ram && ram < u64{12} << 30 ? u64{128} << 20 : u64{384} << 20; }(); return b; }

    // A draw starts: what it is given stays good until the batch it is recorded in has run.
    void BeginOperation();
    // The first `bytes` bytes at `address` in a buffer, or null: copy them for this draw. The bytes must be
    // mapped.
    const Device::Buffer* Vertices(AddressSpace& as, u64 address, u64 bytes) { return Vertices(as, address, bytes, 0, nullptr); }
    // The same for vertices that are kept in another form, which `layout` (not 0) stands for: `make` gives it for so many
    // bytes of the guest's.
    using Make = std::function<std::vector<u8>(const std::vector<u8>& guest)>;
    const Device::Buffer* Vertices(AddressSpace& as, u64 address, u64 bytes, u64 layout, const Make& make);

    // Indices as they are bound: 8-bit ones widened, and the smallest and largest index (lo > hi: none).
    struct Indices { Device::Buffer buffer; i64 lo = INT64_MAX, hi = -1; };
    // Those made from [address, address + bytes) by the last Keep, if nothing was written there since.
    const Indices* Find(AddressSpace& as, u64 address, u64 bytes, u32 index_size, bool restart);
    void Keep(AddressSpace& as, u64 address, u64 bytes, u32 index_size, bool restart, const std::vector<u8>& made, i64 lo, i64 hi);

    void Forget(u64 as_id); // an address space went away
    void Clear();
    u64 reuses = 0, copies = 0; // ranges found in a buffer; ranges copied into one
    size_t entries() const { return entries_.size(); }

private:
    using Key = std::tuple<u64, u64, u64, u64>; // address space, address, bytes of indices (0: vertices; kWide: in another form), index size and restart (or the form)
    static constexpr u64 kWide = ~u64{0};
    struct Entry {
        AddressSpace::Place place;
        u64 bytes = 0;       // the stamp's range; `buffer` holds as many
        GuestStamp stamp;
        Indices kept;        // vertices: only `buffer`
        bool has = false;    // `kept` is valid
        bool ready = false;  // this use found the range unwritten since the one before
        u32 changes = 0;
        u64 quiet_until = 0; // not watched before this use
        u64 last_use = 0;
    };
    Entry& Look(AddressSpace& as, const Key& key, u64 address, u64 bytes, bool& unchanged);
    void Drop(Entry& e);
    void Trim();
    Device& dev_;
    SurfaceCache& surfaces_;
    std::map<Key, Entry> entries_;
    std::vector<Device::Buffer> dropped_; // the operation under way may still use them
    u64 tick_ = 0, trimmed_ = 0, held_ = 0;
};

} // namespace nexus::gpu::vk
