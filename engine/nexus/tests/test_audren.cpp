// SPDX-License-Identifier: GPL-3.0-or-later
// The audio renderer (audio/renderer.h) driven with update buffers built here byte by byte: every sample
// format, ADPCM with its own decoder state, wave buffer queues and loops, pitch and sample rates, filters,
// volumes, sub mixes, splitters (with and without filters), every effect, device and circular buffer sinks,
// the answers (memory pools, voices, effects, sinks), 32 kHz, the revisions' layouts, and refusals.
// tests/test_audren_ipc.c drives the service with libnx's own audio driver instead.
#include <algorithm>
#include <cmath>
#include <numbers>
#include <cstdio>
#include <cstring>
#include <vector>

#include "audio/renderer.h"

using namespace nexus;
using namespace nexus::audio;

static int checks, failures;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL %d: ", __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); } } while (0)

namespace {
constexpr u64 kBase = 0x10000000;
constexpr u32 kUnused = 0x7FFFFFFF;

template <typename T> void Put(std::vector<u8>& b, size_t o, T v) { std::memcpy(b.data() + o, &v, sizeof v); }
template <typename T> T Get(const std::vector<u8>& b, size_t o) { T v; std::memcpy(&v, b.data() + o, sizeof v); return v; }

struct Wave { u64 address = 0, size = 0; i32 start = 0, end = 0; bool loop = false, eos = false; i32 count = 0; u64 context = 0, context_size = 0; u32 loop_start = 0, loop_end = 0; };
struct Filter { bool on = false; double b[3] = {}, a[2] = {}; };
struct In { // one voice of the update
    bool used = false, fresh = false;
    u8 play = 0, format = 2;
    u32 rate = 48000, channels = 1;
    float pitch = 1, volume = 1;
    Filter f[2];
    u64 data = 0, data_size = 0;
    u32 mix = 0;
    i32 splitter = -1;
    Wave wave[4];
    bool sent[4] = {true, true, true, true};
    u32 channel[6] = {};
    u8 flush = 0, flags = 0, quality = 0;
    i32 sort = 0;
};
struct MixIn { bool used = false; float volume = 1; u32 buffers = 2; float g[24][24] = {}; u32 to = kUnused; i32 splitter = -1; };
struct EffectIn { u8 type = 0; bool fresh = false, on = true; i32 mix = 0; u32 order = 0; std::vector<u8> p = std::vector<u8>(0xA0); };
struct Dest { u32 id = 0; float v[24] = {}; u32 mix = kUnused; bool used = true; Filter f[2]; };
struct SinkIn { u8 type = 1; bool used = true; std::vector<u8> inputs{0, 1}; bool downmix = false; float c[4] = {1, 0.707f, 0.251f, 0.707f}; u64 address = 0; u32 size = 0; };

struct Rig {
    std::shared_ptr<FlatMemory> mem = std::make_shared<FlatMemory>(kBase, 0x200000);
    RendererParams p;
    std::unique_ptr<AudioRenderer> r;
    std::vector<In> voices;
    struct Channel { bool used = false; float v[24] = {}; };
    std::vector<Channel> channels;
    std::vector<MixIn> mixes;
    std::vector<EffectIn> effects;
    std::vector<std::vector<i32>> splitters;
    std::vector<Dest> dests;
    std::vector<SinkIn> sinks;
    u32 pool_state = 4;
    bool only_dirty = false;
    std::vector<u8> out;

