// SPDX-License-Identifier: GPL-3.0-or-later
// Tests for the NEXUS guest memory manager. The randomized test checks AddressSpace against a
// deliberately naive model (one byte map per page, written separately from the implementation).
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <random>
#include <thread>
#include <set>
#include <vector>

#include "cpu/a64_interp.h"
#include "memory/address_space.h"

using namespace nexus;
using namespace nexus::mem;

namespace {
int g_fail = 0, g_checks = 0;
#define CHECK(cond, ...)                                     \
    do {                                                     \
        ++g_checks;                                          \
        if (!(cond)) {                                       \
            ++g_fail;                                        \
            std::printf("FAIL %s:%d  ", __FILE__, __LINE__); \
            std::printf(__VA_ARGS__);                        \
            std::printf("\n");                               \
        }                                                    \
    } while (0)

u8 Fill(u64 a) { return static_cast<u8>((a * 131) ^ (a >> 7) ^ 0x5A); }

void TestBasics() {
    AddressSpace as(39);
    CHECK(as.MapNew(0x10000, 0x3000, PermRW) == Result::Ok, "map");
    u8 in[0x3000], out[0x3000] = {};
    for (u64 i = 0; i < sizeof in; ++i) in[i] = Fill(i);
    CHECK(as.Write(0x10000, in, sizeof in) == MemFault::None, "write all");
    CHECK(as.Read(0x10000, out, sizeof out) == MemFault::None && !std::memcmp(in, out, sizeof in), "read back");
    // unaligned access crossing a page boundary
    u64 v = 0x1122334455667788ull, r = 0;
    CHECK(as.WriteValue<u64>(0x10FFC, v) == MemFault::None, "cross-page write");
    CHECK(as.ReadValue<u64>(0x10FFC, r) == MemFault::None && r == v, "cross-page read");
    CHECK(as.MappedPages() == 3, "3 pages mapped");
    // permissions: execute on a non-executable page, write on read-only
    u32 w = 0;
    CHECK(as.ReadValue<u32>(0x10000, w, Access::Execute) == MemFault::Permission, "no X");
    CHECK(AddressSpace::LastFault().addr == 0x10000 && AddressSpace::LastFault().access == Access::Execute &&
              AddressSpace::LastFault().reason == MemFault::Permission, "fault info (execute)");
    CHECK(as.Protect(0x11000, 0x1000, PermR) == Result::Ok, "protect");
    CHECK(as.WriteValue<u32>(0x11000, 1) == MemFault::Permission, "write to R page");
    CHECK(as.Protect(0x12000, 0x1000, PermX) == Result::Ok, "protect X only");
    CHECK(as.ReadValue<u32>(0x12000, w, Access::Execute) == MemFault::None, "execute-only fetch ok");
    CHECK(as.ReadValue<u32>(0x12000, w) == MemFault::Permission, "execute-only: data read denied");
    // unmapped
    CHECK(as.ReadValue<u32>(0x13000, w) == MemFault::Unmapped, "after the end");
    CHECK(AddressSpace::LastFault().addr == 0x13000, "fault address");
    CHECK(as.ReadValue<u32>(0xFFC, w) == MemFault::Unmapped, "before the start");
    // beyond the address space and wrap-around
    CHECK(as.Read(as.limit(), &w, 4) == MemFault::Unmapped, "at limit");
    CHECK(as.Read(~0ull - 1, &w, 4) == MemFault::Unmapped, "wraps 2^64");
    CHECK(as.Read(0x10000, &w, 0) == MemFault::None, "zero-length");
}

void TestAtomicAccess() {
    AddressSpace as(39);
    as.MapNew(0x20000, 0x1000, PermRW);
    as.MapNew(0x21000, 0x1000, PermR); // read-only second page
    u8 pat[16];
    std::memset(pat, 0xAB, sizeof pat);
    // a write that starts on a writable page and runs into a read-only page must write nothing
    CHECK(as.Write(0x20FF8, pat, 16) == MemFault::Permission, "partial write denied");
    CHECK(AddressSpace::LastFault().addr == 0x21000, "reports first failing address");
    u8 chk[8];
    as.Read(0x20FF8, chk, 8);
    u8 zero[8] = {};
    CHECK(!std::memcmp(chk, zero, 8), "nothing was written");
    // a read that runs off the end must leave the destination untouched
    u8 dst[16];
    std::memset(dst, 0xCC, sizeof dst);
    CHECK(as.Read(0x21FF8, dst, 16) == MemFault::Unmapped, "partial read denied");
    bool untouched = true;
    for (u8 b : dst) untouched &= b == 0xCC;
    CHECK(untouched, "destination untouched");
}

// Atomic accesses that are not aligned: faults on the first Switch; on the Switch 2 only those that leave their 16 bytes (FEAT_LSE2).
void TestUnalignedAtomics() {
    using namespace nexus::cpu;
    const u32 prog[] = {0xB8200022 /* ldadd w0, w2, [x1] */, 0xD4000001 /* svc 0 */};
    AddressSpace as(39);
    as.MapNew(0x400000, 0x1000, PermRW);
    as.MapNew(0x500000, 0x1000, PermRW);
    for (int i = 0; i < 2; ++i) as.WriteValue<u32>(0x400000 + 4 * i, prog[i]);
    as.Protect(0x400000, 0x1000, PermRX);
    const auto add = [&](u64 at, u32 v, u32* old = nullptr) {
        Interpreter cpu(as);
        cpu.features = {.a78c = true, .fp16 = true};
        cpu.state().pc = 0x400000; cpu.state().x[0] = v; cpu.state().x[1] = at;
        const HaltInfo h = cpu.Run(4);
        if (old) *old = static_cast<u32>(cpu.state().x[2]);
        return h.reason == Halt::MemoryFault ? h.fault : MemFault::None;
    };
    CHECK(add(0x5000F1, 1) == MemFault::Alignment, "a fault where the processor has no FEAT_LSE2");
    as.AllowUnalignedAtomics(true);
    as.WriteValue<u64>(0x5000F0, 0x1122334455667788ull);
    u32 old = 0;
    u64 v = 0;
    CHECK(add(0x5000F1, 0x01010101, &old) == MemFault::None && old == 0x44556677, "what was there");
    as.ReadValue(0x5000F0, v);
    CHECK(v == 0x1122334556677888ull || v == 0x1122334455667788ull + 0x0101010100ull, "the four bytes at an odd address, and nothing beside them");
    CHECK(add(0x5000FC, 1) == MemFault::None && add(0x5000FD, 1) == MemFault::Alignment && add(0x50002E, 1) == MemFault::Alignment, "not over the end of the 16 bytes");
    as.Protect(0x500000, 0x1000, PermR);
    CHECK(add(0x5000F1, 1) == MemFault::Permission, "the page's permission counts");
    as.Protect(0x500000, 0x1000, PermRW);
    as.WriteValue<u64>(0x500040, 0); as.WriteValue<u64>(0x500048, 0);
    std::vector<std::thread> all; // two share an odd address, two the word behind it
    for (int t = 0; t < 4; ++t) all.emplace_back([&, t] { for (int n = 0; n < 20000; ++n) add(t & 1 ? 0x500048 : 0x500043, 1); });
    for (auto& t : all) t.join();
    u32 odd = 0, word = 0;
    as.Read(0x500043, &odd, 4); as.ReadValue(0x500048, word);
    CHECK(odd == 40000 && word == 40000, "nothing is lost between cores");
}

void TestMapRules() {
    AddressSpace as(36);
    CHECK(as.MapNew(0x1001, 0x1000, PermRW) == Result::Misaligned, "addr misaligned");
    CHECK(as.MapNew(0x1000, 0x1001, PermRW) == Result::Misaligned, "size misaligned");
    CHECK(as.MapNew(0x1000, 0, PermRW) == Result::Misaligned, "zero size");
    CHECK(as.MapNew(as.limit(), 0x1000, PermRW) == Result::OutOfRange, "outside space");
    CHECK(as.MapNew(as.limit() - 0x1000, 0x2000, PermRW) == Result::OutOfRange, "runs past the end");
    CHECK(as.MapNew(~0ull & ~kPageMask, 0x1000, PermRW) == Result::OutOfRange, "wraps");
    CHECK(as.MapNew(as.limit() - 0x1000, 0x1000, PermRW) == Result::Ok, "last page maps");
    CHECK(as.MapNew(0x4000, 0x4000, PermRW) == Result::Ok, "map");
    // overlap leaves everything unchanged, including the non-overlapping prefix
    CHECK(as.MapNew(0x2000, 0x3000, PermRW) == Result::Overlap, "overlap");
    CHECK(!as.IsMapped(0x2000, 0x1000), "failed Map changed nothing");
    // unmap/protect of a range with a hole fails without effect
    CHECK(as.Unmap(0x3000, 0x2000) == Result::NotMapped, "unmap with hole");
    CHECK(as.IsMapped(0x4000, 0x4000), "still mapped");
    CHECK(as.Protect(0x7000, 0x2000, PermR) == Result::NotMapped, "protect with hole");
    CHECK(as.QueryRegion(0x7000).perm == PermRW, "perm unchanged");
    CHECK(as.Unmap(0x4000, 0x4000) == Result::Ok, "unmap");
    CHECK(as.MappedPages() == 1, "only the last page remains");
    CHECK(as.MapNew(0x4000, 0x1000, PermRW) == Result::Ok, "remap after unmap");
    // block bounds
    auto blk = std::make_shared<MemoryBlock>(0x2000);
    CHECK(as.Map(0x100000, 0x3000, blk, 0, PermRW) == Result::OutOfRange, "beyond block");
    CHECK(as.Map(0x100000, 0x1000, blk, 0x2000, PermRW) == Result::OutOfRange, "offset at end");
    CHECK(as.Map(0x100000, 0x1000, blk, 0x1800, PermRW) == Result::Misaligned, "offset misaligned");
    CHECK(as.Map(0x100000, 0x1000, nullptr, 0, PermRW) == Result::OutOfRange, "null block");
}

void TestAliasing() {
    AddressSpace as(39);
    auto blk = std::make_shared<MemoryBlock>(0x2000);
    CHECK(as.Map(0x10000, 0x2000, blk, 0, PermRW) == Result::Ok, "map 1");
    CHECK(as.Map(0x80000, 0x1000, blk, 0x1000, PermR) == Result::Ok, "alias second page, read-only");
    as.WriteValue<u32>(0x11000, 0xCAFEF00D);
    u32 v = 0;
    as.ReadValue(0x80000, v);
    CHECK(v == 0xCAFEF00D, "alias sees the write");
    CHECK(as.WriteValue<u32>(0x80000, 1) == MemFault::Permission, "alias is read-only");
    // the block survives the first mapping
    CHECK(as.Unmap(0x10000, 0x2000) == Result::Ok, "unmap original");
    v = 0;
    as.ReadValue(0x80000, v);
    CHECK(v == 0xCAFEF00D, "data still there");
    CHECK(blk.use_count() == 2, "block held by the remaining mapping page (and the test)");
    // contiguous mapping assembled from two blocks is not a single host span
    auto b2 = std::make_shared<MemoryBlock>(0x1000);
    as.Map(0x81000, 0x1000, b2, 0, PermR);
    CHECK(as.HostSpan(0x80000, 0x2000, PermR).empty(), "spans two blocks");
    CHECK(as.HostSpan(0x80000, 0x1000, PermR).size() == 0x1000, "one block ok");
    CHECK(as.HostSpan(0x80000, 0x1000, PermW).empty(), "needs W: denied");
}

// Watched pages (any mapping's first write is seen) and held pages (their holder writes its bytes first).
void TestWatchAndHold() {
    AddressSpace as(39);
    auto blk = std::make_shared<MemoryBlock>(0x4000);
    as.Map(0x10000, 0x4000, blk, 0, PermRW);
    as.Map(0x80000, 0x4000, blk, 0, PermRW);
    CHECK(!as.Unwritten(0x10000, 0x1000, ~0ull), "never watched: unknown");
    CHECK(as.Watch(0x10800, 0x1000), "watch two pages"); // (0x10000 and 0x11000)
    u64 s0 = GuestWriteSerial();
    CHECK(as.Unwritten(0x10800, 0x1000, s0), "nothing written yet");
    as.WriteValue<u32>(0x12000, 1);
    u32 v;
    as.ReadValue(0x10000, v);
    CHECK(as.Unwritten(0x10800, 0x1000, s0) && GuestWriteSerial() == s0, "another page's write and a read do not count");
    as.WriteValue<u32>(0x81004, 1); // through the second mapping
    CHECK(!as.Unwritten(0x10800, 0x1000, s0) && as.Unwritten(0x10000, 0x1000, s0), "a write through the other mapping counts, for its page");
    CHECK(as.Watch(0x10800, 0x1000), "watch again");
    CHECK(!as.Unwritten(0x10800, 0x1000, s0), "an old stamp stays old");
    s0 = GuestWriteSerial();
    const u64 e = GuestAccessEpoch();
    CHECK(as.Watch(0x80000, 0x2000) && GuestAccessEpoch() == e, "watching watched pages changes nothing");
    CHECK(as.HostPage(0x10000, false) && as.Unwritten(0x10000, 0x1000, s0), "a host pointer for reading is no write");
    CHECK(as.HostPage(0x10000, true) && !as.Unwritten(0x10000, 0x1000, s0), "a host pointer for writing is one");
    CHECK(!as.Watch(0x13000, 0x2000), "a range with a hole cannot be watched");

    struct Holder final : DeviceHolder {
        AddressSpace* as = nullptr;
        std::vector<HeldRange> held;
        int calls = 0;
        void BeforeHeldAccess(const u8*, u64) override { ++calls; WriteBack(); }
        void WriteBack() {
            struct Mark { const DeviceHolder* was = writing_back; ~Mark() { writing_back = was; } } mark;
            writing_back = this;
            const u32 x = 0xD0D0D0D0;
            as->Write(0x11000, &x, 4); // while the page is still held: its own holder is not asked
            held.clear();
        }
    } h;
    h.as = &as;
    auto hold = [&] { h.calls = 0; return as.Hold(0x11000, 0x1000, h, h.held); };
    CHECK(hold() && h.held.size() == 1 && h.held[0].host == blk->data() + 0x1000, "hold a page");
    as.WriteValue<u32>(0x12000, 5);
    as.ReadValue(0x10FFC, v);
    CHECK(h.calls == 0, "its neighbours are free");
    as.ReadValue(0x81000, v);
    CHECK(h.calls == 1 && v == 0xD0D0D0D0, "a read through the other mapping sees the holder's bytes (%x)", v);
    as.ReadValue(0x11000, v);
    CHECK(h.calls == 1, "let go after that");
    CHECK(hold(), "hold again");
    as.WriteValue<u32>(0x11000, 7);
    as.ReadValue(0x11000, v);
    CHECK(h.calls == 1 && v == 7, "a write comes after the holder's (%x)", v);
    CHECK(hold() && as.HostPage(0x11000, false) && h.calls == 1, "a host pointer lets go");
    // a small buffer that a program wrote: what lies beside it in the page is nobody's
    h.calls = 0;
    CHECK(as.Hold(0x11100, 0x90, h, h.held) && h.held[0].host == blk->data() + 0x1100 && h.held[0].size == 0xC0, "hold a part of a page (%llx)", (unsigned long long)h.held[0].size);
    as.ReadValue(0x110F0, v);
    as.WriteValue<u32>(0x111C0, 9);
    as.ReadValue(0x81FF0, v);
    CHECK(h.calls == 0 && as.HeldBeside(0x11000), "accesses beside it do not wait");
    as.ReadValue(0x81180, v);
    CHECK(h.calls == 1 && !as.HeldBeside(0x11000), "one of it does");
    h.calls = 0;
    std::vector<HeldRange> second;
    CHECK(as.Hold(0x11100, 0x40, h, h.held) && as.Hold(0x11200, 0x40, h, second), "two in one page");
    as.ReadValue(0x11100, v);
    CHECK(h.calls == 1 && !h.held.size(), "the first");
    as.ReadValue(0x11100, v); // (its bit stays: asked again, and no endless loop)
    int often = 0;
    while (often < 5000 && as.HeldBeside(0x11000)) ++often;
    CHECK(often > 100 && often < 5000, "beside it many times: then it is let go (%d)", often);
    second.clear();
    CHECK(hold(), "hold for the unmapping");
    std::vector<HeldRange> twice;
    CHECK(as.Hold(0x11000, 0x1000, h, twice), "a second hold");
    twice.clear();
    std::vector<HeldRange> other;
    struct Other final : DeviceHolder { void BeforeHeldAccess(const u8*, u64) override {} } o;
    CHECK(!as.Hold(0x12000, 0x1000, o, other) && other.empty(), "one holder per block at a time");
    CHECK(as.Unmap(0x11000, 0x1000) == Result::Ok && h.calls == 1, "an unmapping lets go first (%d)", h.calls);
    h.held.clear();
    CHECK(as.Hold(0x12000, 0x1000, o, other), "then another holder can");
}

void TestAliasApi() {
    AddressSpace as(39);
    BlockPtr blk;
    CHECK(as.MapNew(0x100000, 0x3000, PermRW, 7, &blk) == Result::Ok, "map source");
    const u32 v = 0xA1B2C3D4;
    CHECK(as.Write(0x101000, &v, 4) == MemFault::None, "write source");
    CHECK(as.Alias(0x200000, 0x101000, 0x2000, PermR, 9) == Result::Ok, "alias two pages");
    u32 r = 0;
    CHECK(as.Read(0x200000, &r, 4) == MemFault::None && r == v, "alias sees source bytes");
    CHECK(as.Write(0x200000, &v, 4) == MemFault::Permission, "alias has its own permission");
    const u32 w = 0x55667788;
    CHECK(as.Write(0x102000, &w, 4) == MemFault::None && as.Read(0x201000, &r, 4) == MemFault::None && r == w, "shared backing, no copy");
    CHECK(as.QueryRegion(0x200000).tag == 9 && as.QueryRegion(0x100000).tag == 7, "own tag");
    CHECK(as.Alias(0x300000, 0x102000, 0x2000, PermR, 0) == Result::NotMapped && !as.IsMapped(0x300000, 0x1000), "unmapped source: nothing mapped");
    CHECK(as.Alias(0x1FF000, 0x100000, 0x2000, PermR, 0) == Result::Overlap && !as.IsMapped(0x1FF000, 0x1000), "overlap: nothing mapped");
    CHECK(as.Alias(0x300001, 0x100000, 0x1000, PermR, 0) == Result::Misaligned, "misaligned");
    CHECK(as.Unmap(0x100000, 0x3000) == Result::Ok && as.Read(0x201000, &r, 4) == MemFault::None && r == w, "alias keeps the block alive after the source is unmapped");
    CHECK(as.MappedPages() == 2, "page count %llu", (unsigned long long)as.MappedPages());
}

void TestQueryRegion() {
    AddressSpace as(39);
    as.MapNew(0x10000, 0x3000, PermRW, 7);
    as.MapNew(0x13000, 0x2000, PermRW, 8);  // adjacent, different tag
    as.MapNew(0x15000, 0x1000, PermR, 8);   // adjacent, different permission
    as.MapNew(0x20000, 0x1000, PermRX, 1);
    auto r = as.QueryRegion(0x11800);
    CHECK(r.mapped && r.base == 0x10000 && r.size == 0x3000 && r.perm == PermRW && r.tag == 7, "region 1");
    r = as.QueryRegion(0x14000);
    CHECK(r.mapped && r.base == 0x13000 && r.size == 0x2000 && r.tag == 8, "region 2");
    r = as.QueryRegion(0x15000);
    CHECK(r.mapped && r.base == 0x15000 && r.size == 0x1000 && r.perm == PermR, "region 3");
    r = as.QueryRegion(0x18000);
    CHECK(!r.mapped && r.base == 0x16000 && r.size == 0x20000 - 0x16000, "gap between regions");
    r = as.QueryRegion(0x5000);
    CHECK(!r.mapped && r.base == 0 && r.size == 0x10000, "gap before the first");
    r = as.QueryRegion(0x30000);
    CHECK(!r.mapped && r.base == 0x21000 && r.base + r.size == as.limit(), "gap to the end");
    CHECK(as.Retag(0x10000, 0x1000, 9) == Result::Ok, "retag");
    r = as.QueryRegion(0x10000);
    CHECK(r.size == 0x1000 && r.tag == 9, "retag splits region");
}

struct Obs : WriteObserver {
    std::vector<std::pair<u64, size_t>> seen;
    void OnGuestWrite(u64 a, size_t n) override { seen.push_back({a, n}); }
};

void TestObserver() {
    AddressSpace as(39);
    as.MapNew(0x1000, 0x2000, PermRW);
    Obs o;
    as.AddWriteObserver(&o);
    as.WriteValue<u32>(0x1004, 1);
    as.WriteValue<u32>(0x5000, 1); // fails: no notification
    as.RemoveWriteObserver(&o);
    as.WriteValue<u32>(0x1008, 1); // removed: no notification
    CHECK(o.seen.size() == 1 && o.seen[0].first == 0x1004 && o.seen[0].second == 4, "observer calls");
}

void TestHighAddressesAndPruning() {
    for (unsigned bits : {13u, 20u, 36u, 39u, 48u}) {
        AddressSpace as(bits);
        const u64 top = as.limit() - kPageSize;
        CHECK(as.MapNew(top, kPageSize, PermRW) == Result::Ok, "top page bits=%u", bits);
        CHECK(as.MapNew(0, kPageSize, PermRW) == Result::Ok, "page 0 bits=%u", bits);
        as.WriteValue<u64>(top + 8, 0x1234);
        u64 v = 0;
        as.ReadValue(top + 8, v);
        CHECK(v == 0x1234, "read top bits=%u", bits);
        CHECK(as.MappedPages() == 2, "pages");
        CHECK(as.Unmap(top, kPageSize) == Result::Ok && as.Unmap(0, kPageSize) == Result::Ok, "unmap");
        CHECK(as.MappedPages() == 0, "none left");
        CHECK(as.QueryRegion(0).size == as.limit(), "empty space is one gap, bits=%u", bits);
    }
    bool threw = false;
    try { AddressSpace bad(12); } catch (const std::invalid_argument&) { threw = true; }
    CHECK(threw, "12 bits rejected");
    threw = false;
    try { AddressSpace bad(49); } catch (const std::invalid_argument&) { threw = true; }
    CHECK(threw, "49 bits rejected");
}

// ---- randomized comparison with a naive model ----
struct ModelPage { u8 perm; u32 tag; std::vector<u8> bytes; };

void TestRandomVsModel(unsigned seed) {
    constexpr unsigned kBits = 30;
    AddressSpace as(kBits);
    std::map<u64, ModelPage> model; // page number -> page
    std::mt19937_64 rng(seed);
    auto pick_page = [&] {
        // a few hot windows spread over the space so that several radix nodes are involved
        static const u64 bases[] = {0, 0x200, 0x3FF00, 0x40000 - 64}; // 2^18 pages in the space
        return bases[rng() % 4] + rng() % 48;
    };
    auto range = [&](u64& addr, u64& size) {
        addr = pick_page() << kPageShift;
        size = (1 + rng() % 6) << kPageShift;
        if (addr + size > as.limit()) size = as.limit() - addr;
    };
    for (int step = 0; step < 6000; ++step) {
        u64 addr, size;
        range(addr, size);
        const u64 first = addr >> kPageShift, count = size >> kPageShift;
        switch (rng() % 6) {
        case 0: { // map
            const u8 perm = rng() & 7;
            const u32 tag = rng() % 3;
            bool overlap = false;
            for (u64 i = 0; i < count; ++i) overlap |= model.count(first + i) != 0;
            const Result r = as.MapNew(addr, size, perm, tag);
            CHECK(r == (overlap ? Result::Overlap : Result::Ok), "step %d map result", step);
            if (!overlap) for (u64 i = 0; i < count; ++i) model[first + i] = {perm, tag, std::vector<u8>(kPageSize, 0)};
            break;
        }
        case 1: { // unmap
            bool all = true;
            for (u64 i = 0; i < count; ++i) all &= model.count(first + i) != 0;
            const Result r = as.Unmap(addr, size);
            CHECK(r == (all ? Result::Ok : Result::NotMapped), "step %d unmap result", step);
            if (all) for (u64 i = 0; i < count; ++i) model.erase(first + i);
            break;
        }
        case 2: { // protect
            const u8 perm = rng() & 7;
            bool all = true;
            for (u64 i = 0; i < count; ++i) all &= model.count(first + i) != 0;
            const Result r = as.Protect(addr, size, perm);
            CHECK(r == (all ? Result::Ok : Result::NotMapped), "step %d protect result", step);
            if (all) for (u64 i = 0; i < count; ++i) model[first + i].perm = perm;
            break;
        }
        case 3: case 4: { // write at a random (possibly unaligned, page-crossing) offset
            const u64 a = addr + rng() % kPageSize;
            const size_t n = 1 + rng() % 200;
            std::vector<u8> data(n);
            for (auto& b : data) b = static_cast<u8>(rng());
            // model: first failing byte
            MemFault expect = MemFault::None;
            u64 fa = 0;
            for (u64 x = a; x < a + n && expect == MemFault::None; ++x) {
                auto it = model.find(x >> kPageShift);
                if (it == model.end()) { expect = MemFault::Unmapped; fa = x; }
                else if (!(it->second.perm & PermW)) { expect = MemFault::Permission; fa = x; }
            }
            const MemFault got = as.Write(a, data.data(), n);
            CHECK(got == expect, "step %d write result", step);
            if (expect != MemFault::None) CHECK(AddressSpace::LastFault().addr == fa, "step %d fault addr", step);
            else for (size_t i = 0; i < n; ++i) model[(a + i) >> kPageShift].bytes[(a + i) & kPageMask] = data[i];
            break;
        }
        default: { // read, compare bytes
            const u64 a = addr + rng() % kPageSize;
            const size_t n = 1 + rng() % 200;
            const Access kind = static_cast<Access>(rng() % 3);
            const u8 need = kind == Access::Read ? PermR : kind == Access::Write ? PermW : PermX;
            if (kind == Access::Write) break;
            MemFault expect = MemFault::None;
            u64 fa = 0;
            for (u64 x = a; x < a + n && expect == MemFault::None; ++x) {
                auto it = model.find(x >> kPageShift);
                if (it == model.end()) { expect = MemFault::Unmapped; fa = x; }
                else if (!(it->second.perm & need)) { expect = MemFault::Permission; fa = x; }
            }
            std::vector<u8> got(n, 0xEE);
            const MemFault f = as.Read(a, got.data(), n, kind);
            CHECK(f == expect, "step %d read result", step);
            if (expect != MemFault::None) CHECK(AddressSpace::LastFault().addr == fa, "step %d read fault addr", step);
            else for (size_t i = 0; i < n; ++i)
                if (got[i] != model[(a + i) >> kPageShift].bytes[(a + i) & kPageMask]) {
                    CHECK(false, "step %d byte %zu differs", step, i);
                    break;
                }
            break;
        }
        }
        if (step % 500 == 0) {
            CHECK(as.MappedPages() == model.size(), "step %d page count %llu vs %zu", step,
                  static_cast<unsigned long long>(as.MappedPages()), model.size());
            // region query against the model for a few random pages
            for (int q = 0; q < 8; ++q) {
                const u64 pn = pick_page();
                const RegionInfo ri = as.QueryRegion(pn << kPageShift);
                auto it = model.find(pn);
                CHECK(ri.mapped == (it != model.end()), "step %d query mapped", step);
                CHECK(ri.base <= (pn << kPageShift) && (pn << kPageShift) < ri.base + ri.size, "step %d query contains", step);
                if (it != model.end()) {
                    // every page of the reported region must match; both neighbours must differ
                    bool ok = true;
                    for (u64 p = ri.base >> kPageShift; p < (ri.base + ri.size) >> kPageShift; ++p) {
                        auto jt = model.find(p);
                        ok &= jt != model.end() && jt->second.perm == it->second.perm && jt->second.tag == it->second.tag;
                    }
                    CHECK(ok, "step %d region uniform", step);
                    auto edge = [&](u64 p) {
                        auto jt = model.find(p);
                        return jt != model.end() && jt->second.perm == it->second.perm && jt->second.tag == it->second.tag;
                    };
                    CHECK(!(ri.base > 0 && edge((ri.base >> kPageShift) - 1)), "step %d region maximal below", step);
                    CHECK(!edge((ri.base + ri.size) >> kPageShift), "step %d region maximal above", step);
                } else {
                    auto lo = model.lower_bound(ri.base >> kPageShift);
                    CHECK(lo == model.end() || lo->first >= (ri.base + ri.size) >> kPageShift, "step %d gap empty", step);
                    CHECK(ri.base == 0 || model.count((ri.base >> kPageShift) - 1), "step %d gap maximal below", step);
                    CHECK(ri.base + ri.size == as.limit() || model.count((ri.base + ri.size) >> kPageShift), "step %d gap maximal above", step);
                }
            }
        }
    }
}

void TestConcurrency() {
    AddressSpace as(39);
    as.MapNew(0x10000, 0x10000, PermRW);
    std::atomic<bool> stop{false};
    std::atomic<int> errors{0};
    auto reader = [&](int id) {
        std::mt19937 rng(id);
        while (!stop) {
            const u64 a = 0x10000 + id * 0x4000 + (rng() % (0x4000 - 8)); // each reader owns a slice: guest data races are the guest's own business
            u64 v;
            if (as.ReadValue(a, v) != MemFault::None) ++errors; // this range is never remapped
            if (as.WriteValue<u64>(a & ~7ull, 0) != MemFault::None) ++errors;
        }
    };
    auto mapper = [&] {
        for (int i = 0; i < 3000; ++i) {
            const u64 a = 0x100000 + (u64(i % 64) << kPageShift);
            as.MapNew(a, kPageSize, PermRW);
            as.Protect(a, kPageSize, PermR);
            as.Unmap(a, kPageSize);
        }
    };
    std::vector<std::thread> ts;
    for (int i = 0; i < 3; ++i) ts.emplace_back(reader, i);
    std::thread m(mapper);
    m.join();
    stop = true;
    for (auto& t : ts) t.join();
    CHECK(errors == 0, "concurrent access errors: %d", errors.load());
    CHECK(as.MappedPages() == 16, "back to the original mapping");
}

// The CPU interpreter running on the real memory manager: fetch/load/store permission faults.
void TestWithInterpreter() {
    using namespace nexus::cpu;
    const u32 STR_X0_X1 = 0xF9000020, LDR_X2_X3 = 0xF9400062, SVC0 = 0xD4000001; // from llvm-mc
    AddressSpace as(39);
    as.MapNew(0x400000, 0x1000, PermRX);   // code
    as.MapNew(0x500000, 0x1000, PermRW);   // data
    as.MapNew(0x600000, 0x1000, PermRW);   // read-only data (filled while writable below)
    const u32 prog[] = {STR_X0_X1, LDR_X2_X3, SVC0};
    // The loader writes code while the page is still writable.
    as.Protect(0x400000, 0x1000, PermRW);
    for (int i = 0; i < 3; ++i) as.WriteValue<u32>(0x400000 + 4 * i, prog[i]);
    as.Protect(0x400000, 0x1000, PermRX);
    as.WriteValue<u64>(0x600000, 0x0123456789ABCDEFull);
    as.Protect(0x600000, 0x1000, PermR);

    Interpreter cpu(as);
    auto& s = cpu.state();
    s.pc = 0x400000; s.x[0] = 0xDEAD; s.x[1] = 0x500008; s.x[3] = 0x600000;
    HaltInfo h = cpu.Run(10);
    CHECK(h.reason == Halt::Svc && s.x[2] == 0x0123456789ABCDEFull, "store, load and svc through AddressSpace");
    u64 v = 0;
    as.ReadValue(0x500008, v);
    CHECK(v == 0xDEAD, "store landed");

    s.pc = 0x400000; s.x[1] = 0x600000; // store into the read-only page
    h = cpu.Run(10);
    CHECK(h.reason == Halt::MemoryFault && h.fault == MemFault::Permission && h.access == Access::Write &&
              h.addr == 0x600000 && s.pc == 0x400000, "write to read-only data faults at the instruction");

    s.pc = 0x400000; s.x[1] = 0x500000 + 0x1000 - 4; // store crosses into an unmapped page
    h = cpu.Run(10);
    CHECK(h.reason == Halt::MemoryFault && h.fault == MemFault::Unmapped, "store across the end of the mapping faults");
    CHECK(AddressSpace::LastFault().addr == 0x501000, "precise fault address is the first unmapped byte");
    s.x[1] = 0x500000 + 0x1000 - 4;
    u32 tail = 0xFFFFFFFF;
    as.ReadValue(0x500000 + 0x1000 - 4, tail); // nothing was partly written
    CHECK(tail == 0, "no partial store");

    s.pc = 0x500000; // fetch from a data page without X
    h = cpu.Run(10);
    CHECK(h.reason == Halt::MemoryFault && h.access == Access::Execute && h.fault == MemFault::Permission, "fetch from non-executable page");
    s.pc = 0x700000; // fetch from nothing
    h = cpu.Run(10);
    CHECK(h.reason == Halt::MemoryFault && h.access == Access::Execute && h.fault == MemFault::Unmapped, "fetch from unmapped memory");
}
} // namespace

