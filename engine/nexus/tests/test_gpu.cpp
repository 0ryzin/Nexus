// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS GPU state: syncpoint fences (with 32-bit wrap-around), GPU address-space reservations and
// mappings, and copies through mappings that span several CPU ranges.
#include <vector>
#include <random>
#include <map>
#include <cstdio>
#include <cstring>
#include <memory>

#include "gpu/gpu.h"
#include "memory/address_space.h"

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
        CHECK(!g.Resolve(s, 0x20000) && g.Places(s, 0x40000).size() == 1 && g.Places(s, 0x40000)[0].hi - g.Places(s, 0x40000)[0].lo == 0x20000 && g.Places(s, 0x50000).size() == 1, "its pieces");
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

// "Nothing changed there" is answered by groups of pages and by where mappings changed: compared with looking at every page.
void Quiet() {
    using nexus::mem::PermRW;
    auto m = std::make_shared<nexus::mem::AddressSpace>(39);
    constexpr u64 kAt = 0x1000'0000, kSize = 16 << 20, kGpu = 0x1'0000'0000;
    m->MapNew(kAt, kSize, PermRW);                         // one block
    for (u64 k = 0; k < 64; ++k) m->MapNew(kAt + kSize + k * 0x3000, 0x3000, PermRW); // many small ones behind it
    const u64 all = kSize + 64 * 0x3000;
    gpu::AddressSpace as;
    as.Configure(0x20000, 0x1000000, 0x100000000, 1ull << 40);
    as.Reserve(all * 2, 0x20000, 0, true, kGpu, true);
    as.Remap(kGpu, all, m, kAt, 0);
    std::mt19937_64 r(3);
    struct Thing { u64 at, size; gpu::AddressSpace::Stamp stamp; bool changed; };
    std::vector<Thing> things;
    for (int k = 0; k < 60; ++k) {
        const u64 size = 1 + r() % (k % 3 ? 0x9000 : 5 << 20), at = r() % (all - size);
        things.push_back({kGpu + at, size, {}, false});
        CHECK(as.Watch(things.back().at, size, things.back().stamp), "watch");
    }
    u64 word = 1;
    for (int round = 0; round < 400; ++round) {
        for (int k = 0; k < static_cast<int>(r() % 4); ++k) { // writes, by either way
            const u64 at = r() % (all - 8) & ~u64{7};
            ++word;
            if (k & 1) as.Write(kGpu + at, &word, 8); else m->Write(kAt + at, &word, 8);
            for (Thing& t : things) t.changed |= kGpu + (at & ~u64{0xFFF}) < t.at + t.size && t.at < kGpu + (at | 0xFFF) + 1;
        }
        if (round % 7 == 0) m->MapNew(0x4000'0000 + u64(round) * 0x1000, 0x1000, PermRW); // something else is mapped
        if (round % 11 == 0) as.Remap(kGpu + all + (0x10000 * u64(round % 32)), 0x10000, m, kAt, 0);
        if (round % 50 == 49) { // here: another mapping of the same bytes
            const u64 at = (r() % (all - 0x10000)) & ~u64{0xFFF};
            as.Remap(kGpu + at, 0x1000, m, kAt + at, 0);
            for (Thing& t : things) t.changed |= kGpu + at < t.at + t.size && t.at < kGpu + at + 0x1000;
        }
        for (Thing& t : things) {
            const bool quiet = as.Unchanged(t.at, t.size, t.stamp);
            CHECK(!(quiet && t.changed), "a change was missed (round %d)", round);
            CHECK(quiet || t.changed, "a change that was none (round %d, %llX + %llX)", round, (unsigned long long)t.at, (unsigned long long)t.size);
            if (t.changed) { as.Watch(t.at, t.size, t.stamp); t.changed = false; }
        }
    }
    // so many changes elsewhere that they are forgotten: then it is not known
    gpu::AddressSpace::Stamp s;
    as.Watch(kGpu, 0x1000, s);
    for (u64 k = 0; k < 600; ++k) as.SetSparse(0x2'0000'0000 + k * 0x1000, 0x1000, true);
    CHECK(!as.Unchanged(kGpu, 0x1000, s), "forgotten changes count");
    // the host's runs, whole leaves at a time
    std::vector<HostRun> runs;
    m->HostRuns(kAt + 0x1800, all - 0x1800, runs);
    u64 at = kAt + 0x1800;
    bool good = true;
    for (const HostRun& h : runs) { good &= h.addr == at; at += h.size; u64 a = ++word, b = 0; m->Write(h.addr + h.size - 8, &a, 8); std::memcpy(&b, h.host + h.size - 8, 8); good &= a == b; }
    CHECK(good && at == kAt + all && runs.size() == 65, "host runs: %zu", runs.size());
}

// The Switch 2's one address space: memory that is unmapped goes from every place it was mapped at, and from no other.
static void UnifiedTests() {
    gpu::Gpu g;
    const std::shared_ptr<GuestMemory> mem[2] = {std::make_shared<FlatMemory>(0x10000000, 0x2000000), std::make_shared<FlatMemory>(0x10000000, 0x2000000)};
    constexpr u64 kPage = 0x10000;
    std::map<u64, std::pair<int, u64>> want; // GPU page: which memory, its page there
    std::mt19937 r(3);
    u32 wrong = 0;
    for (u32 round = 0; round < 6000; ++round) {
        const int which = static_cast<int>(r() % 2);
        const u64 n = 1 + r() % (r() % 8 ? 6 : 200), cpu = r() % (512 - n), at = 0x1000 + r() % 900;
        if (r() % 5 < 3) {
            g.MapUnified(at * kPage, n * kPage, mem[which], 0x10000000 + cpu * kPage, 0);
            for (u64 k = 0; k < n; ++k) want[at + k] = {which, cpu + k};
        } else if (r() % 8 == 0) {
            g.MapUnified(at * kPage, n * kPage, nullptr, 0, 0);
            for (u64 k = 0; k < n; ++k) want.erase(at + k);
        } else {
            g.UnmapUnified(mem[which], 0x10000000 + cpu * kPage, n * kPage);
            std::erase_if(want, [&](const auto& w) { return w.second.first == which && w.second.second >= cpu && w.second.second < cpu + n; });
        }
        size_t pages = 0;
        for (const auto& [a, m] : g.Unified().mappings()) {
            pages += m.size / kPage;
            for (u64 k = 0; k < m.size / kPage && !wrong; k += 1 + (round % 16 ? m.size / kPage : 0)) {
                const auto w = want.find(a / kPage + k);
                wrong += w == want.end() || mem[w->second.first] != m.memory || m.cpu_addr + k * kPage != 0x10000000 + w->second.second * kPage;
            }
        }
        if (wrong || pages != want.size()) { CHECK(false, "unified mappings: round %u, %zu pages for %zu", round, pages, want.size()); return; }
    }
    CHECK(true, "unified mappings");
}

int main() {
    Quiet();
    SyncpointTests();
    AddressSpaceTests();
    UnifiedTests();
    std::printf("gpu: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
