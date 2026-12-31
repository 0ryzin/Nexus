// SPDX-License-Identifier: GPL-3.0-or-later
// The film decoders, on small films made for this (tests/data/video/README.md). What must come out was made with
// other decoders: ffmpeg's for H.264, libvpx's for VP9; here is a hash of it. Then the same films, damaged. Then the
// same films through the console's engines: parameters, command lists and surfaces in guest memory.
#include <cmath>
#include <cstdio>
#include <fstream>
#include <random>
#include <thread>

#include "gpu/gpu.h"
#include "video/h264_stream.h"
#include "memory/address_space.h"
#include "nvdec_driver.h"
#include "video/av1.h"
#include "video/av1_dsp.h"
#include "video/host1x.h"
#include "video/movie.h"
#include "video/vp9_stream.h"

using namespace nexus;

namespace {
int checks, failures;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL " __VA_ARGS__); std::printf("\n"); } } while (0)
u64 g_hash;
void Hash(const u8* d, size_t n) { for (size_t k = 0; k < n; ++k) g_hash = (g_hash ^ d[k]) * 0x100000001B3ull; }
void HashPlane(const std::vector<u8>& p, u32 stride, u32 w, u32 h) { for (u32 y = 0; y < h; ++y) Hash(p.data() + size_t{y} * stride, w); }

std::string DecodeH264File(const std::vector<u8>& d, size_t& pictures) {
    video::H264Stream s;
    const std::string e = s.Decode(d);
    std::stable_sort(s.pictures.begin(), s.pictures.end(), [](const auto& a, const auto& b) { return a.period != b.period ? a.period < b.period : a.poc < b.poc; });
    for (const auto& p : s.pictures) for (int k = 0; k < 3; ++k) HashPlane(p.picture->plane[k], p.picture->stride(k), k ? s.crop_w / 2 : s.crop_w, k ? s.crop_h / 2 : s.crop_h);
    pictures = s.pictures.size();
    return e;
}
std::string DecodeVp9File(const std::vector<u8>& d, size_t& pictures) {
    video::Vp9Stream s;
    const std::string e = s.DecodeIvf(d);
    for (const auto& p : s.shown) for (int k = 0; k < 3; ++k) HashPlane(p->plane[k], p->stride(k), k ? (p->width + 1) / 2 : p->width, k ? (p->height + 1) / 2 : p->height);
    pictures = s.shown.size();
    return e;
}
std::vector<std::vector<u8>> IvfFrames(const std::vector<u8>& d) {
    std::vector<std::vector<u8>> r;
    for (size_t at = 32; at + 12 <= d.size();) {
        const size_t n = u32{d[at]} | u32{d[at + 1]} << 8 | u32{d[at + 2]} << 16;
        at += 12;
        const size_t end = std::min(d.size(), at + n);
        r.emplace_back(d.begin() + static_cast<ptrdiff_t>(at), d.begin() + static_cast<ptrdiff_t>(end));
        at = end;
    }
    return r;
}
std::string DecodeAv1File(const std::vector<u8>& d, size_t& pictures, int helpers, bool ahead) {
    video::Av1Decoder a(helpers);
    a.SetAhead(ahead);
    std::string error;
    std::vector<video::Av1Picture> out;
    const auto take = [&] {
        for (const auto& p : out)
            for (int k = 0; k < (p.mono ? 1 : 3); ++k)
                for (u32 y = 0; y < (k ? (p.height + p.sub_y) >> p.sub_y : p.height); ++y) Hash(p.plane[k] + size_t{y} * p.stride[k], size_t{k ? (p.width + p.sub_x) >> p.sub_x : p.width} * (p.bit_depth > 8 ? 2 : 1));
        pictures += out.size();
        out.clear();
    };
    for (const auto& f : IvfFrames(d)) { if (std::string e = a.Decode(f.data(), f.size(), out); !e.empty() && error.empty()) error = e; take(); }
    a.Drain(out);
    take();
    return error;
}
// A decoder in a hurry leaves out the pictures that no other needs: as many come as before, each what it was or the one before it.
void Hurried(const std::string& dir) {
    u64 left_out = 0;
    for (const char* file : {"av1_tools.ivf", "av1_10bit.ivf", "av1_grain.ivf", "av1_superres.ivf", "av1_sizes.ivf", "av1_segments.ivf", "av1_tiles.ivf"})
        for (int helpers : {0, 4}) {
            std::ifstream in(dir + "/" + file, std::ios::binary);
            const auto frames = IvfFrames(std::vector<u8>((std::istreambuf_iterator<char>(in)), {}));
            std::vector<std::vector<u64>> sums(2);
            for (int hurried = 0; hurried < 2; ++hurried) {
                video::Av1Decoder a(helpers);
                a.SetAhead(true);
                a.SetGrain(false);
                std::vector<video::Av1Picture> out;
                for (size_t k = 0; k < frames.size(); ++k) {
                    a.Hurry(hurried && k % 5 != 4);
                    CHECK(a.Decode(frames[k].data(), frames[k].size(), out, k).empty(), "%s in a hurry", file);
                }
                a.Drain(out);
                for (const auto& p : out) {
                    u64 h = 1469598103934665603ull;
                    for (int k = 0; k < (p.mono ? 1 : 3); ++k)
                        for (u32 y = 0; y < (k ? (p.height + p.sub_y) >> p.sub_y : p.height); ++y)
                            for (u32 x = 0; x < (k ? (p.width + p.sub_x) >> p.sub_x : p.width) * (p.bit_depth > 8 ? 2 : 1); ++x) h = (h ^ p.plane[k][size_t{y} * p.stride[k] + x]) * 1099511628211ull;
                    sums[static_cast<size_t>(hurried)].push_back(h);
                }
                left_out += a.LeftOut();
                CHECK(hurried || !a.LeftOut(), "%s: a picture left out without a hurry", file);
            }
            CHECK(sums[0].size() == sums[1].size(), "%s in a hurry: %zu pictures of %zu", file, sums[1].size(), sums[0].size());
            size_t before = 0;
            for (size_t k = 0; k < std::min(sums[0].size(), sums[1].size()); ++k) {
                if (sums[1][k] == sums[0][k]) before = k;
                else CHECK(sums[1][k] == sums[0][before], "%s in a hurry: picture %zu is neither itself nor the one before", file, k);
            }
        }
    CHECK(left_out > 0, "no picture was left out in a hurry");
    std::printf("in a hurry: %llu pictures left out\n", (unsigned long long)left_out);
}
// A film as a Switch 2 game plays it: every frame gives its picture, with its time, in the shape of the game's images.
void Movies(const std::string& dir) {
    const auto read = [&](const char* n) { std::ifstream in(dir + "/" + n, std::ios::binary); return std::vector<u8>((std::istreambuf_iterator<char>(in)), {}); };
    const auto next = [](video::Movie& m) { for (int k = 0; k < 20000; ++k) { if (const auto* s = m.Next()) return s; std::this_thread::sleep_for(std::chrono::milliseconds(1)); } return static_cast<const video::Movie::Shot*>(nullptr); };
    struct Kind { const char *codec, *file; };
    for (const Kind& f : {Kind{"video/av1", "av1_tools.ivf"}, {"video/vp9", "vp9_altref.ivf"}, {"video/av1", "av1_10bit.ivf"}}) {
        const auto frames = IvfFrames(read(f.file));
        CHECK(!frames.empty() && video::Movie::Knows(f.codec), "%s", f.file);
        video::Movie m(f.codec);
        const video::Movie::Shape shape{video::Movie::Format::Nv12, 448, 256, 448, 448 * 256};
        for (size_t k = 0; k < frames.size(); ++k) m.Submit(frames[k], 1000 + k * 16667, k + 1 == frames.size());
        CHECK(!m.Next(), "a picture before the images are known");
        m.SetShape(shape);
        for (size_t k = 0; k < frames.size(); ++k) {
            const auto* s = next(m);
            CHECK(s, "%s: picture %zu does not come", f.file, k);
            if (!s) return;
            CHECK(s->time == 1000 + k * 16667 && s->last == (k + 1 == frames.size()) && s->shape == shape && s->luma && s->chroma, "%s: picture %zu", f.file, k);
            CHECK(s->luma->size() == size_t{448} * s->height && s->chroma->size() == size_t{448} * ((s->height + 1) / 2), "%s: its rows", f.file);
            m.Pop();
        }
        CHECK(m.Tell().pictures == frames.size() && m.Tell().error.empty(), "%s: the report", f.file);
        // a jump: what was sent before is forgotten
        for (int k = 0; k < 3; ++k) m.Submit(frames[static_cast<size_t>(k)], 5, false);
        m.Flush();
        m.Submit(frames[0], 777, false);
        m.Submit({}, 0, true); // (the end, told by itself)
        const auto* s = next(m);
        CHECK(s && s->time == 777, "%s: after a jump", f.file);
        // a frame that is none: the picture before it stays, and the program is told of one all the same
        if (s) m.Pop();
        m.Submit({0x32, 0x05, 0x10, 0x00, 0x00, 0x00, 0x00}, 900, false); // (for each kind a frame that cannot be decoded)
        while ((s = next(m)) && s->time != 900) m.Pop();
        CHECK(s, "%s: a damaged frame", f.file);
        CHECK(!m.Tell().error.empty(), "%s: a damaged frame is not told", f.file);
    }
    { // colours: a grey film in an image of red, green and blue
        const auto frames = IvfFrames(read("av1_grey.ivf"));
        video::Movie m("video/av1");
        m.SetShape({video::Movie::Format::Rgba, 64, 32, 256, 0});
        m.Submit(frames[0], 0, true);
        const auto* s = next(m);
        bool grey = s && s->luma && s->luma->size() == 256 * 32;
        for (size_t k = 0; grey && k < s->luma->size(); k += 4) grey = (*s->luma)[k] == (*s->luma)[k + 1] && (*s->luma)[k] == (*s->luma)[k + 2] && (*s->luma)[k + 3] == 255;
        CHECK(grey, "a grey film in colours");
    }
    { // H.264, pictures shown in another order than they are sent
        const auto d = read("high_cabac.264");
        std::vector<std::vector<u8>> units; // each picture with what comes before it
        size_t from = 0;
        for (size_t k = 0; k + 4 < d.size(); ++k)
            if (!d[k] && !d[k + 1] && d[k + 2] == 1 && ((d[k + 3] & 31) == 1 || (d[k + 3] & 31) == 5) && d[k + 4] & 0x80) { // (first_mb_in_slice is 0)
                size_t e = k + 4;
                while (e + 3 < d.size() && (d[e] || d[e + 1] || d[e + 2] != 1)) ++e;
                if (e + 3 >= d.size()) e = d.size();
                units.emplace_back(d.begin() + static_cast<ptrdiff_t>(from), d.begin() + static_cast<ptrdiff_t>(e));
                from = e;
                k = e - 1;
            }
        CHECK(units.size() == 24, "%zu pictures", units.size());
        video::Movie m("video/avc");
        m.SetShape({video::Movie::Format::Nv12, 448, 256, 448, 448 * 256});
        for (size_t k = 0; k < units.size(); ++k) m.Submit(units[k], k * 100, k + 1 == units.size());
        size_t n = 0;
        while (const auto* s = next(m)) { CHECK(s->time == n * 100, "H.264: picture %zu has the time %llu", n, static_cast<unsigned long long>(s->time)); ++n; const bool last = s->last; m.Pop(); if (last) break; }
        CHECK(n == units.size(), "H.264: %zu pictures", n);
        CHECK(m.Tell().error.empty(), "H.264");
    }
}
u32 next_;
// A program's memory with its buffers, and command lists for the engines.
struct Console {
    std::shared_ptr<mem::AddressSpace> memory = std::make_shared<mem::AddressSpace>(39);
    std::shared_ptr<gpu::Gpu> gpu = std::make_shared<gpu::Gpu>();
    video::Host1x host{gpu};
    std::vector<std::string> reports;
    u32 syncpoint = gpu->syncpoints.Allocate(), next = 0;
    static constexpr u64 kBase = 0x1'0000'0000, kSize = 64ull << 20;
    u32 io;
    std::vector<u32> list;
    explicit Console(bool thread) {
        memory->MapNew(kBase, kSize, mem::PermRW);
        gpu::NvMapObject o;
        o.size = kSize;
        o.addr = kBase;
        o.memory = memory;
        o.allocated = true;
        io = host.io.Map(1, o);
        host.report = [this](const std::string& r) { reports.push_back(r); };
        if (thread) host.Start([](bool) {});
    }
    u32 Buffer(size_t n) { const u32 at = next; next += static_cast<u32>((n + 0xFFFF) & ~size_t{0xFFFF}); return at; }
    void Put(u32 at, const void* p, size_t n) { memory->Write(kBase + at, p, n); }
    std::vector<u8> Get(u32 at, size_t n) { std::vector<u8> v(n); memory->Read(kBase + at, v.data(), n); return v; }
    void Method(u32 m, u32 v) { list.insert(list.end(), {1u << 28 | 0x10u << 16 | 2, m >> 2, v}); }
    void Address(u32 m, u32 at) { Method(m, (io + at) >> 8); }
    void Run(u32 cls) { // EXECUTE, an increment when done, and wait for it
        Method(0x300, 0x100);
        list.insert(list.end(), {2u << 28 | 0u << 16 | 1, 1u << 8 | syncpoint});
        const u32 value = gpu->syncpoints.ReserveIncrements(syncpoint, 1);
        std::vector<std::vector<u32>> g;
        g.push_back({cls << 6}); // SETCL in a gather of its own
        g.push_back(std::move(list));
        list.clear();
        host.Submit(cls, std::move(g), {{syncpoint, 1}});
        host.WaitFor(syncpoint, value);
        if (!gpu->syncpoints.Reached(syncpoint, value)) reports.push_back("the fence was not reached");
    }
    // rows of a surface the way the engine laid them out (blocks of two GOBs)
    std::vector<u8> Plane(u32 at, u32 pitch, u32 bytes, u32 rows) { std::vector<u8> v(size_t{bytes} * rows); video::ReadPlane(host.io, io + at, {true, 1, pitch}, bytes, rows, v.data()); return v; }
};
template <typename P>
bool SameAsSurface(Console& c, const P& p, size_t sy, size_t suv, u32 luma, u32 chroma, u32 pitch, u32 w, u32 h) {
    const auto y = c.Plane(luma, pitch, w, h);
    const u32 cw = (w + 1) / 2, ch = (h + 1) / 2;
    const auto uv = c.Plane(chroma, pitch, cw * 2, ch);
    for (u32 j = 0; j < h; ++j) if (std::memcmp(&y[size_t{j} * w], &p.plane[0][j * sy], w)) return false;
    for (u32 j = 0; j < ch; ++j) for (u32 i = 0; i < cw; ++i) if (uv[(size_t{j} * cw + i) * 2] != p.plane[1][j * suv + i] || uv[(size_t{j} * cw + i) * 2 + 1] != p.plane[2][j * suv + i]) return false;
    return true;
}
constexpr u32 kSurfaces = 17;

void H264Engine(const std::string& name, const std::vector<u8>& d, bool thread) {
    Console c(thread);
    video::H264Stream s;
    const u32 setup = c.Buffer(0x1000), stream = c.Buffer(1u << 20), status = c.Buffer(0x1000);
    u32 surface[kSurfaces], n = 0, bad = 0;
    for (u32& x : surface) x = c.Buffer(256 * 256 * 2);
    std::map<const video::H264Picture*, u32> where;
    std::vector<std::pair<u32, size_t>> decoded; // surface, picture
    s.on_picture = [&](const video::H264Params& p, const std::vector<u8>& data) {
        u32 index[16] = {}, used = 0;
        for (int i = 0; i < 16; ++i) if (p.dpb[i].picture) { index[i] = where[p.dpb[i].picture.get()]; used |= 1u << index[i]; }
        u32 current = 0;
        while (used >> current & 1) ++current;
        const u32 w = p.mb_width * 16, h = p.mb_height * 16, pitch = (w + 63) & ~63u, chroma = pitch * ((h + 31) & ~31u);
        c.Put(setup, test::H264Setup(p, static_cast<u32>(data.size()), pitch, current, index).d.data(), 0x2FC);
        c.Put(stream, data.data(), data.size());
        c.Method(0x200, 3);
        c.Address(0x404, setup);
        c.Address(0x408, stream);
        c.Address(0x424, status);
        for (u32 i = 0; i < kSurfaces; ++i) { c.Address(0x430 + i * 4, surface[i]); c.Address(0x474 + i * 4, surface[i] + chroma); }
        c.Run(0xF0);
        // compared with the decoder on its own, once that has the picture
        auto alone = std::make_shared<video::H264Picture>();
        video::DecodeH264(p, data.data(), data.size(), *alone);
        const auto st = c.Get(status, 16);
        bad += !SameAsSurface(c, *alone, w, w / 2, surface[current], surface[current] + chroma, pitch, w, h) || st[12] || (st[0] | st[1] << 8) != static_cast<int>(p.mb_width * p.mb_height);
        ++n;
        next_ = current;
    };
    s.on_decoded = [&](const std::shared_ptr<video::H264Picture>& p) { where[p.get()] = next_; };
    s.Decode(d);
    ++checks;
    if (bad || !n || !c.reports.empty()) ++failures, std::printf("FAIL %s through NVDEC: %u of %u pictures differ %s\n", name.c_str(), bad, n, c.reports.empty() ? "" : c.reports[0].c_str());
}

void Vp9Engine(const std::string& name, const std::vector<u8>& d, bool thread) {
    Console c(thread);
    video::Vp9Stream s;
    const u32 setup = c.Buffer(0x1000), probs = c.Buffer(0x1000), counters = c.Buffer(0x4000), stream = c.Buffer(1u << 20), motion[2] = {c.Buffer(0x40000), c.Buffer(0x40000)}, segments[2] = {c.Buffer(0x10000), c.Buffer(0x10000)};
    u32 surface[9], n = 0, bad = 0, segment = 0;
    for (u32& x : surface) x = c.Buffer(640 * 512 * 2);
    std::map<const video::Vp9Picture*, u32> where;
    bool after_key = false, after_shown = false;
    s.on_picture = [&](const video::Vp9Params& p, const video::Vp9Probs& q, const u8* data, size_t size, const std::shared_ptr<const video::Vp9Picture>& alone, const video::Vp9Counts& counts, const video::Vp9Stream::Frame_& f) {
        u32 used = 0;
        for (const auto& r : f.kept) if (r) used |= 1u << where[r.get()];
        u32 current = 0;
        while (used >> current & 1) ++current;
        c.Put(setup, test::Vp9Setup(p, static_cast<u32>(size), after_key, after_shown, f.resilient).d.data(), 0x100);
        c.Put(probs, test::Vp9ProbTable(p, q).d.data(), 0xEA0);
        c.Put(stream, data, size);
        c.Method(0x200, 9);
        c.Address(0x404, setup);
        c.Address(0x408, stream);
        c.Address(0x5C0, probs);
        c.Address(0x5C4, counters);
        c.Address(0x5C8, segments[segment & 1]);
        c.Address(0x5CC, segments[~segment & 1]);
        c.Address(0x5D4, motion[n & 1]);
        c.Address(0x5D8, motion[~n & 1]);
        const auto chroma = [](u32 w, u32 h) { return ((w + 63) & ~63u) * ((h + 31) & ~31u); };
        for (u32 i = 0; i < 3; ++i) if (p.ref[i]) { const u32 at = surface[where[p.ref[i].get()]]; c.Address(0x430 + i * 4, at); c.Address(0x474 + i * 4, at + chroma(p.ref[i]->width, p.ref[i]->height)); }
        c.Address(0x43C, surface[current]);
        c.Address(0x480, surface[current] + chroma(p.width, p.height));
        c.Run(0xF0);
        if (p.seg_update_map) ++segment;
        const auto got = c.Get(counters, 0x33D0);
        u32 zero[7][3][2];
        std::memcpy(zero, got.data(), sizeof zero);
        bool same = !std::memcmp(&got[sizeof zero], counts.y_mode, sizeof counts.y_mode) && !std::memcmp(&got[0x6D0], counts.coef, sizeof counts.coef) && !std::memcmp(&got[0x2AD0], counts.eob_branch, sizeof counts.eob_branch);
        for (int i = 0; i < 7; ++i) same &= zero[i][0][0] == counts.inter_mode[i][2] && zero[i][1][0] == counts.inter_mode[i][0] && zero[i][2][0] == counts.inter_mode[i][1] && zero[i][2][1] == counts.inter_mode[i][3];
        bad += !same || !SameAsSurface(c, *alone, alone->stride(0), alone->stride(1), surface[current], surface[current] + chroma(p.width, p.height), (p.width + 63) & ~63u, p.width, p.height);
        ++n;
        where[alone.get()] = current;
        after_key = p.key_frame || p.intra_only;
        after_shown = f.shown;
    };
    s.DecodeIvf(d);
    ++checks;
    if (bad || !n || !c.reports.empty()) ++failures, std::printf("FAIL %s through NVDEC: %u of %u pictures differ %s\n", name.c_str(), bad, n, c.reports.empty() ? "" : c.reports[0].c_str());
}

// VIC's configuration, by fields: ConfigStruct with one or two slots.
struct VicConfig {
    test::Bytes b{0x610};
    void Set(size_t at, u32 from, u32 n, u64 v) { u64 w; std::memcpy(&w, &b.d[at], 8); const u64 m = ((u64{1} << n) - 1) << from; w = (w & ~m) | (v << from & m); std::memcpy(&b.d[at], &w, 8); }
    void Surface(size_t at, u32 format, bool block, u32 w, u32 h, u32 luma_pixels, u32 chroma_pixels, u32 loc_x = 0, u32 loc_y = 1) {
        Set(at, 0, 7, format); Set(at, 7, 2, loc_x); Set(at, 9, 2, loc_y); Set(at, 11, 4, block); Set(at, 15, 4, block);
        Set(at, 32, 14, w - 1); Set(at, 46, 14, h - 1);
        Set(at + 8, 0, 14, luma_pixels - 1); Set(at + 8, 14, 14, h - 1); Set(at + 8, 32, 14, chroma_pixels - 1); Set(at + 8, 46, 14, h / 2 - 1);
    }
    void Target(u32 l, u32 t, u32 r, u32 b2) { Set(0x18, 0, 14, l); Set(0x18, 16, 14, r); Set(0x18, 32, 14, t); Set(0x18, 48, 14, b2); }
    size_t Slot(u32 i, double sl, double st, double sr, double sb, u32 dl, u32 dt, u32 dr, u32 db) {
        const size_t at = 0x90 + i * 0xB0;
        Set(at, 0, 1, 1);
        Set(at + 0x10, 32, 10, 1023); Set(at + 0x10, 42, 1, 1);
        Set(at + 0x20, 0, 30, static_cast<u64>(sl * 65536)); Set(at + 0x20, 32, 30, static_cast<u64>(sr * 65536));
        Set(at + 0x28, 0, 30, static_cast<u64>(st * 65536)); Set(at + 0x28, 32, 30, static_cast<u64>(sb * 65536));
        Set(at + 0x30, 0, 14, dl); Set(at + 0x30, 16, 14, dr); Set(at + 0x30, 32, 14, dt); Set(at + 0x30, 48, 14, db);
        return at;
    }
    void Matrix(size_t at, const double (&m)[3][4], u32 shift) { // factors, and offsets of 0..1
        for (u32 c = 0; c < 4; ++c)
            for (u32 r = 0; r < 3; ++r) Set(at + c * 8, r * 20, 20, static_cast<u64>(static_cast<i64>(std::lround(c < 3 ? m[r][c] * 256 * (1 << shift) : m[r][c] * 1023 * 256))));
        Set(at, 60, 4, shift);
        Set(at + 8, 63, 1, 1);
    }
};

void VicTests(bool thread) {
    Console c(thread);
    constexpr u32 w = 130, h = 66, pitch = 192, chroma = pitch * 96;
    const u32 config = c.Buffer(0x1000), in = c.Buffer(0x10000), in2 = c.Buffer(0x20000), out = c.Buffer(0x40000);
    std::vector<u8> y(w * h), uv(w * h / 2);
    std::mt19937 r(3);
    for (u32 j = 0; j < h; ++j) for (u32 i = 0; i < w; ++i) y[j * w + i] = static_cast<u8>(16 + (i * 3 + j * 5 + r() % 9) % 220);
    for (u32 j = 0; j < h / 2; ++j) for (u32 i = 0; i < w; ++i) uv[j * w + i] = static_cast<u8>(40 + (i / 2 * (i & 1 ? 2 : 3) + j * 3) % 170);
    video::WritePlane(c.host.io, c.io + in, {true, 1, pitch}, w, h, y.data());
    video::WritePlane(c.host.io, c.io + in + chroma, {true, 1, pitch}, w, h / 2, uv.data());
    const auto run = [&](VicConfig& v, std::initializer_list<u32> inputs) {
        c.Put(config, v.b.d.data(), 0x610);
        c.Method(0x200, 0);
        c.Method(0x704, 0x610 / 16 << 16);
        c.Address(0x708, config);
        u32 slot = 0;
        for (const u32 at : inputs) { c.Address(0x400 + slot * 0x60, at); c.Address(0x404 + slot * 0x60, at + chroma); ++slot; }
        c.Address(0x720, out);
        c.Address(0x724, out + 0x20000);
        c.Run(0x5D);
    };
    { // a copy out of the decoder's layout
        VicConfig v;
        v.Surface(0x20, 67, false, w, h, 256, 128);
        v.Target(0, 0, w - 1, h - 1);
        const size_t s = v.Slot(0, 0, 0, w - 1, h - 1, 0, 0, w - 1, h - 1);
        v.Surface(s + 0x40, 67, true, w, h, pitch, pitch / 2);
        run(v, {in});
        std::vector<u8> a(w * h), b(w * h / 2);
        video::ReadPlane(c.host.io, c.io + out, {false, 0, 256}, w, h, a.data());
        video::ReadPlane(c.host.io, c.io + out + 0x20000, {false, 0, 256}, w, h / 2, b.data());
        CHECK(a == y && b == uv, "VIC copies NV12 out of the decoder's layout");
    }
    // BT.709, limited range, against arithmetic
    const double k = 255.0 / 219, m709[3][4] = {{k, 0, 1.5748 * 255 / 224, 0}, {k, -0.1873 * 255 / 224, -0.4681 * 255 / 224, 0}, {k, 1.8556 * 255 / 224, 0, 0}};
    double m[3][4];
    for (int i = 0; i < 3; ++i) { std::copy(m709[i], m709[i] + 3, m[i]); m[i][3] = -(m[i][0] * 16 + (m[i][1] + m[i][2]) * 128) / 255; }
    const auto expected = [&](double yy, double u, double v, int ch) { return std::clamp((m[ch][0] * yy + m[ch][1] * u + m[ch][2] * v) + m[ch][3] * 255, 0.0, 255.0); };
    for (const u32 format : {31u, 32u}) {
        VicConfig v;
        v.Surface(0x20, format, true, w, h, 192, 1);
        v.Target(0, 0, w - 1, h - 1);
        const size_t s = v.Slot(0, 0, 0, w - 1, h - 1, 0, 0, w - 1, h - 1);
        v.Surface(s + 0x40, 67, true, w, h, pitch, pitch / 2, 0, 0);
        v.Matrix(s + 0x60, m, 6);
        run(v, {in});
        const auto px = c.Plane(out, 192 * 4, w * 4, h);
        double worst = 0;
        for (u32 j = 0; j < h; j += 2)
            for (u32 i = 0; i < w; i += 2) // where a chroma sample lies on the luma sample
                for (int ch = 0; ch < 3; ++ch)
                    worst = std::max(worst, std::abs(px[(j * w + i) * 4 + static_cast<size_t>(format == 31 ? ch : 2 - ch)] - expected(y[j * w + i], uv[j / 2 * w + i], uv[j / 2 * w + i + 1], ch)));
        CHECK(worst <= 1.6 && px[3] == 255, "VIC to RGB (format %u): off by up to %.2f", format, worst);
    }
    { // twice the size into a part of the output, over another picture that is half there; the rest of the output stays
        std::vector<u8> red(64 * 64 * 4), before(256 * 144 * 4, 77);
        for (size_t i = 0; i < red.size(); i += 4) { red[i] = 200; red[i + 1] = static_cast<u8>(i / 4 % 64 * 2); red[i + 2] = 10; red[i + 3] = 255; }
        video::WritePlane(c.host.io, c.io + in2, {false, 0, 256}, 256, 64, red.data());
        c.Put(out, before.data(), before.size());
        VicConfig v;
        v.Surface(0x20, 31, false, 256, 144, 256, 1);
        v.Target(16, 8, 16 + 127, 8 + 127);
        for (u32 i = 0; i < 2; ++i) {
            const size_t s = v.Slot(i, 0, 0, 63, 63, 16, 8, 16 + 127, i ? 8 + 63 : 8 + 127);
            v.Surface(s + 0x40, 31, false, 64, 64, 64, 1);
            v.Set(s + 0xA0, 0, 10, i ? 512 : 1023);  // K1
            v.Set(s + 0xA0, 16, 10, i ? 511 : 0);    // K2
            v.Set(s + 0xA0, 36, 3, 1);               // destination: K2
            if (i) { v.Set(s + 0xA8, 0, 1, 0); }
        }
        run(v, {in2, in2});
        const auto px = c.Get(out, 256 * 144 * 4);
        const auto at = [&](u32 x, u32 yy) { return &px[(yy * 256 + x) * 4]; };
        bool rest = true;
        for (u32 j = 0; j < 144; ++j) for (u32 i = 0; i < 256; ++i) if (i < 16 || i > 143 || j < 8 || j > 135) rest &= at(i, j)[0] == 77;
        CHECK(rest, "VIC leaves what is outside its rectangle");
        bool ramp = true;
        for (u32 i = 17; i < 143; ++i) ramp &= at(i, 100)[1] >= at(i - 1, 100)[1] && at(i, 100)[1] - at(i - 1, 100)[1] <= 2;
        CHECK(ramp && at(16, 100)[1] == 0 && at(143, 100)[1] == 126 && std::abs(at(80, 100)[0] - 200) <= 1, "VIC doubles a ramp");
        CHECK(std::abs(at(80, 20)[0] - 200) <= 1 && std::abs(at(80, 20)[1] - at(80, 100)[1]) <= 2, "VIC blends two pictures by constants");
    }
    CHECK(c.reports.empty(), "VIC reported: %s", c.reports.empty() ? "" : c.reports[0].c_str());
}

struct Film { const char* name; size_t pictures; u64 hash; };
constexpr Film kAv1[] = {
    {"av1_10bit.ivf", 25, 0x316EBD00BFB0AF2CULL},
    {"av1_12bit.ivf", 15, 0x21780AA2FAC4BC2AULL},
    {"av1_422.ivf", 15, 0x3FBFAE3EA1393ED8ULL},
    {"av1_deltas.ivf", 25, 0x5D043EB77D828E79ULL},
    {"av1_grain.ivf", 25, 0x7D62946B5621934CULL},
    {"av1_grain10.ivf", 25, 0x2CDE31C6A9A9903DULL},
    {"av1_grey.ivf", 15, 0xDE735A77D68947DBULL},
    {"av1_lossless.ivf", 3, 0x2F7B6FFF4038A070ULL},
    {"av1_matrices.ivf", 25, 0x18BEBCB5ADBB9D9BULL},
    {"av1_screen.ivf", 25, 0xECA743F0BE070140ULL},
    {"av1_screen444.ivf", 25, 0xA54F934656781222ULL},
    {"av1_segments.ivf", 25, 0x0E4594478A5DC97EULL},
    {"av1_sizes.ivf", 35, 0x6761889D164300BFULL},
    {"av1_small.ivf", 25, 0x2315313E0282FDC3ULL},
    {"av1_superres.ivf", 35, 0xC1FBFAC808417941ULL},
    {"av1_tiles.ivf", 25, 0xE0397D66EAFFA120ULL},
    {"av1_tiny.ivf", 10, 0x3A55E6B15515FF45ULL},
    {"av1_tools.ivf", 25, 0x77E2806AB7549C27ULL},
};
constexpr Film kFilms[] = {
    {"baseline.264", 24, 0x7EC754F92F6F8BCDULL},
    {"high_cabac.264", 24, 0xD9EB3A6E97EC31DCULL},
    {"high_cavlc_jvt.264", 24, 0x07E3DB17DD773B7FULL},
    {"main_temporal_slices.264", 24, 0x93013696B18AC303ULL},
    {"pcm_cabac.264", 1, 0xC7981FBF62A7C452ULL},
    {"syntax_11.264", 14, 0xA1C8D91132385E33ULL},
    {"syntax_18.264", 14, 0x0CA417D50DEE981EULL},
    {"syntax_3.264", 16, 0x07CF41C105DF4B6FULL},
    {"syntax_5.264", 16, 0x71AFF4462EADD905ULL},
    {"syntax_7.264", 14, 0xEFEBEDAB1FEC9824ULL},
    {"vp9_altref.ivf", 24, 0xD745F0A060F79391ULL},
    {"vp9_lossless.ivf", 2, 0x9EA1A10E2C0E978EULL},
    {"vp9_segments.ivf", 16, 0x7800DCE08C1BDBA3ULL},
    {"vp9_sizes.ivf", 24, 0x4B447AE93AE01667ULL},
    {"vp9_tiles.ivf", 5, 0xBED8EE525CC7E6A1ULL},
};
} // namespace

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    const std::string dir = argv[1];
    const u32 damaged = argc > 2 ? static_cast<u32>(std::stoul(argv[2])) : 25;
    std::mt19937 random(7);
    VicTests(false);
    VicTests(true);
    for (const Film& f : kFilms) {
        std::ifstream in(dir + "/" + f.name, std::ios::binary);
        const std::vector<u8> d((std::istreambuf_iterator<char>(in)), {});
        const bool vp9 = std::string(f.name).ends_with(".ivf");
        g_hash = 0xCBF29CE484222325ull;
        size_t n = 0;
        const std::string e = vp9 ? DecodeVp9File(d, n) : DecodeH264File(d, n);
        ++checks;
        if (!e.empty() || n != f.pictures || g_hash != f.hash) ++failures, std::printf("FAIL %s: %zu pictures, 0x%016llX %s\n", f.name, n, static_cast<unsigned long long>(g_hash), e.c_str());
        if (vp9) Vp9Engine(f.name, d, checks & 1);
        else H264Engine(f.name, d, checks & 1);
        // damaged: no crash, and no reading outside what there is (with the sanitisers)
        for (u32 k = 0; k < damaged && d.size() > 200; ++k) {
            auto bad = d;
            for (u32 b = 1 + random() % 12; b; --b) bad[60 + random() % (bad.size() - 60)] = static_cast<u8>(random());
            size_t m = 0;
            vp9 ? DecodeVp9File(bad, m) : DecodeH264File(bad, m);
        }
    }
    for (const Film& f : kAv1) {
        std::ifstream in(dir + "/" + f.name, std::ios::binary);
        const std::vector<u8> d((std::istreambuf_iterator<char>(in)), {});
        struct Way { int helpers; bool ahead, plain; };
        for (const Way& w : {Way{0, false, false}, {0, false, true}, {1, true, false}, {4, true, false}}) {
            video::av1::UsePlainDsp(w.plain);
            g_hash = 0xCBF29CE484222325ull;
            size_t n = 0;
            const std::string e = DecodeAv1File(d, n, w.helpers, w.ahead);
            ++checks;
            if (!e.empty() || n != f.pictures || g_hash != f.hash) ++failures, std::printf("FAIL %s (%d helpers%s): %zu pictures, 0x%016llX %s\n", f.name, w.helpers, w.plain ? ", plain" : "", n, static_cast<unsigned long long>(g_hash), e.c_str());
        }
        video::av1::UsePlainDsp(false);
        for (u32 k = 0; k < damaged / 8 && d.size() > 200; ++k) {
            auto bad = d;
            for (u32 b = 1 + random() % 12; b; --b) bad[44 + random() % (bad.size() - 44)] = static_cast<u8>(random());
            size_t m = 0;
            DecodeAv1File(bad, m, static_cast<int>(k % 4), k & 1);
        }
    }
    Hurried(dir);
    Movies(dir);
    std::printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