struct Timed {
    const char* name; std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    explicit Timed(const char* n) : name(n) {}
    ~Timed() {
        if (std::getenv("NEXUS_TEST_TIMING"))
            std::printf("  %-12s %.2fs\n", name, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
    }
};

// Host runs (for devices that use guest memory in place): contiguous pages of one block are one
// run, holes are left out, a block change or a non-contiguous offset starts a new run; allocations
// are aligned for import; map generations change on Map/Unmap/Alias and are unique per process.
static void TestHostRuns() {
    AddressSpace as(39);
    BlockPtr a = std::make_shared<MemoryBlock>(0x10000), b = std::make_shared<MemoryBlock>(0x3000);
    CHECK(reinterpret_cast<uintptr_t>(a->data()) % kHostAllocationAlign == 0 && a->alloc_size() == MemoryBlock::kChunk && a->alloc() == b->alloc(),
          "host allocations aligned; small blocks share one");
    { // thousands of blocks are few allocations; what is given out again is empty
        std::vector<BlockPtr> many;
        std::set<const u8*> allocs;
        for (u32 k = 0; k < 5000; ++k) { many.push_back(std::make_shared<MemoryBlock>(0x1000 + k % 40 * 0x1000)); allocs.insert(many.back()->alloc()); std::memset(many.back()->data(), 0x55, many.back()->size()); }
        CHECK(allocs.size() < 20, "5000 blocks in %zu allocations", allocs.size());
        for (size_t k = 0; k < many.size(); k += 2) many[k].reset();
        bool empty = true, apart = true;
        for (size_t k = 0; k < many.size(); k += 2) {
            many[k] = std::make_shared<MemoryBlock>(0x1000 + k % 40 * 0x1000);
            for (u64 i = 0; i < many[k]->size(); i += 64) empty &= many[k]->data()[i] == 0;
        }
        for (size_t k = 1; k < many.size(); k += 2) apart &= many[k]->data()[0] == 0x55 && many[k]->data()[many[k]->size() - 1] == 0x55;
        CHECK(empty && apart, "blocks made again are empty, the others untouched");
        const BlockPtr large = std::make_shared<MemoryBlock>(u64{9} << 20);
        CHECK(large->alloc() == large->data() && large->alloc_size() == u64{9} << 20 && !large->alloc_owner(), "a large block has its own");
    }
    const u64 g0 = as.MapGeneration();
    // 0x100000: a[0x0000..0x4000); 0x104000: b[0..0x3000); hole; 0x10A000: a[0x8000..0x9000), a[0x4000..0x5000)
    CHECK(as.Map(0x100000, 0x4000, a, 0, PermRW) == Result::Ok, "map a");
    CHECK(as.MapGeneration() != g0, "Map changes the generation");
    CHECK(as.Map(0x104000, 0x3000, b, 0, PermR) == Result::Ok, "map b");
    CHECK(as.Map(0x10A000, 0x1000, a, 0x8000, PermRW) == Result::Ok && as.Map(0x10B000, 0x1000, a, 0x4000, PermRW) == Result::Ok, "map a twice more");
    std::vector<HostRun> runs;
    CHECK(as.HostRuns(0x100800, 0x10000, runs), "HostRuns supported");
    bool ok = runs.size() == 4;
    if (ok) {
        ok &= runs[0].addr == 0x100800 && runs[0].size == 0x3800 && runs[0].host == a->data() + 0x800 && runs[0].alloc == a->alloc();
        ok &= runs[1].addr == 0x104000 && runs[1].size == 0x3000 && runs[1].host == b->data() && runs[1].alloc == b->alloc() && runs[1].alloc_size == MemoryBlock::kChunk;
        ok &= runs[2].addr == 0x10A000 && runs[2].size == 0x1000 && runs[2].host == a->data() + 0x8000;
        ok &= runs[3].addr == 0x10B000 && runs[3].size == 0x1000 && runs[3].host == a->data() + 0x4000;
        ok &= runs[0].owner && runs[0].owner.use_count() >= 2;
    }
    CHECK(ok, "runs: clipped start, block change, hole, non-contiguous offset (%zu runs)", runs.size());
    runs.clear();
    as.HostRuns(0x10A800, 0x1000, runs);
    CHECK(runs.size() == 2 && runs[0].addr == 0x10A800 && runs[0].size == 0x800 && runs[1].size == 0x800, "a range ending inside a page");
    runs.clear();
    CHECK(as.HostRuns(0x200000, 0x5000, runs) && runs.empty(), "an unmapped range has no runs");
    // an owner keeps the allocation after the block is unmapped (a large block's: the block; a small one's: what it shares)
    BlockPtr big = std::make_shared<MemoryBlock>(u64{9} << 20);
    std::weak_ptr<MemoryBlock> wb = big;
    CHECK(as.Map(0x10000000, 0x3000, big, 0, PermRW) == Result::Ok, "a large block");
    big.reset();
    runs.clear();
    as.HostRuns(0x10000000, 0x3000, runs);
    const u64 g1 = as.MapGeneration();
    b.reset();
    CHECK(as.Unmap(0x104000, 0x3000) == Result::Ok && as.MapGeneration() != g1, "Unmap changes the generation");
    CHECK(as.Unmap(0x10000000, 0x3000) == Result::Ok, "unmap the large block");
    CHECK(!wb.expired(), "a run's owner keeps the block");
    runs.clear();
    CHECK(wb.expired(), "released with the last run");
    const u64 g2 = as.MapGeneration();
    CHECK(as.Alias(0x300000, 0x100000, 0x1000, PermR, 0) == Result::Ok && as.MapGeneration() != g2, "Alias changes the generation");
    const u64 g3 = as.MapGeneration();
    CHECK(as.Protect(0x100000, 0x1000, PermR) == Result::Ok && as.MapGeneration() == g3, "Protect keeps the generation (the backing is unchanged)");
    AddressSpace other(39);
    CHECK(other.MapGeneration() != as.MapGeneration() && other.MapGeneration() != g0, "generations are unique across address spaces");
    FlatMemory flat(0x5000, 0x2345);
    runs.clear();
    CHECK(flat.HostRuns(0x4000, 0x10000, runs) && runs.size() == 1 && runs[0].addr == 0x5000 && runs[0].size == 0x2345 && runs[0].alloc_size == 0x10000 && !runs[0].owner,
          "FlatMemory: one run, clipped to its range");
}

int main() {
    TestHostRuns();
    TestBasics();
    TestAtomicAccess();
    TestUnalignedAtomics();
    TestMapRules();
    TestAliasing();
    TestAliasApi();
    TestWatchAndHold();
    TestQueryRegion();
    TestObserver();
    TestHighAddressesAndPruning();
    { Timed t("random"); for (unsigned seed = 1; seed <= 8; ++seed) TestRandomVsModel(seed); }
    { Timed t("concurrency"); TestConcurrency(); }
    TestWithInterpreter();
    std::printf("memory: %d checks, %d failures\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