    explicit Rig(u32 rev = 5, u32 voices_n = 4, u32 effects_n = 0, u32 subs = 0, u32 rate = 48000) {
        p.sample_rate = rate;
        p.sample_count = rate / 200;
        p.mix_buffers = 24;
        p.sub_mixes = subs;
        p.voices = voices_n;
        p.sinks = 1;
        p.effects = effects_n;
        p.splitter_infos = 4;
        p.splitter_destinations = 8;
        p.revision = (rev == 16 ? 0x00764552u : 0x00564552u) | ('0' + rev) << 24; // (the Switch 2's has a small v)
        r = std::make_unique<AudioRenderer>(p, mem);
        voices.resize(voices_n);
        channels.resize(voices_n);
        mixes.resize(subs + 1);
        mixes[0].used = true;
        effects.resize(effects_n);
        sinks.resize(1);
        out.resize(0x20000);
    }
    u32 Rev() const { return p.Revision(); }
    static void PutFilter(std::vector<u8>& b, size_t o, const Filter& f, bool floats) {
        b[o] = f.on;
        for (u32 i = 0; i < 3; ++i) if (floats) Put<float>(b, o + 4 + 4 * i, static_cast<float>(f.b[i])); else Put<i16>(b, o + 2 + 2 * i, static_cast<i16>(std::lrint(f.b[i] * 16384)));
        for (u32 i = 0; i < 2; ++i) if (floats) Put<float>(b, o + 16 + 4 * i, static_cast<float>(f.a[i])); else Put<i16>(b, o + 8 + 2 * i, static_cast<i16>(std::lrint(f.a[i] * 16384)));
    }
    std::vector<u8> Build() {
        std::vector<u8> b(0x40);
        auto add = [&](size_t n) { const size_t o = b.size(); b.resize(o + n); return o; };
        Put<u32>(b, 0, p.revision);
        Put<u32>(b, 4, 0x10);
        size_t o = add(0x10);
        Put<u32>(b, o, p.revision);
        const u32 pools = p.effects + 4 * p.voices;
        Put<u32>(b, 8, pools * 0x20);
        o = add(pools * 0x20);
        Put<u64>(b, o, kBase); Put<u64>(b, o + 8, u64{0x200000}); Put<u32>(b, o + 0x10, pool_state);
        Put<u32>(b, 0x10, p.voices * 0x70);
        for (u32 k = 0; k < p.voices; ++k) {
            o = add(0x70);
            Put<u32>(b, o, k);
            std::memcpy(b.data() + o + 4, channels[k].v, sizeof channels[k].v);
            b[o + 0x64] = channels[k].used;
        }
        const bool v2 = Rev() >= 15;
        Put<u32>(b, 0xC, p.voices * (v2 ? 0x188 : 0x170));
        for (u32 k = 0; k < p.voices; ++k) {
            In& v = voices[k];
            o = add(v2 ? 0x188 : 0x170);
            Put<u32>(b, o, v.used ? k : 0); // (libnx leaves an unused entry's id 0)
            b[o + 8] = v.fresh; b[o + 9] = v.used; b[o + 0xA] = v.play; b[o + 0xB] = v.format;
            Put<u32>(b, o + 0xC, v.rate); Put<i32>(b, o + 0x14, v.sort); Put<u32>(b, o + 0x18, v.channels);
            Put<float>(b, o + 0x1C, v.pitch); Put<float>(b, o + 0x20, v.volume);
            for (u32 i = 0; i < 2; ++i) PutFilter(b, o + 0x24 + i * (v2 ? 0x18 : 0xC), v.f[i], v2);
            size_t q = o + (v2 ? 0x60 : 0x48);
            Put<u64>(b, q, v.data); Put<u64>(b, q + 8, v.data_size); Put<u32>(b, q + 0x10, v.mix); Put<i32>(b, q + 0x14, v.splitter);
            for (u32 i = 0; i < 4; ++i) {
                const size_t w = q + 0x18 + i * 0x38;
                const Wave& x = v.wave[i];
                Put<u64>(b, w, x.address); Put<u64>(b, w + 8, x.size); Put<i32>(b, w + 0x10, x.start); Put<i32>(b, w + 0x14, x.end);
                b[w + 0x18] = x.loop; b[w + 0x19] = x.eos; b[w + 0x1A] = v.sent[i];
                Put<i32>(b, w + 0x1C, x.count); Put<u64>(b, w + 0x20, x.context); Put<u64>(b, w + 0x28, x.context_size); Put<u32>(b, w + 0x30, x.loop_start); Put<u32>(b, w + 0x34, x.loop_end);
                v.sent[i] = true;
            }
            const size_t t = q + 0x18 + 4 * 0x38;
            for (u32 i = 0; i < 6; ++i) Put<u32>(b, t + 4 * i, v.channel[i]);
            b[t + 0x19] = v.flush; b[t + 0x1C] = v.flags; b[t + 0x1E] = v.quality;
            v.fresh = false;
            v.flush = 0;
        }
        Put<u32>(b, 0x14, p.effects * 0xC0);
        for (EffectIn& e : effects) {
            o = add(0xC0);
            b[o] = e.type; b[o + 1] = e.fresh; b[o + 2] = e.on;
            Put<i32>(b, o + 4, e.mix); Put<u32>(b, o + 0x18, e.order);
            std::memcpy(b.data() + o + 0x20, e.p.data(), 0xA0);
            e.fresh = false;
        }
        const size_t before = b.size();
        if (!splitters.empty() || !dests.empty()) {
            o = add(0x20);
            std::memcpy(b.data() + o, "SNDH", 4);
            Put<u32>(b, o + 4, static_cast<u32>(splitters.size())); Put<u32>(b, o + 8, static_cast<u32>(dests.size()));
            for (u32 k = 0; k < splitters.size(); ++k) {
                const u32 n = static_cast<u32>(splitters[k].size());
                o = add(0x1C + 4 * n);
                std::memcpy(b.data() + o, "SNDI", 4);
                Put<u32>(b, o + 4, k); Put<u32>(b, o + 8, p.sample_rate); Put<u32>(b, o + 0xC, n);
                for (u32 i = 0; i < n; ++i) Put<i32>(b, o + 0x10 + 4 * i, splitters[k][i]);
            }
            const u32 filter = Rev() >= 15 ? 0x18 : Rev() >= 12 ? 0xC : 0, size = Rev() >= 15 ? 0xA8 : Rev() >= 12 ? 0x90 : 0x70;
            for (const Dest& d : dests) {
                o = add(size);
                std::memcpy(b.data() + o, "SNDD", 4);
                Put<u32>(b, o + 4, d.id);
                std::memcpy(b.data() + o + 8, d.v, sizeof d.v);
                Put<u32>(b, o + 0x68, d.mix);
                for (u32 i = 0; i < 2 && filter; ++i) PutFilter(b, o + 0x6C + i * filter, d.f[i], Rev() >= 15);
                b[o + 0x6C + 2 * filter] = d.used;
            }
            b.resize((b.size() + 15) & ~size_t{15});
        }
        Put<u32>(b, 0x24, static_cast<u32>(b.size() - before));
        const size_t mix_at = b.size();
        if (only_dirty) { o = add(0x20); std::memcpy(b.data() + o, "MIXD", 4); Put<u32>(b, o + 4, static_cast<u32>(mixes.size())); }
        for (u32 k = 0; k < mixes.size(); ++k) {
            const u32 id = only_dirty ? static_cast<u32>(mixes.size()) - 1 - k : k; // (any order)
            const MixIn& m = mixes[id];
            o = add(0x930);
            Put<float>(b, o, m.volume); Put<u32>(b, o + 4, p.sample_rate); Put<u32>(b, o + 8, m.buffers); b[o + 0xC] = m.used; b[o + 0xD] = 1; Put<u32>(b, o + 0x10, id);
            std::memcpy(b.data() + o + 0x24, m.g, sizeof m.g);
            Put<u32>(b, o + 0x924, m.to); Put<i32>(b, o + 0x928, m.splitter);
        }
        Put<u32>(b, 0x18, static_cast<u32>(b.size() - mix_at));
        Put<u32>(b, 0x1C, p.sinks * 0x140);
        for (const SinkIn& s : sinks) {
            o = add(0x140);
            b[o] = s.type; b[o + 1] = s.used;
            if (s.type == 1) {
                std::strcpy(reinterpret_cast<char*>(b.data() + o + 0x20), "MainAudioOut");
                Put<u32>(b, o + 0x120, static_cast<u32>(s.inputs.size()));
                std::memcpy(b.data() + o + 0x124, s.inputs.data(), s.inputs.size());
                b[o + 0x12B] = s.downmix;
                std::memcpy(b.data() + o + 0x12C, s.c, 16);
            } else {
                Put<u64>(b, o + 0x20, s.address); Put<u32>(b, o + 0x28, s.size); Put<u32>(b, o + 0x2C, static_cast<u32>(s.inputs.size())); Put<u32>(b, o + 0x30, p.sample_count);
                b[o + 0x38] = 2;
                std::memcpy(b.data() + o + 0x3C, s.inputs.data(), s.inputs.size());
            }
        }
        Put<u32>(b, 0x20, 0x10);
        add(0x10);
        Put<u32>(b, 0x3C, static_cast<u32>(b.size()));
        return b;
    }
    std::string Update() {
        std::vector<u8> perf;
        return r->Update(Build(), out, perf);
    }
    void Ok(int line) { const std::string e = Update(); ++checks; if (!e.empty()) { ++failures; std::printf("FAIL %d: update refused: %s\n", line, e.c_str()); } }
    std::vector<float> Frame() { std::vector<float> f; r->Frame(f); return f; }
    std::vector<float> Left(u32 frames, u32 side = 0) {
        std::vector<float> all;
        for (u32 k = 0; k < frames; ++k) { auto f = Frame(); for (size_t i = side; i < f.size(); i += 2) all.push_back(f[i]); }
        return all;
    }
    size_t VoiceOut(u32 k) const { return 0x40 + size_t{p.effects + 4 * p.voices} * 0x10 + k * 0x10; }
    u64 Played(u32 k) const { return Get<u64>(out, VoiceOut(k)); }
    u32 Consumed(u32 k) const { return Get<u32>(out, VoiceOut(k) + 8); }
    size_t EffectOut(u32 k) const { return VoiceOut(p.voices) + k * (Rev() >= 9 ? 0x90 : 0x10); }
    size_t SinkOut(u32 k) const { return EffectOut(p.effects) + k * 0x20; }

