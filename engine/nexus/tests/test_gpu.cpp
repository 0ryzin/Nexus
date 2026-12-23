// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS GPU state: syncpoint fences (with 32-bit wrap-around), GPU address-space reservations and
// mappings, and copies through mappings that span several CPU ranges.
#include <cstdio>
#include <cstring>
#include <memory>

#include "gpu/gpu.h"

using namespace nexus;

static int checks, failures;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL " __VA_ARGS__); std::printf("\n"); } } while (0)

static void SyncpointTests() {
    gpu::Syncpoints s;
    const u32 a = s.Allocate(), b = s.Allocate();
    CHECK(a == 1 && b == 2, "syncpoints allocate from 1 (0 means none)");
    CHECK(s.ReserveIncrements(a, 3) == 3 && s.Value(a) == 0 && !s.Reached(a, 3), "reserved work is not reached yet");
    u32 seen = 0;
    s.on_increment = [&](u32 id, u32 v) { if (id == a) seen = v; };
    s.Increment(a); s.Increment(a); s.Increment(a);
    CHECK(s.Reached(a, 3) && seen == 3 && !s.Reached(a, 4), "fence reached after three increments");
    CHECK(gpu::Syncpoints::ValueReached(2, 0xFFFFFFFEu) && !gpu::Syncpoints::ValueReached(0xFFFFFFFEu, 2), "fences compare across the 32-bit wrap");
    s.Increment(b);
    CHECK(s.Max(b) == 1, "a CPU-side increment raises the max");
    s.Free(a);
    CHECK(s.Allocate() == 1, "a freed syncpoint is reused");
    CHECK(!s.Valid(0) && !s.Valid(gpu::kSyncpointCount), "ids 0 and 192 are invalid");
}