    // voice k on channel resource k, to a mix's buffers 0 and 1 with volumes l and r
    In& Voice(u32 k, float l = 1, float rgt = 1) {
        In& v = voices[k];
        v.used = v.fresh = true;
        v.channel[0] = k;
        channels[k].used = true;
        channels[k].v[0] = l;
        channels[k].v[1] = rgt;
        return v;
    }
    template <typename T> u64 Store(u64 off, const std::vector<T>& d) { mem->Write(kBase + off, d.data(), d.size() * sizeof(T)); return kBase + off; }
    void Queue(In& v, u32 slot, u64 address, u64 bytes, i32 samples) { v.wave[slot] = {}; v.wave[slot].address = address; v.wave[slot].size = bytes; v.wave[slot].end = samples; v.sent[slot] = false; }
};
#define OK(rig) (rig).Ok(__LINE__)

std::vector<i16> Ramp(u32 n, i32 from = 100, i32 step = 10) { std::vector<i16> v(n); for (u32 k = 0; k < n; ++k) v[k] = static_cast<i16>(from + static_cast<i32>(k) * step); return v; }
std::vector<i16> Sine(u32 n, double hz, double rate, double amp) { std::vector<i16> v(n); for (u32 k = 0; k < n; ++k) v[k] = static_cast<i16>(std::lrint(amp * std::sin(2 * std::numbers::pi * hz * k / rate))); return v; }
bool Near(const std::vector<float>& a, size_t at, const std::vector<i16>& b, size_t n, float eps = 0.01f) {
    if (a.size() < at + n) return false;
    for (size_t k = 0; k < n; ++k) if (std::abs(a[at + k] - b[k]) > eps) { std::printf("  differs at %zu: %f, %d\n", k, a[at + k], b[k]); return false; }
    return true;
}
double Rms(const std::vector<float>& a, size_t from, size_t to) { double s = 0; for (size_t k = from; k < to; ++k) s += double{a[k]} * a[k]; return std::sqrt(s / static_cast<double>(to - from)); }

void Formats() {
    const auto want = Ramp(480);
    for (u8 f = 1; f <= 5; ++f) {
        Rig g;
        In& v = g.Voice(0, 1, 0.5f);
        v.format = f;
        std::vector<u8> bytes;
        std::vector<i16> expect = want;
        for (i16 s : want) {
            u8 b[4];
            u32 n = 0;
            if (f == 1) { b[0] = static_cast<u8>(s >> 8); n = 1; }
            if (f == 2) { std::memcpy(b, &s, 2); n = 2; }
            if (f == 3) { const i32 x = s * 256; std::memcpy(b, &x, 4); n = 3; }
            if (f == 4) { const i32 x = s * 65536; std::memcpy(b, &x, 4); n = 4; }
            if (f == 5) { const float x = s / 32768.0f; std::memcpy(b, &x, 4); n = 4; }
            bytes.insert(bytes.end(), b, b + n);
        }
        if (f == 1) for (i16& s : expect) s = static_cast<i16>((s >> 8) * 256);
        g.Queue(v, 0, g.Store(0x1000, bytes), bytes.size(), 480);
        OK(g);
        CHECK(Get<u32>(g.out, 0x40) == 5, "the memory pool is attached (%u)", Get<u32>(g.out, 0x40));
        const auto l = g.Left(2);
        CHECK(Near(l, 0, expect, 480), "sample format %u", f);
        OK(g);
        CHECK(g.Played(0) == 480 && g.Consumed(0) == 1, "format %u: 480 samples played, one buffer consumed (%llu, %u)", f, (unsigned long long)g.Played(0), g.Consumed(0));
        CHECK(Get<u64>(g.out, g.SinkOut(1) + 0x10 + 0xB0) == 2, "revision 5: two frames rendered");
    }
}

// Made here with its samples: pair 0 predicts nothing, so a nibble is a sample; pair 1 predicts half of the
// last sample and a quarter of the one before (11 fraction bits, rounded).
void Adpcm() {
    Rig g;
    std::vector<i16> coef(16, 0);
    coef[2] = 1024;
    coef[3] = 512;
    std::vector<u8> data;
    std::vector<i16> expect;
    i32 last = 0, before = 0;
    for (u32 f = 0; f < 40; ++f) {
        const u32 pair = f & 1, shift = 3 + f % 6;
        data.push_back(static_cast<u8>(pair << 4 | shift));
        for (u32 k = 0; k < 14; k += 2) {
            u8 b = 0;
            for (u32 h = 0; h < 2; ++h) {
                const i32 nib = static_cast<i32>((f * 5 + k + h * 3) % 16) - 8;
                b = static_cast<u8>(b << 4 | (nib & 15));
                const i32 y = nib * (1 << shift) + (pair ? static_cast<i32>(std::floor((last * 1024.0 + before * 512.0 + 1024) / 2048)) : 0);
                before = last;
                last = y;
                expect.push_back(static_cast<i16>(last));
            }
            data.push_back(b);
        }
    }
    In& v = g.Voice(0);
    v.format = 6;
    v.data = g.Store(0x500, coef);
    v.data_size = 32;
    g.Queue(v, 0, g.Store(0x1000, data), data.size(), 560);
    OK(g);
    CHECK(Near(g.Left(2), 0, expect, 480), "ADPCM decodes to the encoder's samples across frames and packets");
    OK(g);
    CHECK(g.Played(0) == 480 && g.Consumed(0) == 0, "ADPCM: still in its buffer");
    // a start in the middle, with the decoder's state given: pair 1 needs the sample before
    Rig h;
    In& w = h.Voice(0);
    w.format = 6;
    w.data = h.Store(0x500, coef);
    w.data_size = 32;
    h.Store(0x1000, data);
    const std::vector<i16> context{static_cast<i16>(data[8 * 3]), expect[14 * 3 - 1], expect[14 * 3 - 2]};
    h.Queue(w, 0, kBase + 0x1000 + 8 * 3, data.size() - 8 * 3, 560 - 42);
    w.wave[0].context = h.Store(0x600, context);
    w.wave[0].context_size = 6;
    OK(h);
    CHECK(Near(h.Left(1), 0, std::vector<i16>(expect.begin() + 42, expect.end()), 240), "ADPCM with a context continues from its samples");
}

void Queues() {
    const auto a = Ramp(100, 1000, 1), b = Ramp(300, -5000, 3), c = Ramp(1000, 200, -1);
    Rig g;
    In& v = g.Voice(0);
    g.Queue(v, 0, g.Store(0x1000, a), 200, 100);
    g.Queue(v, 1, g.Store(0x2000, b), 600, 300);
    OK(g);
    auto l = g.Left(1);
    CHECK(Near(l, 0, a, 100) && Near(l, 100, b, 140), "two buffers play without a gap");
    OK(g);
    CHECK(g.Consumed(0) == 1 && g.Played(0) == 240, "one consumed after a frame (%u, %llu)", g.Consumed(0), (unsigned long long)g.Played(0));
    g.Queue(v, 2, g.Store(0x3000, c), 2000, 1000);
    v.wave[2].start = 10;
    OK(g);
    l = g.Left(2);
    CHECK(Near(l, 0, std::vector<i16>(b.begin() + 140, b.end()), 160) && Near(l, 160, std::vector<i16>(c.begin() + 10, c.end()), 320), "a buffer queued later follows, from its start offset");
    // paused: silent, and goes on where it was
    v.play = 2;
    OK(g);
    l = g.Left(1);
    CHECK(std::abs(l[0]) > 0 && std::abs(l[239]) < 1 && std::abs(l[1]) < std::abs(l[0]), "pausing fades the last sample out (%f, %f)", l[0], l[239]);
    v.play = 0;
    OK(g);
    l = g.Left(1);
    CHECK(Near(l, 0, std::vector<i16>(c.begin() + 330, c.end()), 240), "and playing goes on where it stopped");
    // stopped: what is queued counts as consumed
    v.play = 1;
    OK(g);
    CHECK(g.Consumed(0) == 3, "stopping gives every buffer back (%u)", g.Consumed(0));
    v.play = 0;
    g.Queue(v, 3, g.Store(0x4000, a), 200, 100);
    OK(g);
    CHECK(g.Played(0) == 0, "a voice started again counts from nothing (%llu)", (unsigned long long)g.Played(0));
    l = g.Left(1);
    CHECK(std::abs(l[99] - a[99]) < 40 && std::abs(l[0] - a[0]) < 1000, "and plays what is queued next, in the next slot");
    OK(g);
    CHECK(g.Played(0) == 100 && g.Consumed(0) == 4, "its samples counted (%llu, %u)", (unsigned long long)g.Played(0), g.Consumed(0));
    { // the end of a stream: the played count starts again
        Rig s;
        In& v2 = s.Voice(0);
        s.Queue(v2, 0, s.Store(0x1000, a), 200, 100);
        v2.wave[0].eos = true;
        s.Queue(v2, 1, s.Store(0x2000, b), 600, 300);
        OK(s);
        s.Frame();
        OK(s);
        CHECK(s.Played(0) == 140, "an end-of-stream buffer resets the played count (%llu)", (unsigned long long)s.Played(0));
    }
    // loops
    Rig h(8);
    In& w = h.Voice(0);
    h.Queue(w, 0, h.Store(0x1000, a), 200, 100);
    w.wave[0].loop = true;
    w.wave[0].count = 2; // three times in all
    h.Queue(w, 1, h.Store(0x2000, b), 600, 300);
    OK(h);
    l = h.Left(2);
    CHECK(Near(l, 0, a, 100) && Near(l, 100, a, 100) && Near(l, 200, a, 100) && Near(l, 300, b, 180), "a loop with a count of 2 plays three times, then the next buffer");
    Rig e(8);
    In& x = e.Voice(0);
    e.Queue(x, 0, e.Store(0x1000, a), 200, 100);
    x.wave[0].loop = true;
    x.wave[0].count = -1;
    x.wave[0].loop_start = 20;
    x.wave[0].loop_end = 50;
    x.flags = 1; // the played count starts again at each loop
    OK(e);
    l = e.Left(1);
    CHECK(Near(l, 0, a, 50) && Near(l, 50, std::vector<i16>(a.begin() + 20, a.end()), 30) && Near(l, 80, std::vector<i16>(a.begin() + 20, a.end()), 30), "a loop region of its own, for ever");
    OK(e);
    CHECK(e.Played(0) == (240 - 50) % 30 && e.Consumed(0) == 0, "the played count starts again at the loop point (%llu)", (unsigned long long)e.Played(0));
    // revision 4: the loop count field did not exist and loops go on for ever
    Rig o(4);
    In& y = o.Voice(0);
    o.Queue(y, 0, o.Store(0x1000, a), 200, 100);
    y.wave[0].loop = true;
    OK(o);
    l = o.Left(5);
    CHECK(Near(l, 1100, a, 100), "revision 4 loops for ever");
    // flush: the first buffers are given back unplayed
    Rig f;
    In& z = f.Voice(0);
    f.Queue(z, 0, f.Store(0x1000, a), 200, 100);
    f.Queue(z, 1, f.Store(0x2000, b), 600, 300);
    OK(f);
    z.flush = 1;
    OK(f);
    CHECK(f.Consumed(0) == 1 && Near(f.Left(1), 0, b, 240), "flushing one buffer goes to the next");
    // a buffer too small for its samples, and one in unmapped memory: silence, given back
    Rig t;
    In& u = t.Voice(0);
    t.Queue(u, 0, kBase + 0x1000, 100, 100);
    t.Queue(u, 1, 0x500000000, 200, 100);
    OK(t);
    l = t.Left(1);
    OK(t);
    CHECK(Rms(l, 0, 240) == 0 && t.Consumed(0) == 2 && t.r->unreadable() == 1, "bad buffers are silent and given back (%u, %llu)", t.Consumed(0), (unsigned long long)t.r->unreadable());
}

void Resampling() {
    for (u8 q = 0; q < 3; ++q) {
        for (u32 rate : {24000u, 32000u, 44100u, 96000u}) {
            Rig g;
            In& v = g.Voice(0);
            v.rate = rate;
            v.quality = q;
            const auto s = Sine(rate, 440, rate, 10000);
            g.Queue(v, 0, g.Store(0x1000, s), s.size() * 2, static_cast<i32>(s.size()));
            OK(g);
            const auto l = g.Left(100);
            // the same 440 Hz: fitted against sine and cosine
            double a = 0, b = 0, rest = 0;
            const size_t from = 480, to = 24000 - 240 * 2;
            for (size_t k = from; k < to; ++k) { a += l[k] * std::sin(2 * std::numbers::pi * 440 * k / 48000.0); b += l[k] * std::cos(2 * std::numbers::pi * 440 * k / 48000.0); }
            a *= 2.0 / static_cast<double>(to - from); b *= 2.0 / static_cast<double>(to - from);
            for (size_t k = from; k < to; ++k) { const double d = l[k] - a * std::sin(2 * std::numbers::pi * 440 * k / 48000.0) - b * std::cos(2 * std::numbers::pi * 440 * k / 48000.0); rest += d * d; }
            rest = std::sqrt(rest / static_cast<double>(to - from));
            const double amp = std::hypot(a, b);
            CHECK(std::abs(amp - 10000) < 60 && rest < 60, "%u Hz, quality %u: a 440 Hz tone stays one (amplitude %.1f, error %.1f)", rate, q, amp, rest);
            OK(g);
            const double played = static_cast<double>(g.Played(0));
            CHECK(std::abs(played - rate / 2.0) <= 1, "%u Hz: half a second of source samples was used (%.0f)", rate, played);
        }
    }
    Rig g; // pitch 2 at 48 kHz: twice the samples; pitch 0: held
    In& v = g.Voice(0);
    const auto s = Ramp(2000, 0, 4);
    g.Queue(v, 0, g.Store(0x1000, s), 4000, 2000);
    v.pitch = 2;
    v.quality = 2;
    OK(g);
    const auto l = g.Left(2);
    CHECK(std::abs((l[300] - l[299]) - 8) < 0.01f, "pitch 2 steps two samples (%f)", l[300] - l[299]);
    OK(g);
    CHECK(g.Played(0) == 960, "pitch 2 uses 960 samples in two frames");
}

void VolumesAndFilters() {
    std::vector<i16> dc(20000, 10000);
    Rig g;
    In& v = g.Voice(0, 1, 0.25f);
    g.Queue(v, 0, g.Store(0x1000, dc), 40000, 20000);
    v.volume = 0.5f;
    OK(g);
    auto f = g.Frame();
    CHECK(std::abs(f[0] - 5000) < 0.1f && std::abs(f[1] - 1250) < 0.1f, "voice volume times channel volumes (%f, %f)", f[0], f[1]);
    v.volume = 1;
    OK(g);
    f = g.Frame();
    CHECK(f[0] > 5000 && f[0] < 5100 && std::abs(f[478] - 10000) < 0.1f && std::abs(f[240] - 7520) < 30, "a new volume is reached over the frame (%f, %f, %f)", f[0], f[240], f[478]);
    g.channels[0].v[0] = 0.5f; // and of a channel
    OK(g);
    f = g.Frame();
    CHECK(f[0] > 9950 && std::abs(f[478] - 5000) < 0.1f && std::abs(g.Frame()[0] - 5000) < 0.1f, "a channel's new volume too, once (%f, %f)", f[0], f[478]);
    g.channels[0].v[0] = 1;
    OK(g);
    g.Frame();
    g.mixes[0].volume = 0.5f;
    OK(g);
    f = g.Frame();
    CHECK(std::abs(f[478] - 5000) < 0.1f, "the final mix's volume (%f)", f[478]);
    // filters: a one-pole low-pass y = 0.25 x + 0.75 y1 against the same recursion here
    for (u32 rev : {5u, 15u, 16u}) {
        Rig h(rev);
        In& w = h.Voice(0);
        const auto s = Sine(480, 3000, 48000, 8000);
        h.Queue(w, 0, h.Store(0x1000, s), 960, 480);
        w.f[0] = {true, {0.25, 0, 0}, {0.75, 0}};
        w.f[1] = {true, {0.5, 0.25, 0.125}, {-0.5, 0.25}};
        OK(h);
        const auto l = h.Left(2);
        double y1 = 0, x1 = 0, x2 = 0, z1 = 0, z2 = 0, worst = 0;
        for (u32 k = 0; k < 480; ++k) {
            const double y = 0.25 * s[k] + 0.75 * y1;
            y1 = y;
            const double z = 0.5 * y + 0.25 * x1 + 0.125 * x2 - 0.5 * z1 + 0.25 * z2;
            x2 = x1; x1 = y; z2 = z1; z1 = z;
            worst = std::max(worst, std::abs(z - l[k]));
        }
        CHECK(worst < 0.05, "revision %u: two filters in a row (error %f)", rev, worst);
    }
    // a voice that is dropped fades out
    Rig d;
    In& x = d.Voice(0);
    d.Queue(x, 0, d.Store(0x1000, dc), 40000, 20000);
    OK(d);
    d.Frame();
    x.used = false;
    OK(d);
    const auto l = d.Left(2);
    CHECK(l[0] > 9000 && l[0] < 10000 && l[20] < l[0] / 2 && l[479] == 0, "a voice taken away fades out (%f, %f, %f)", l[0], l[20], l[479]);
}

void MixesAndSplitters() {
    std::vector<i16> dc(20000, 8000);
    for (bool dirty : {false, true}) {
        Rig g(dirty ? 7 : 5, 4, 0, 3);
        g.only_dirty = dirty;
        // voice -> mix 2 -> mix 1 -> final, whatever the order of their numbers
        In& v = g.Voice(0, 1, 0);
        v.mix = 2;
        g.Queue(v, 0, g.Store(0x1000, dc), 40000, 20000);
        g.mixes[2].used = g.mixes[1].used = true;
        g.mixes[2].to = 1;
        g.mixes[2].g[0][1] = 0.5f;
        g.mixes[2].volume = 0.5f;
        g.mixes[1].to = 0;
        g.mixes[1].g[1][0] = 1;
        g.mixes[1].g[1][1] = 0.25f;
        OK(g);
        const auto f = g.Frame();
        CHECK(std::abs(f[100] - 2000) < 0.1f && std::abs(f[101] - 500) < 0.1f, "mixes in a chain, %s (%f, %f)", dirty ? "revision 7's changed ones" : "all sent", f[100], f[101]);
    }
    for (u32 rev : {2u, 12u, 15u, 16u}) {
        Rig g(rev, 4, 0, 1);
        In& v = g.Voice(0);
        v.mix = kUnused;
        v.splitter = 1;
        v.channels = 2; // channel 0: destinations 0 and 2 of the list; channel 1: 1 and 3
        std::vector<i16> st;
        for (u32 k = 0; k < 4000; ++k) { st.push_back(1000); st.push_back(4000); }
        g.Queue(v, 0, g.Store(0x1000, st), 16000, 4000);
        g.splitters = {{}, {3, 5, 0, 1}};
        g.dests.resize(4);
        g.dests[0].id = 0; g.dests[0].mix = 1; g.dests[0].v[0] = 1;       // 1000 to mix 1's left
        g.dests[1].id = 1; g.dests[1].mix = 1; g.dests[1].v[1] = 1;       // 4000 to mix 1's right
        g.dests[2].id = 3; g.dests[2].mix = 0; g.dests[2].v[0] = 0.5f;    // 500 to the left
        g.dests[3].id = 5; g.dests[3].mix = 0; g.dests[3].v[1] = 0.25f;   // 1000 to the right
        g.mixes[1].used = true;
        g.mixes[1].splitter = 0;
        g.splitters[0] = {6, 7}; // mix 1's buffers 0 and 1 to the final mix, crossed
        g.dests.resize(6);
        g.dests[4].id = 6; g.dests[4].mix = 0; g.dests[4].v[1] = 1;
        g.dests[5].id = 7; g.dests[5].mix = 0; g.dests[5].v[0] = 1;
        if (rev >= 12) g.dests[5].f[0] = {true, {0.5, 0, 0}, {0, 0}};
        OK(g);
        const auto f = g.Frame();
        const float left = 500 + (rev >= 12 ? 2000.0f : 4000.0f), right = 1000 + 1000;
        CHECK(std::abs(f[200] - left) < 0.5f && std::abs(f[201] - right) < 0.5f, "revision %u: splitters from a voice and from a mix (%f for %f, %f for %f)", rev, f[200], left, f[201], right);
    }
}

void Sinks() {
    // six channels to stereo, and a circular buffer
    Rig g(5, 6);
    std::vector<i16> dc(20000, 1000);
    const u64 at = g.Store(0x1000, dc);
    for (u32 c = 0; c < 6; ++c) {
        In& v = g.Voice(c, 0, 0);
        g.channels[c].v[c] = static_cast<float>(c + 1);
        g.Queue(v, 0, at, 40000, 20000);
    }
    g.mixes[0].buffers = 6;
    g.sinks[0].inputs = {0, 1, 2, 3, 4, 5};
    g.sinks[0].downmix = true;
    float* k = g.sinks[0].c;
    k[0] = 1; k[1] = 0.5f; k[2] = 0.25f; k[3] = 0.125f;
    OK(g);
    auto f = g.Frame();
    CHECK(std::abs(f[0] - (1000 + 1500 + 1000 + 625)) < 0.5f && std::abs(f[1] - (2000 + 1500 + 1000 + 750)) < 0.5f, "six channels to stereo with the guest's shares (%f, %f)", f[0], f[1]);
    Rig h;
    In& v = h.Voice(0, 1, 2);
    h.Queue(v, 0, h.Store(0x1000, Ramp(10000, 1, 1)), 20000, 10000);
    h.sinks[0].type = 2;
    h.sinks[0].address = kBase + 0x100000;
    h.sinks[0].size = 240 * 2 * 2 * 3; // three frames of two channels
    OK(h);
    for (u32 n = 0; n < 4; ++n) h.Frame();
    OK(h);
    CHECK(Get<u32>(h.out, h.SinkOut(0)) == 960, "the circular buffer's position after four frames of three (%u)", Get<u32>(h.out, h.SinkOut(0)));
    std::vector<i16> ring(1440);
    h.mem->Read(kBase + 0x100000, ring.data(), 2880, Access::Read);
    CHECK(ring[0] == 721 && ring[240] == 1442 && ring[480] == 241 && ring[720] == 482, "each channel's frame after the other, round the buffer (%d %d %d %d)", ring[0], ring[240], ring[480], ring[720]);
}

struct EffectRig : Rig {
    std::vector<i16> px;
    EffectRig(u8 type, u32 rev = 5) : Rig(rev, 4, 1, 0) { effects[0].type = type; effects[0].fresh = true; mixes[0].buffers = 4; sinks[0].inputs = {2, 3}; }
    template <typename T> void P(size_t o, T v) { Put<T>(effects[0].p, o, v); }
    void Q(size_t o, double v) { P<i32>(o, static_cast<i32>(std::lrint(v * 16384))); }
    void Channels(u16 n, u16 most = 2) { // buffers 0, 1 in; 2, 3 out
        for (u32 c = 0; c < n; ++c) { P<i8>(c, static_cast<i8>(c)); P<i8>(6 + c, static_cast<i8>(2 + c)); }
        P<u16>(0xC, most); P<u16>(0xE, n);
    }
    void Play(std::vector<i16> s, float l = 1, float rgt = 0) {
        px = std::move(s);
        In& v = Voice(0, l, rgt);
        Queue(v, 0, Store(0x1000, px), px.size() * 2, static_cast<i32>(px.size()));
    }
};
std::vector<i16> Impulse(u32 n, i16 v = 20000) { std::vector<i16> s(n, 0); s[0] = v; return s; }

void Effects() {
    { // buffer mix
        EffectRig g(1);
        g.P<i8>(0, 0); g.P<i8>(0x18, 2); g.P<float>(0x30, 0.5f);
        g.P<i8>(1, 0); g.P<i8>(0x19, 3); g.P<float>(0x34, -0.25f);
        g.P<u32>(0x90, 2);
        g.Play(std::vector<i16>(1000, 4000));
        OK(g);
        CHECK(g.out[g.EffectOut(0)] == 3, "the effect's state: in use (%u)", g.out[g.EffectOut(0)]);
        const auto f = g.Frame();
        CHECK(std::abs(f[10] - 2000) < 0.1f && std::abs(f[11] + 1000) < 0.1f, "buffer mix (%f, %f)", f[10], f[11]);
        g.effects[0].on = false;
        OK(g);
        CHECK(g.out[g.EffectOut(0)] == 4, "a disabled effect: removed (%u)", g.out[g.EffectOut(0)]);
    }
    { // delay: 10 ms, feedback a half, dry and wet full
        EffectRig g(3);
        g.Channels(1);
        g.P<u32>(0x10, 100); g.P<u32>(0x14, 10);
        g.Q(0x18, 48); g.Q(0x1C, 1); g.Q(0x20, 0.5); g.Q(0x24, 1); g.Q(0x28, 1);
        g.Play(Impulse(9600));
        OK(g);
        const auto l = g.Left(8);
        CHECK(std::abs(l[0] - 20000) < 1 && std::abs(l[480] - 20000) < 1 && std::abs(l[960] - 10000) < 1 && std::abs(l[1440] - 5000) < 1 && std::abs(l[700]) < 1, "delay: echoes every 480 samples, each half as loud (%f %f %f %f)", l[0], l[480], l[960], l[1440]);
        g.effects[0].on = false;
        OK(g);
        g.Frame();
    }
    for (u8 type : {u8{4}, u8{5}}) { // the reverbs: something after the pre-delay, 60 dB down after the decay time, no more
        for (double decay : {0.5, 2.0}) {
            EffectRig g(type);
            g.Channels(2);
            if (type == 4) {
                g.Q(0x10, 48); g.P<u32>(0x14, 2); g.Q(0x18, 0.5); g.Q(0x1C, 20); g.P<u32>(0x20, 2); g.Q(0x24, 0.7); g.Q(0x28, decay); g.Q(0x2C, 0.6); g.Q(0x30, 0.5); g.Q(0x34, 1); g.Q(0x38, 1); g.Q(0x3C, 0);
            } else {
                g.P<u32>(0x14, 48000); g.P<float>(0x18, -100); g.P<float>(0x1C, 5000); g.P<float>(0x20, static_cast<float>(decay)); g.P<float>(0x24, 0.6f);
                g.P<float>(0x28, 0); g.P<float>(0x2C, -600); g.P<float>(0x30, 200); g.P<float>(0x34, 100); g.P<float>(0x38, 0.02f); g.P<float>(0x3C, 0.03f); g.P<float>(0x40, 100); g.P<float>(0x44, 0);
            }
            g.Play(Impulse(48000 * 3), 1, 1);
            OK(g);
            const auto l = g.Left(static_cast<u32>(decay * 200 * 1.3));
            CHECK(Rms(l, 0, 950) < 0.01, "reverb %u: silent during the pre-delay (%f)", type, Rms(l, 0, 950));
            // the decay in dB between two windows a tenth to a half of the decay time in
            auto level = [&](double t) { const size_t a = static_cast<size_t>(t * decay * 48000); return 20 * std::log10(Rms(l, a, a + 2400) + 1e-9); };
            const double slope = (level(0.7) - level(0.3)) / 0.4;
            CHECK(level(0.3) > 0 && slope < -45 && slope > -90, "reverb %u: about 60 dB in %.1f s (%.1f dB, %.1f dB at 0.3)", type, decay, slope, level(0.3));
            CHECK(Rms(l, 2000, 6000) < 5000, "reverb %u: not louder than the input (%f)", type, Rms(l, 2000, 6000));
            auto both = g.Frame();
            double cross = 0, own = 1e-9;
            for (u32 k = 0; k < 240; ++k) { cross += both[2 * k] * both[2 * k + 1]; own += both[2 * k] * both[2 * k]; }
            CHECK(std::abs(cross) < own * 0.98, "reverb %u: the two sides differ", type);
        }
    }
    { // biquad, both layouts
        for (u32 rev : {5u, 15u, 16u}) {
            EffectRig g(6, rev);
            g.P<i8>(0, 0); g.P<i8>(6, 2);
            if (rev < 15) { g.P<i16>(0xC, 8192); g.P<i16>(0x12, 8192); g.P<i8>(0x16, 1); } else { g.P<float>(0x10, 0.5f); g.P<float>(0x1C, 0.5f); g.P<i8>(0x24, 1); }
            g.Play(Impulse(480));
            OK(g);
            const auto l = g.Left(1);
            CHECK(std::abs(l[0] - 10000) < 1 && std::abs(l[1] - 5000) < 1 && std::abs(l[3] - 1250) < 1, "revision %u: the biquad effect (%f %f %f)", rev, l[0], l[1], l[3]);
        }
    }
    { // limiter: a loud tone comes out below the threshold, a quiet one unchanged, both by the look-ahead later; statistics
        for (double amp : {4000.0, 30000.0}) {
            EffectRig g(7, 9);
            g.Channels(1);
            g.P<u32>(0x10, 48000); g.P<float>(0x24, 0.05f); g.P<float>(0x28, 0.0005f); g.P<float>(0x2C, 0.5f); g.P<float>(0x30, 1); g.P<float>(0x34, 1); g.P<i32>(0x38, 72); g.P<i32>(0x3C, 240);
            g.P<u8>(0x41, 1);
            g.Play(Sine(48000, 500, 48000, amp));
            OK(g);
            const auto l = g.Left(100);
            float top = 0;
            for (size_t k = 12000; k < 24000; ++k) top = std::max(top, std::abs(l[k]));
            if (amp < 16384) CHECK(Near(l, 72, g.px, 20000, 1), "limiter: a quiet tone passes, delayed by the look-ahead");
            else CHECK(top < 17500 && top > 12000, "limiter: a loud tone is held near the threshold (%f)", top);
            OK(g);
            const size_t e = g.EffectOut(0) + 0x10;
            CHECK(std::abs(Get<float>(g.out, e) - amp / 32768) < 0.01 && (Get<float>(g.out, e + 24) < 0.9f) == (amp > 16384), "limiter statistics: peak %f, least gain %f", Get<float>(g.out, e), Get<float>(g.out, e + 24));
        }
    }
    { // limiter: after a loud part the gain comes back at the release's pace, not at the attack's
        EffectRig g(7, 9);
        g.Channels(1);
        g.P<u32>(0x10, 48000); g.P<float>(0x24, 0.05f); g.P<float>(0x28, 0.0005f); g.P<float>(0x2C, 0.5f); g.P<float>(0x30, 1); g.P<float>(0x34, 1); g.P<i32>(0x38, 72); g.P<i32>(0x3C, 72);
        std::vector<i16> s(24000, 32000);
        for (size_t k = 4800; k < s.size(); ++k) s[k] = 1000;
        g.Play(s);
        OK(g);
        const auto l = g.Left(90);
        CHECK(l[4700] > 15000 && l[4700] < 17500 && l[5100] < 700 && l[7000] > l[5100] && l[21000] > 950, "limiter: released slowly (%f, %f, %f, %f)", l[4700], l[5100], l[7000], l[21000]);
    }
    { // compressor: 4:1 above -20 dB
        EffectRig g(9);
        g.Channels(1);
        g.P<i32>(0x10, 48000); g.P<float>(0x14, -20); g.P<float>(0x18, 4); g.P<i32>(0x1C, 1000); g.P<i32>(0x20, 50000);
        g.Play(std::vector<i16>(48000, 16422)); // -6 dB
        OK(g);
        const auto l = g.Left(60);
        const double db = 20 * std::log10(l[14000] / 32768);
        CHECK(std::abs(db - (-20 + 14.0 / 4)) < 0.1, "compressor: -6 dB becomes -16.5 dB (%.2f)", db);
    }
    { // aux: the guest's processor gets the samples and its answer is mixed in; capture: only the first
        for (u8 type : {u8{2}, u8{8}}) {
            EffectRig g(type);
            const u64 send = kBase + 0x80000, back = kBase + 0x90000;
            g.P<i8>(0, 0); g.P<i8>(1, 1); g.P<i8>(0x18, 2); g.P<i8>(0x19, 3);
            g.P<u32>(0x30, 2); g.P<u32>(0x34, 48000); g.P<u32>(0x38, 240 * 2 * 3); g.P<u32>(0x3C, 2);
            g.P<u64>(0x40, send); g.P<u64>(0x48, send + 0x80); g.P<u64>(0x50, back); g.P<u64>(0x58, back + 0x80);
            g.Play(Ramp(2400, 10, 2), 1, -1);
            OK(g);
            std::vector<i32> answer(240 * 2 * 3);
            for (u32 k = 0; k < answer.size(); ++k) answer[k] = static_cast<i32>(k * 3);
            g.mem->Write(back + 0x80, answer.data(), answer.size() * 4);
            g.Frame();
            const auto f = g.Frame();
            u32 info[2], info2[2];
            g.mem->Read(send + 0x40, info, 8, Access::Read);
            g.mem->Read(back + 0x40, info2, 8, Access::Read);
            std::vector<i32> got(960);
            g.mem->Read(send + 0x80, got.data(), got.size() * 4, Access::Read);
            CHECK(info[1] == 960 && got[0] == 10 && got[240] == -10 && got[480] == 490 && got[720 + 5] == -500, "effect %u: the samples in the guest's ring (%u: %d %d %d %d)", type, info[1], got[0], got[240], got[480], got[725]);
            if (type == 2) CHECK(info2[0] == 960 && std::abs(f[0] - 480 * 3) < 0.1f && std::abs(f[1] - 720 * 3) < 0.1f, "aux: the answer comes back (%u: %f %f)", info2[0], f[0], f[1]);
            else CHECK(info2[0] == 0 && f[0] == 0, "capture: nothing comes back");
        }
    }
    { // effects run in their order, not their slots' order
        Rig g(5, 4, 2, 0);
        g.mixes[0].buffers = 4;
        g.sinks[0].inputs = {2, 2};
        for (u32 k = 0; k < 2; ++k) {
            EffectIn& e = g.effects[k];
            e.type = 1;
            e.order = 1 - k; // slot 1 first: 0 -> 1, then slot 0: 1 -> 2
            Put<i8>(e.p, 0, static_cast<i8>(1 - k)); Put<i8>(e.p, 0x18, static_cast<i8>(2 - k)); Put<float>(e.p, 0x30, 0.5f); Put<u32>(e.p, 0x90, 1);
        }
        In& v = g.Voice(0, 1, 0);
        g.Queue(v, 0, g.Store(0x1000, std::vector<i16>(500, 4000)), 1000, 500);
        OK(g);
        CHECK(std::abs(g.Frame()[50] - 1000) < 0.1f, "effects run by their process order");
    }
}

void Output() {
    Rig g(5, 4, 0, 0, 32000);
    In& v = g.Voice(0);
    v.rate = 32000;
    const auto s = Ramp(2000, 0, 6);
    g.Queue(v, 0, g.Store(0x1000, s), 4000, 2000);
    OK(g);
    const auto l = g.Left(3);
    CHECK(l.size() == 720 && std::abs((l[500] - l[499]) - 4) < 0.01f && std::abs((l[241] - l[240]) - 4) < 0.01f, "32 kHz becomes 48 kHz without steps between frames (%zu, %f, %f)", l.size(), l[500] - l[499], l[241] - l[240]);
    // Mix: only while started, any number of frames, the frame callback, the device's volume, clamping left to the core
    Rig h;
    In& w = h.Voice(0);
    h.Queue(w, 0, h.Store(0x1000, Ramp(2000, 100, 2)), 4000, 2000);
    OK(h);
    u32 signals = 0;
    h.r->on_frame = [&] { ++signals; };
    auto volume = std::make_shared<std::atomic<float>>(0.5f);
    h.r->device_volume = volume;
    std::vector<i32> acc(200 * 2, 7);
    h.r->Mix(acc.data(), 200);
    CHECK(acc[0] == 7 && signals == 0, "nothing before Start");
    h.r->Start();
    h.r->Mix(acc.data(), 200);
    CHECK(acc[0] == 57 && acc[2] == 58 && signals == 1, "added at the device's volume (%d %d, %u)", acc[0], acc[2], signals);
    std::fill(acc.begin(), acc.end(), 0);
    h.r->Mix(acc.data(), 200);
    CHECK(acc[0] == 250 && acc[2 * 40] == 290 && signals == 2, "the next samples follow (%d %d)", acc[0], acc[80]);
}

void Refusals() {
    RendererParams p;
    p.revision = 0x35564552;
    p.voices = 24; p.sinks = 1; p.mix_buffers = 2;
    CHECK(CheckParams(p).empty(), "usual parameters are accepted");
    const u64 size = WorkBufferSize(p);
    CHECK(size && size % 0x1000 == 0, "the work buffer is whole pages");
    p.voices = 48;
    CHECK(WorkBufferSize(p) > size, "and grows with the voices");
    p.sample_rate = 44100;
    CHECK(!CheckParams(p).empty(), "44.1 kHz refused");
    p.sample_rate = 48000;
    p.revision = 0x40564552; // '@': 16
    CHECK(!CheckParams(p).empty(), "revision 16 refused");
    p.revision = 0;
    CHECK(!CheckParams(p).empty(), "no revision refused");
    Rig g;
    std::vector<u8> perf, b = g.Build();
    for (size_t n : {size_t{0}, size_t{0x3F}, size_t{0x100}, b.size() - 1}) {
        std::vector<u8> c(b.begin(), b.begin() + static_cast<long>(n));
        CHECK(!g.r->Update(c, g.out, perf).empty(), "an update cut to %zu bytes is refused", n);
    }
    std::vector<u8> small(0x100);
    CHECK(!g.r->Update(b, small, perf).empty(), "an answer buffer too small is refused");
    for (size_t o : {size_t{0xC}, size_t{0x10}, size_t{0x18}, size_t{0x1C}}) {
        auto c = b;
        Put<u32>(c, o, Get<u32>(c, o) + 0x10);
        CHECK(!g.r->Update(c, g.out, perf).empty(), "a section of another size (header %zx) is refused", o);
    }
    CHECK(g.r->Update(b, g.out, perf).empty(), "and the whole one is still accepted");
    // random updates never read or write out of bounds (the sanitizer build checks) nor hang
    u32 x = 12345;
    auto rnd = [&] { x ^= x << 13; x ^= x >> 17; x ^= x << 5; return x; };
    u32 accepted = 0;
    for (u32 t = 0; t < 300; ++t) {
        const u32 revs[] = {1, 2, 4, 5, 7, 8, 9, 12, 13, 15};
        Rig r(revs[rnd() % 10], 4, 3, 2);
        r.splitters = {{0, 1}, {2}};
        r.dests.resize(3);
        for (u32 k = 0; k < 3; ++k) { r.dests[k].id = k; r.dests[k].mix = k; r.effects[k].type = static_cast<u8>(1 + rnd() % 9); }
        for (u32 k = 0; k < 4; ++k) { In& v = r.Voice(k); r.Queue(v, 0, kBase + (rnd() & 0xFFFF), 0x1000, 0x400); }
        for (auto& m : r.mixes) m.used = true;
        auto c = r.Build();
        const u32 n = 1 + rnd() % 40;
        for (u32 k = 0; k < n; ++k) c[0x40 + rnd() % (c.size() - 0x40)] = static_cast<u8>(rnd());
        for (u32 k = 0; k < 3; ++k) {
            accepted += r.r->Update(c, r.out, perf).empty();
            r.Frame();
        }
    }
    CHECK(accepted > 100, "random changes to updates are survived (%u accepted)", accepted);
}
} // namespace

int main() {
    Formats();
    Adpcm();
    Queues();
    Resampling();
    VolumesAndFilters();
    MixesAndSplitters();
    Sinks();
    Effects();
    Output();
    Refusals();
    std::printf("audren: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