static void AddressSpaceTests() {
    auto cpu = std::make_shared<FlatMemory>(0x10000000, 0x100000);
    gpu::AddressSpace as;
    CHECK(!as.initialized() && as.Reserve(0x20000, 0x20000, 0, false, 0) != 0 && as.big_page_size() == 0x20000, "default layout (128 KiB big pages) before configuration");
    gpu::AddressSpace bad;
    CHECK(!bad.Configure(0x8000, 0x1000000, 0x100000000, 1ull << 40), "big page size must be 64 or 128 KiB");
    CHECK(!bad.Configure(0x10000, 0x1000000, 0x100000000, (1ull << 40) + 0x10000), "range past 40 bits rejected");
    gpu::AddressSpace g;
    CHECK(g.Configure(0x10000, 0x1000000, 0x100000000, 1ull << 40), "configure");
    const u64 r = g.Reserve(0x40000, 0x10000, 0x10000, false, 0);
    CHECK(r == 0x100000000, "first big-page reservation at the split (%llx)", (unsigned long long)r);
    CHECK(g.Reserve(0x40000, 0x10000, 0, true, r + 0x10000) == 0, "fixed reservation overlapping another fails");
    // two CPU ranges mapped back to back inside the reservation
    CHECK(g.Map(cpu, 0x10000000, 0x10000, 0x10000, 0, true, r) == r, "map 1");
    CHECK(g.Map(cpu, 0x10080000, 0x10000, 0x10000, 0, true, r + 0x10000) == r + 0x10000, "map 2");
    u8 pattern[0x100];
    for (int i = 0; i < 0x100; ++i) pattern[i] = static_cast<u8>(i * 7 + 1);
    CHECK(g.Write(r + 0x10000 - 0x80, pattern, sizeof pattern), "write across two mappings");
    u8 back[0x100] = {};
    CHECK(g.Read(r + 0x10000 - 0x80, back, sizeof back) && std::memcmp(back, pattern, sizeof back) == 0, "read back across two mappings");
    u8 c1 = 0, c2 = 0;
    cpu->Read(0x1000FFFF, &c1, 1, Access::Read);
    cpu->Read(0x10080000, &c2, 1, Access::Read);
    CHECK(c1 == pattern[0x7F] && c2 == pattern[0x80], "bytes landed in each CPU range");
    CHECK(!g.Read(r + 0x20000 - 4, back, 8), "read running past the mappings fails");
    u64 base = 0;
    CHECK(g.Find(r + 0x10123, &base) && base == r + 0x10000, "Find gives the mapping base");
    const u64 free_map = g.Map(cpu, 0x10040000, 0x3000, 0x1000, 0, false, 0);
    CHECK(free_map >= 0x1000000 && free_map < 0x100000000, "non-fixed small-page mapping in the small region");
    CHECK(g.Unmap(free_map) && g.Reserve(0x3000, 0x1000, 0, true, free_map) == free_map, "unmapping a free mapping releases its range");
    { // a part of a mapping with another kind (MAP_BUFFER_EX, modify)
        const u64 m = g.Map(cpu, 0x10040000, 0x4000, 0x1000, 0, false, 0);
        u64 at = 0;
        CHECK(m && g.SetKind(m, 0x1000, 0x2000, 0xFE) && g.Find(m)->kind == 0 && g.Find(m + 0x1000)->kind == 0xFE && g.Find(m + 0x2FFF, &at)->kind == 0xFE && at == m + 0x1000 && g.Find(m + 0x3000)->kind == 0, "the middle has the new kind");
        CHECK(g.Write(m + 0xF80, pattern, sizeof pattern) && g.Read(m + 0xF80, back, sizeof back) && !std::memcmp(back, pattern, sizeof back), "and the memory is the same");
        CHECK(g.SetKind(m, 0, 0x4000, 0xDB) && g.Find(m)->kind == 0xDB && g.Find(m + 0x3000)->kind == 0xDB, "the whole again");
        CHECK(!g.SetKind(m, 0x3000, 0x2000, 0) && !g.SetKind(m, ~u64{0xFFF}, 0x1000, 0) && !g.SetKind(m + 0x1000, 0, 0x1000, 0) && !g.SetKind(m, 0x80, 0x1000, 0), "not outside it, nor a part of a part");
        CHECK(!g.Unmap(m + 0x1000) && g.Unmap(m) && !g.Find(m) && !g.Find(m + 0x1000) && !g.Find(m + 0x3FFF), "unmapped as one");
    }
    { // a sparse reservation: holes read as zeros and take writes without keeping them
        const u64 s = g.Reserve(0x40000, 0x10000, 0, false, 0, true);
        u8 zeros[sizeof back] = {};
        std::memset(back, 0xAA, sizeof back);
        CHECK(s && g.Read(s + 0x100, back, sizeof back) && !std::memcmp(back, zeros, sizeof back) && g.Write(s, pattern, sizeof pattern) && g.Read(s, back, sizeof back) && !std::memcmp(back, zeros, sizeof back), "nothing there: zeros");
        CHECK(!g.Read(s + 0x40000 - 4, back, 8), "but not past its end");
        CHECK(g.Remap(s + 0x10000, 0x20000, cpu, 0x10040000, 0xFE) && g.Write(s + 0x10000, pattern, sizeof pattern), "memory in the middle");
        CHECK(g.Read(s + 0x10000 - 0x80, back, sizeof back) && !std::memcmp(back, zeros, 0x80) && !std::memcmp(back + 0x80, pattern, 0x80), "a read across the edge");
        CHECK(!g.Resolve(s, 0x20000) && g.Places(s, 0x40000).size() == 1 && g.Places(s, 0x40000)[0].hi - g.Places(s, 0x40000)[0].lo == 0x20000 && g.Places(s, 0x50000).empty(), "its pieces");
        CHECK(g.Remap(s + 0x20000, 0x10000, cpu, 0x10020000, 0xDB) && g.Places(s, 0x40000).size() == 2 && g.Find(s + 0x10000)->kind == 0xFE && g.Find(s + 0x20000)->kind == 0xDB, "a part changed for other memory");
        CHECK(g.Remap(s + 0x10000, 0x10000, nullptr, 0, 0) && g.Read(s + 0x10000, back, sizeof back) && !std::memcmp(back, zeros, sizeof back), "taken away again");
        CHECK(!g.Remap(r, 0x10000, cpu, 0x10000000, 0) && !g.Remap(s + 0x30000, 0x20000, cpu, 0x10000000, 0) && !g.Remap(s, 0x800, cpu, 0x10000000, 0), "only inside a sparse reservation, in pages");
        u8 mixed[0x2000];
        std::memset(mixed, 0xAA, sizeof mixed);
        CHECK(g.ReadZeros(s, mixed, sizeof mixed) && !g.ReadZeros(s + 0x40000 - 0x1000, mixed, sizeof mixed) && !mixed[0x1FFF], "zeros for what is not mapped at all, and told");
        CHECK(g.Unreserve(s, 0x40000) && !g.Read(s, back, 4), "and all of it gone");
    }
    CHECK(g.Unreserve(r, 0x40000) && !g.Find(r), "unreserving removes the mappings inside");
}

int main() {
    SyncpointTests();
    AddressSpaceTests();
    std::printf("gpu: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
