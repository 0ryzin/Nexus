// SPDX-License-Identifier: GPL-3.0-or-later
// The audio renderer: updates, voices, mixes and sinks. Original NEXUS code; see renderer.h.
#include "audio/renderer.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>

#include "audio/effects.h"

namespace nexus::audio {

namespace {
constexpr u32 kUnusedMix = 0x7FFFFFFF;

template <typename T> T Get(const u8* p, size_t o) { T v; std::memcpy(&v, p + o, sizeof v); return v; }
template <typename T> void Put(u8* p, size_t o, T v) { std::memcpy(p + o, &v, sizeof v); }

Biquad ReadBiquad(const u8* p, bool floats) {
    Biquad f;
    f.enabled = p[0] != 0;
    for (u32 i = 0; i < 3; ++i) f.b[i] = floats ? Get<float>(p, 4 + 4 * i) : Get<i16>(p, 2 + 2 * i) / 16384.0f;
    for (u32 i = 0; i < 2; ++i) f.a[i] = floats ? Get<float>(p, 16 + 4 * i) : Get<i16>(p, 8 + 2 * i) / 16384.0f;
    return f;
}
u32 SampleBytes(SampleFormat f) {
    switch (f) {
    case SampleFormat::Pcm8: return 1;
    case SampleFormat::Pcm16: return 2;
    case SampleFormat::Pcm24: return 3;
    case SampleFormat::Pcm32: case SampleFormat::Float: return 4;
    default: return 0;
    }
}
// Adds in to out, the gain going from `from` to `to` over the frame.
void AddRamp(const std::vector<float>& in, std::vector<float>& out, float from, float to) {
    if (from == 0 && to == 0) return;
    const float step = (to - from) / static_cast<float>(in.size());
    float g = from;
    for (size_t k = 0; k < in.size(); ++k) { g += step; out[k] += in[k] * g; }
}
size_t StatusOffset(u8 type) { // where each effect's parameters keep their ParameterState (0: starts afresh)
    switch (type) {
    case 3: case 9: return 0x34;
    case 4: case 7: return 0x40;
    case 5: return 0x48;
    default: return ~size_t{0};
    }
}
} // namespace

std::string CheckParams(const RendererParams& p) {
    const u32 rev = p.Revision();
    if (rev < 1 || rev > (p.Native() ? 16u : 15u)) return "audio renderer revision " + std::to_string(p.revision) + " (REV1 to REV15 are known, and REv16)";
    if (p.sample_rate != 48000 && p.sample_rate != 32000) return "an audio renderer at " + std::to_string(p.sample_rate) + " Hz";
    if (p.sample_count != (p.sample_rate == 48000 ? 240u : 160u)) return "an audio renderer with frames of " + std::to_string(p.sample_count) + " samples";
    if (p.manual) return "an audio renderer executed by hand (OpenAudioRendererForManualExecution)";
    if (p.voices > 1024 || p.sinks > 256 || p.effects > 256 || p.sub_mixes > 255 || p.mix_buffers > 256 || p.splitter_infos > 4096 || p.splitter_destinations < 0 || p.splitter_destinations > 65536)
        return "audio renderer parameters out of range";
    return {};
}

u64 WorkBufferSize(const RendererParams& p) {
    u64 n = 0x4000;
    n += u64{p.mix_buffers} * p.sample_count * 4 * 2;
    n += u64{p.voices} * (0x400 + 0x100 * 6 + 0x70);
    n += u64{p.effects} * 0x2C0;
    n += u64{p.sinks} * 0x200;
    n += (u64{p.sub_mixes} + 1) * 0xA00;
    n += (u64{p.voices} * 4 + p.effects) * 0x20;
    n += u64{p.splitter_infos} * 0x20 + u64{static_cast<u32>(p.splitter_destinations)} * 0x120;
    n += u64{p.performance_frames} * (0x40 + (u64{p.voices} + p.effects + p.sub_mixes + p.sinks + 1) * 0x18 + 100 * 0x18);
    n += 0x18000; // command lists
    return (n + 0xFFF) & ~u64{0xFFF};
}

AudioRenderer::AudioRenderer(const RendererParams& p, std::shared_ptr<GuestMemory> memory) : p_(p), rev_(p.Revision()), memory_(std::move(memory)) {
    voices_.resize(p.voices);
    channels_.resize(p.voices);
    mixes_.resize(p.sub_mixes + 1);
    effects_.resize(p.effects);
    sinks_.resize(p.sinks);
    splitters_.resize(p.splitter_infos);
    destinations_.resize(static_cast<u32>(p.splitter_destinations));
}
AudioRenderer::~AudioRenderer() = default;

// The update: a header with the size of each section, then the sections: behaviour, memory pools, channel
// resources, voices, effects, splitters, mixes, sinks, performance. The answer has a header, memory pools,
// voices, effects, sinks, performance, behaviour and (revision 5) the frame count.
std::string AudioRenderer::Update(const std::vector<u8>& in, std::vector<u8>& out, std::vector<u8>& performance) {
    std::lock_guard<std::mutex> l(m_);
    if (!fault_.empty()) return fault_;
    if (in.size() < 0x40) return "an audio renderer update shorter than its header";
    const u8* h = in.data();
    if (Get<u32>(h, 0) != p_.revision && RendererParams{.revision = Get<u32>(h, 0)}.Revision() != rev_) return "an audio renderer update of another revision than the renderer's";
    const u32 behaviour = Get<u32>(h, 4), pools = Get<u32>(h, 8), voices = Get<u32>(h, 0xC), resources = Get<u32>(h, 0x10), effects = Get<u32>(h, 0x14), mixes = Get<u32>(h, 0x18),
              sinks = Get<u32>(h, 0x1C), perf = Get<u32>(h, 0x20), splitters = Get<u32>(h, 0x24);
    const bool voice2 = rev_ >= 15, dirty_mixes = rev_ >= 7 && mixes && mixes % 0x930 == 0x20;
    const u32 voice_bytes = voice2 ? 0x188 : 0x170, pool_count = pools / 0x20;
    if (voices != p_.voices * voice_bytes) return "an audio renderer update with " + std::to_string(voices) + " bytes of voices for " + std::to_string(p_.voices);
    if (resources != p_.voices * 0x70) return "an audio renderer update with " + std::to_string(resources) + " bytes of channel resources";
    if (effects != p_.effects * 0xC0) return "an audio renderer update with " + std::to_string(effects) + " bytes of effects for " + std::to_string(p_.effects);
    if (!dirty_mixes && mixes != (p_.sub_mixes + 1) * 0x930) return "an audio renderer update with " + std::to_string(mixes) + " bytes of mixes for " + std::to_string(p_.sub_mixes + 1);
    if (sinks != p_.sinks * 0x140) return "an audio renderer update with " + std::to_string(sinks) + " bytes of sinks for " + std::to_string(p_.sinks);
    if (u64{0x40} + behaviour + pools + voices + resources + effects + mixes + sinks + perf + splitters > in.size()) return "an audio renderer update cut short";

    const u32 effect_out = rev_ >= 9 ? 0x90 : 0x10;
    const u64 need = 0x40 + u64{pool_count} * 0x10 + u64{p_.voices} * 0x10 + u64{p_.effects} * effect_out + u64{p_.sinks} * 0x20 + 0x10 + 0xB0 + (rev_ >= 5 ? 0x10 : 0);
    if (need > out.size()) return "an audio renderer update whose answer does not fit (" + std::to_string(out.size()) + " bytes for " + std::to_string(need) + ")";
    std::fill(out.begin(), out.end(), u8{0});
    u8* o = out.data() + 0x40;
    const u8* p = h + 0x40 + behaviour; // (the behaviour section: the revision again, and memory mapping flags)

    // ---- memory pools: NEXUS reads guest memory wherever it is, so attaching always succeeds ----
    for (u32 k = 0; k < pool_count; ++k, o += 0x10) {
        const u32 state = Get<u32>(p + k * 0x20, 0x10);
        Put<u32>(o, 0, state == 4 ? 5u : state == 2 ? 3u : 0u); // asked to attach: attached; to detach: detached
    }
    p += pools;

    // ---- channel resources: a volume for each mix buffer ----
    for (u32 k = 0; k < p_.voices; ++k, p += 0x70) {
        const u32 id = Get<u32>(p, 0);
        if (id >= channels_.size()) continue;
        ChannelMix& c = channels_[id];
        const bool used = p[0x64] != 0;
        for (u32 i = 0; i < kMaxMixBuffers; ++i) c.volume[i] = Get<float>(p, 4 + 4 * i);
        if (!c.in_use) c.last = c.volume; // a new one starts at its volumes
        c.in_use = used;
    }

    // ---- voices: those that no used entry names are free (an unused entry's id means nothing: libnx
    // leaves it 0) ----
    std::vector<u8> named(voices_.size(), 0);
    for (u32 k = 0; k < p_.voices; ++k)
        if (const u32 id = Get<u32>(p + k * voice_bytes, 0); p[k * voice_bytes + 9] && id < named.size()) named[id] = 1;
    for (size_t id = 0; id < voices_.size(); ++id)
        if (!named[id] && voices_[id].in_use) { FadeOut(voices_[id]); voices_[id] = Voice{}; }
    for (u32 k = 0; k < p_.voices; ++k, p += voice_bytes, o += 0x10) {
        const u32 id = Get<u32>(p, 0);
        const bool used = p[9] != 0, fresh = p[8] != 0;
        if (!used || id >= voices_.size()) continue;
        Voice& v = voices_[id];
        if (fresh || !v.in_use) { FadeOut(v); v = Voice{}; }
        v.in_use = true;
        v.node_id = Get<u32>(p, 4);
        const PlayState play = p[0xA] == 0 ? PlayState::Started : p[0xA] == 2 ? PlayState::Paused : PlayState::Stopped;
        v.format = static_cast<SampleFormat>(p[0xB]);
        v.sample_rate = Get<u32>(p, 0xC);
        v.priority = Get<i32>(p, 0x10);
        v.sort = Get<i32>(p, 0x14);
        v.channels = std::min(Get<u32>(p, 0x18), kMaxChannels);
        v.pitch = Get<float>(p, 0x1C);
        v.volume = Get<float>(p, 0x20);
        if (fresh) v.last_volume = v.volume;
        const u32 fb = voice2 ? 0x18 : 0xC;
        for (u32 i = 0; i < 2; ++i) v.biquad[i] = ReadBiquad(p + 0x24 + i * fb, voice2);
        const u8* q = p + (voice2 ? 0x60 : 0x48);
        v.data = Get<u64>(q, 0);
        v.data_size = Get<u64>(q, 8);
        v.mix_id = Get<u32>(q, 0x10);
        v.splitter_id = Get<u32>(q, 0x14);
        const u8* w = q + 0x18;
        const u8* tail = w + 4 * 0x38;
        for (u32 i = 0; i < kMaxChannels; ++i) v.channel[i] = Get<u32>(tail, 4 * i);
        const u32 flush = tail[0x19];
        const u8 flags = rev_ >= 5 ? tail[0x1C] : 0;
        v.reset_count_at_loop = flags & 1;
        v.skip_src = flags & 2;
        v.quality = rev_ >= 5 ? tail[0x1E] : 0;
        if (v.format == SampleFormat::Adpcm ? v.channels > 1 : SampleBytes(v.format) == 0) return fault_ = "an audio renderer voice of sample format " + std::to_string(p[0xB]) + " with " + std::to_string(v.channels) + " channels";
        // buffers the guest takes back unplayed (revision 5)
        for (u32 c = 0; c < v.channels && rev_ >= 5; ++c) {
            Voice::Play& s = v.state[c];
            for (u32 i = 0; i < std::min(flush, kMaxWaveBuffers); ++i) {
                if (!s.valid[s.index]) break;
                s.valid[s.index] = false;
                ++s.consumed;
                s.index = (s.index + 1) % kMaxWaveBuffers;
                s.offset = 0;
                s.loops = 0;
            }
        }
        for (u32 i = 0; i < kMaxWaveBuffers; ++i) {
            const u8* b = w + i * 0x38;
            if (b[0x1A]) continue; // already given
            WaveBuffer& t = v.wave[i];
            t.address = Get<u64>(b, 0);
            t.size = Get<u64>(b, 8);
            t.start = Get<i32>(b, 0x10);
            t.end = Get<i32>(b, 0x14);
            t.loop = b[0x18] != 0;
            t.end_of_stream = b[0x19] != 0;
            t.loop_count = rev_ >= 8 ? Get<i32>(b, 0x1C) : -1;
            t.context = Get<u64>(b, 0x20);
            t.context_size = Get<u64>(b, 0x28);
            t.loop_start = rev_ >= 8 ? Get<u32>(b, 0x30) : 0;
            t.loop_end = rev_ >= 8 ? Get<u32>(b, 0x34) : 0;
            // what the buffer must hold: refused as empty when it is too small
            const u64 samples = t.end > t.start && t.start >= 0 ? static_cast<u64>(t.end) : 0;
            const u64 bytes = v.format == SampleFormat::Adpcm ? (samples / 14) * 8 + (samples % 14 ? 1 + (samples % 14 + 1) / 2 : 0) : samples * v.channels * SampleBytes(v.format);
            if (bytes > t.size || !t.address) t.start = t.end = 0;
            for (u32 c = 0; c < std::max(v.channels, 1u); ++c) v.state[c].valid[i] = samples || t.address;
        }
        if (play == PlayState::Stopped) { // everything queued is given back, and playback starts afresh next time
            for (Voice::Play& s : v.state) {
                const u32 consumed = s.consumed + static_cast<u32>(std::count(s.valid.begin(), s.valid.end(), true));
                const u32 index = (s.index + consumed - s.consumed) % kMaxWaveBuffers;
                const u64 played = v.play == PlayState::Stopped ? s.played : 0;
                s = Voice::Play{};
                s.consumed = consumed;
                s.index = index;
                s.played = played;
            }
        }
        v.play = play;
        Put<u64>(o, 0, v.state[0].played);
        Put<u32>(o, 8, v.state[0].consumed);
        o[0xC] = 0; // never dropped: NEXUS renders every voice
    }

    // ---- effects ----
    for (u32 k = 0; k < p_.effects; ++k, p += 0xC0, o += effect_out) {
        Effect& e = effects_[k];
        const u8 type = p[0];
        if (type > 9) return fault_ = "audio effect type " + std::to_string(type);
        if (type != e.type || p[1]) e = Effect{};
        e.type = type;
        e.enabled = p[2] != 0;
        e.mix_id = Get<i32>(p, 4);
        e.order = Get<u32>(p, 0x18);
        std::memcpy(e.param.data(), p + 0x20, e.param.size());
        size_t status = StatusOffset(type);
        if (type == 6) status = rev_ >= 15 ? 0x25 : 0x17;
        e.reset = status != ~size_t{0} && e.param[status] == 0;
        o[0] = type == 0 ? 0 : e.enabled ? 3 : 4; // in use, or removed (its memory is the guest's again)
        if (rev_ >= 9) std::memcpy(o + 0x10, e.result.data(), e.result.size());
    }

    // ---- splitters (revision 2) ----
    if (splitters) {
        const u8 *s = p, *end = p + splitters;
        if (splitters < 0x20 || std::memcmp(s, "SNDH", 4)) return fault_ = "an audio renderer splitter section without its header";
        const u32 infos = Get<u32>(s, 4), dests = Get<u32>(s, 8);
        s += 0x20;
        for (u32 k = 0; k < infos; ++k) { // a list of destinations each
            if (end - s < 0x1C || std::memcmp(s, "SNDI", 4)) return fault_ = "an audio renderer splitter without its mark";
            const u32 id = Get<u32>(s, 4), n = Get<u32>(s, 0xC);
            if (static_cast<u64>(end - s) < 0x1C + u64{n} * 4) return fault_ = "an audio renderer splitter cut short";
            if (id < splitters_.size()) {
                splitters_[id].resize(n);
                for (u32 i = 0; i < n; ++i) splitters_[id][i] = Get<i32>(s, 0x10 + 4 * i);
            }
            s += 0x1C + 4 * n;
        }
        const u32 size = rev_ >= 15 ? 0xA8 : rev_ >= 12 ? 0x90 : 0x70, filter = rev_ >= 15 ? 0x18 : rev_ >= 12 ? 0xC : 0;
        for (u32 k = 0; k < dests; ++k, s += size) {
            if (end - s < static_cast<long>(size) || std::memcmp(s, "SNDD", 4)) return fault_ = "an audio renderer splitter destination without its mark";
            const u32 id = Get<u32>(s, 4);
            if (id >= destinations_.size()) continue;
            SplitterDestination& d = destinations_[id];
            const bool used = s[0x6C + 2 * filter] != 0, again = s[0x6D + 2 * filter] != 0 && rev_ >= 13;
            for (u32 i = 0; i < kMaxMixBuffers; ++i) d.volume[i] = Get<float>(s, 8 + 4 * i);
            if ((!d.in_use && used) || again) d.last = d.volume;
            d.mix_id = Get<u32>(s, 0x68);
            for (u32 i = 0; i < 2 && filter; ++i) d.biquad[i] = ReadBiquad(s + 0x6C + i * filter, rev_ >= 15);
            d.in_use = used;
        }
        p = end;
    }

    // ---- mixes: all of them, or (revision 7) those that changed ----
    u32 count = p_.sub_mixes + 1;
    if (dirty_mixes) {
        count = Get<u32>(p, 4);
        if (count * u64{0x930} + 0x20 != mixes) return fault_ = "an audio renderer mix section of another size than it says";
        p += 0x20;
    }
    for (u32 k = 0; k < count; ++k, p += 0x930) {
        const u32 id = dirty_mixes ? Get<u32>(p, 0x10) : k;
        if (id >= mixes_.size()) continue;
        MixInfo& m = mixes_[id];
        const bool used = p[0xC] != 0;
        m.volume = Get<float>(p, 0);
        m.buffers = std::min(Get<u32>(p, 8), kMaxMixBuffers);
        m.node_id = Get<i32>(p, 0x18);
        std::memcpy(m.gain.data(), p + 0x24, sizeof m.gain);
        for (auto& row : m.gain) for (float& g : row) g *= m.volume;
        if (!m.in_use) m.last = m.gain;
        m.to_mix = Get<i32>(p, 0x924);
        m.to_splitter = Get<i32>(p, 0x928);
        m.in_use = used;
    }

    // ---- sinks ----
    for (u32 k = 0; k < p_.sinks; ++k, p += 0x140, o += 0x20) {
        SinkInfo& s = sinks_[k];
        const u8 type = p[0];
        const bool used = p[1] != 0;
        if (type > 2) return fault_ = "audio renderer sink type " + std::to_string(type);
        if (type == 1) {
            const u32 n = std::min(Get<u32>(p, 0x120), kMaxChannels);
            s.name.assign(reinterpret_cast<const char*>(p + 0x20), strnlen(reinterpret_cast<const char*>(p + 0x20), 0x100));
            s.inputs.assign(p + 0x124, p + 0x124 + n);
            s.downmix = p[0x12B] != 0;
            if (s.downmix) for (u32 i = 0; i < 4; ++i) s.coefficient[i] = Get<float>(p, 0x12C + 4 * i);
        } else if (type == 2) {
            const u64 address = Get<u64>(p, 0x20);
            const u32 size = Get<u32>(p, 0x28), n = std::min(Get<u32>(p, 0x2C), kMaxChannels);
            if (used && !s.in_use) s.position = 0;
            if (p[0x38] != 2) return fault_ = "an audio renderer circular buffer of sample format " + std::to_string(p[0x38]);
            s.address = address;
            s.size = size;
            s.sample_count = Get<u32>(p, 0x30);
            s.inputs.assign(p + 0x3C, p + 0x3C + n);
            Put<u32>(o, 0, s.position); // where the renderer writes next
        }
        s.type = type;
        s.in_use = used && type != 0;
    }

    // ---- performance (no history is kept: 0 bytes written), behaviour (no errors), frames rendered ----
    std::fill(performance.begin(), performance.end(), u8{0});
    o += 0x10;
    o += 0xB0;
    if (rev_ >= 5) { Put<u64>(o, 0, frames_); o += 0x10; }

    u8* r = out.data();
    Put<u32>(r, 0, p_.revision);
    Put<u32>(r, 4, 0xB0);
    Put<u32>(r, 8, pool_count * 0x10);
    Put<u32>(r, 0xC, p_.voices * 0x10);
    Put<u32>(r, 0x14, p_.effects * effect_out);
    Put<u32>(r, 0x1C, p_.sinks * 0x20);
    Put<u32>(r, 0x20, 0x10);
    Put<u32>(r, 0x28, rev_ >= 5 ? 0x10 : 0);
    Put<u32>(r, 0x3C, static_cast<u32>(o - out.data()));
    return {};
}

// ---- voices ------------------------------------------------------------------------------------

// n samples of one channel from position `at` of a wave buffer (counted from its first sample), in the
// 16-bit scale. ADPCM: `at` must follow the last call's end, or be a place whose decoder state is known.
u32 AudioRenderer::Decode(Voice& v, Voice::Play& p, u32 channel, const WaveBuffer& w, u32 at, float* out, u32 n) {
    if (v.format == SampleFormat::Adpcm) {
        // DSP ADPCM: 8 bytes hold 14 samples: a header (coefficient pair 7:4, scale 3:0), then nibbles
        i16 c[16] = {};
        if (!Read(v.data, c, std::min<u64>(v.data_size, sizeof c))) ++unreadable_;
        const u64 first = u64{at} / 14 * 8, last = (u64{at} + n - 1) / 14 * 8 + 1 + (at + n - 1) % 14 / 2;
        std::vector<u8> bytes(last - first + 1);
        if (!Read(w.address + first, bytes.data(), bytes.size())) { ++unreadable_; std::fill_n(out, n, 0.0f); return n; }
        for (u32 k = 0; k < n; ++k) {
            const u32 s = at + k, in = s % 14;
            const u8* f = bytes.data() + (u64{s} / 14 * 8 - first);
            if (in == 0) p.header = f[0];
            const u32 pair = p.header >> 4 & 7;
            const i32 scale = 1 << (p.header & 0xF);
            const i32 nibble = static_cast<i32>(static_cast<u32>(in & 1 ? f[1 + in / 2] & 0xF : f[1 + in / 2] >> 4) << 28) >> 28;
            const i32 y = (nibble * scale * 2048 + 1024 + c[2 * pair] * p.yn[0] + c[2 * pair + 1] * p.yn[1]) >> 11;
            p.yn[1] = p.yn[0];
            p.yn[0] = static_cast<i16>(std::clamp(y, -32768, 32767));
            out[k] = p.yn[0];
        }
        return n;
    }
    const u32 size = SampleBytes(v.format), stride = size * v.channels;
    std::vector<u8> bytes(size_t{n} * stride);
    if (!Read(w.address + u64{at} * stride, bytes.data(), bytes.size())) { ++unreadable_; std::fill_n(out, n, 0.0f); return n; }
    const u8* b = bytes.data() + channel * size;
    for (u32 k = 0; k < n; ++k, b += stride) {
        switch (v.format) {
        case SampleFormat::Pcm8: out[k] = static_cast<float>(static_cast<i8>(b[0]) * 256); break;
        case SampleFormat::Pcm16: out[k] = Get<i16>(b, 0); break;
        case SampleFormat::Pcm24: out[k] = static_cast<float>(static_cast<i32>(u32{b[0]} << 8 | u32{b[1]} << 16 | u32{b[2]} << 24) >> 8) / 256.0f; break;
        case SampleFormat::Pcm32: out[k] = static_cast<float>(Get<i32>(b, 0)) / 65536.0f; break;
        default: { const float x = Get<float>(b, 0); out[k] = std::isfinite(x) ? std::clamp(x, -8.0f, 8.0f) * 32768.0f : 0.0f; break; }
        }
    }
    return n;
}

// The next n source samples of a channel, across wave buffers and loops; zeros when nothing is queued.
// The number of real samples.
u32 AudioRenderer::Fetch(Voice& v, Voice::Play& p, u32 channel, float* out, u32 n) {
    u32 done = 0;
    for (u32 guard = 0; done < n && guard < 64 + n; ++guard) {
        if (!p.valid[p.index]) break;
        const WaveBuffer& w = v.wave[p.index];
        const bool region = w.loop && w.loop_end > w.loop_start && w.loop_end <= static_cast<u32>(std::max(w.end, 0)); // a loop of its own
        const bool again = w.loop && (w.loop_count < 0 || p.loops < w.loop_count);                                   // it will go round once more
        const u32 from = p.loops && region ? w.loop_start : static_cast<u32>(std::max(w.start, 0));
        const u32 to = region && again ? w.loop_end : static_cast<u32>(std::max(w.end, 0));
        const u32 at = from + p.offset;
        if (p.offset == 0 && v.format == SampleFormat::Adpcm && (p.loops == 0 ? !region || w.loop_start == from : true) && w.context && w.context_size >= 6) {
            u16 c[3];
            if (Read(w.context, c, sizeof c)) { p.header = c[0]; p.yn[0] = static_cast<i16>(c[1]); p.yn[1] = static_cast<i16>(c[2]); } else ++unreadable_;
        }
        if (at < to) {
            const u32 k = std::min(n - done, to - at);
            Decode(v, p, channel, w, at, out + done, k);
            done += k;
            p.offset += k;
            p.played += k;
            if (at + k < to) continue;
        }
        p.offset = 0;
        if (again && (region ? w.loop_end - w.loop_start : static_cast<u32>(std::max(w.end - w.start, 0))) > 0) {
            ++p.loops;
            if (v.reset_count_at_loop) p.played = 0;
            continue;
        }
        p.loops = 0;
        p.valid[p.index] = false;
        ++p.consumed;
        p.index = (p.index + 1) % kMaxWaveBuffers;
        if (w.end_of_stream) p.played = 0;
    }
    std::fill(out + done, out + n, 0.0f);
    return done;
}

// One frame of a channel at the renderer's rate. Quality low: linear; medium: a cubic through four samples;
// high: a windowed sinc over eight, which also filters what would alias when the pitch goes up.
void AudioRenderer::Resample(Voice& v, Voice::Play& p, u32 channel, std::vector<float>& out) {
    const u32 n = p_.sample_count;
    out.resize(n);
    const double step = std::clamp(static_cast<double>(v.sample_rate) * v.pitch / p_.sample_rate, 0.0, 32.0);
    if (step == 0) { std::fill(out.begin(), out.end(), p.history[7]); return; }
    if (step == 1.0 && p.fraction == 0.0 && (v.skip_src || (v.pitch == 1.0f && v.sample_rate == p_.sample_rate))) {
        Fetch(v, p, channel, out.data(), n);
        for (u32 k = 0; k < 8; ++k) p.history[k] = n >= 8 ? out[n - 8 + k] : 0;
        return;
    }
    const u32 taps = v.quality == 2 ? 2 : v.quality == 1 ? 8 : 4;
    const double end = p.fraction + step * n;
    const u32 need = static_cast<u32>(end);
    std::vector<float> src(8 + size_t{need} + 1); // the history, then the new samples
    std::copy(p.history.begin(), p.history.end(), src.begin());
    Fetch(v, p, channel, src.data() + 8, need);
    double at = p.fraction;
    for (u32 k = 0; k < n; ++k, at += step) {
        const u32 whole = static_cast<u32>(at);
        const float f = static_cast<float>(at - whole);
        const float* s = src.data() + 8 + whole - taps; // the taps end at the last sample that is known
        if (taps == 2) out[k] = s[0] + (s[1] - s[0]) * f;
        else if (taps == 4) {
            const float a = s[3] - 3 * s[2] + 3 * s[1] - s[0], b = 2 * s[0] - 5 * s[1] + 4 * s[2] - s[3], c = s[2] - s[0];
            out[k] = s[1] + 0.5f * f * (c + f * (b + f * a)); // Catmull-Rom
        } else {
            const float cut = static_cast<float>(std::min(1.0, 1.0 / step));
            float sum = 0, weight = 0;
            for (int t = 0; t < 8; ++t) {
                const float d = static_cast<float>(t - 3) - f, x = 3.14159265f * d * cut, wd = 3.14159265f * d / 4.0f;
                const float g = std::abs(d) >= 4 ? 0 : (std::abs(x) < 1e-5f ? 1 : std::sin(x) / x) * (0.5f + 0.5f * std::cos(wd));
                sum += s[t] * g;
                weight += g;
            }
            out[k] = weight > 1e-6f ? sum / weight : 0;
        }
    }
    p.fraction = end - need;
    std::copy(src.begin() + need, src.begin() + need + 8, p.history.begin());
}

// What a voice that stops last sent fades out instead of stopping dead (which would click).
void AudioRenderer::FadeOut(Voice& v) {
    for (u32 c = 0; c < v.channels && v.was_playing; ++c) {
        if (v.tail_mix[c] >= mixes_.size() || !mixes_[v.tail_mix[c]].in_use) continue;
        auto& fade = mixes_[v.tail_mix[c]].fade;
        for (u32 b = 0; b < fade.size(); ++b) fade[b] += v.tail[c][b];
    }
    v.was_playing = false;
}

void AudioRenderer::RenderVoice(Voice& v) {
    const u32 n = p_.sample_count;
    auto mix = [&](u32 id) -> MixInfo* { return id < mixes_.size() && mixes_[id].in_use ? &mixes_[id] : nullptr; };
    if (v.play != PlayState::Started) { FadeOut(v); return; }
    v.was_playing = true;
    std::vector<float> px;
    for (u32 c = 0; c < v.channels; ++c) {
        Voice::Play& p = v.state[c];
        Resample(v, p, c, px);
        for (u32 i = 0; i < 2; ++i)
            if (v.biquad[i].enabled) for (float& x : px) x = p.filter[i].Step(v.biquad[i], x);
            else p.filter[i] = {};
        const float step = (v.volume - v.last_volume) / static_cast<float>(n);
        float g = v.last_volume;
        for (float& x : px) { g += step; x *= g; }
        v.tail[c] = {};
        if (v.mix_id != kUnusedMix) {
            const u32 id = v.channel[c];
            MixInfo* m = mix(v.mix_id);
            if (!m || id >= channels_.size() || !channels_[id].in_use) continue;
            ChannelMix& r = channels_[id];
            for (u32 b = 0; b < m->buffers; ++b) {
                AddRamp(px, m->samples[b], r.last[b], r.volume[b]);
                v.tail[c][b] = px.back() * r.volume[b];
            }
            r.last = r.volume;
            v.tail_mix[c] = v.mix_id;
        } else if (v.splitter_id < splitters_.size()) { // the destinations are dealt out to the channels in turn
            const auto& list = splitters_[v.splitter_id];
            for (size_t i = c; i < list.size(); i += v.channels) {
                if (list[i] < 0 || static_cast<size_t>(list[i]) >= destinations_.size()) continue;
                SplitterDestination& d = destinations_[static_cast<size_t>(list[i])];
                MixInfo* m = d.in_use ? mix(d.mix_id) : nullptr;
                if (!m) continue;
                std::vector<float> copy;
                const std::vector<float>* in = &px;
                if (d.biquad[0].enabled || d.biquad[1].enabled) {
                    copy = px;
                    for (u32 f = 0; f < 2; ++f) if (d.biquad[f].enabled) for (float& x : copy) x = d.filter[f].Step(d.biquad[f], x);
                    in = &copy;
                }
                for (u32 b = 0; b < m->buffers; ++b) AddRamp(*in, m->samples[b], d.last[b], d.volume[b]);
                d.last = d.volume;
            }
        }
    }
    v.last_volume = v.volume;
}

// ---- mixes and sinks -----------------------------------------------------------------------------

// Every used mix before the ones it sends to; the final mix (0) last. Mixes in a circle are left out after
// the first time round.
std::vector<u32> AudioRenderer::MixOrder() const {
    std::vector<u32> order;
    std::vector<u8> seen(mixes_.size(), 0);
    std::function<void(u32)> visit = [&](u32 id) {
        if (id >= mixes_.size() || seen[id] || !mixes_[id].in_use) return;
        seen[id] = 1;
        const MixInfo& m = mixes_[id];
        if (id != 0) {
            if (static_cast<u32>(m.to_mix) != kUnusedMix) visit(static_cast<u32>(m.to_mix));
            else if (m.to_splitter >= 0 && static_cast<size_t>(m.to_splitter) < splitters_.size())
                for (i32 d : splitters_[static_cast<size_t>(m.to_splitter)])
                    if (d >= 0 && static_cast<size_t>(d) < destinations_.size() && destinations_[static_cast<size_t>(d)].in_use) visit(destinations_[static_cast<size_t>(d)].mix_id);
        }
        order.push_back(id); // after everything it sends to
    };
    for (u32 id = 0; id < mixes_.size(); ++id) visit(id);
    std::reverse(order.begin(), order.end());
    return order;
}

void AudioRenderer::SendMix(MixInfo& m) {
    if (static_cast<u32>(m.to_mix) != kUnusedMix) {
        if (static_cast<size_t>(m.to_mix) >= mixes_.size() || !mixes_[static_cast<size_t>(m.to_mix)].in_use) return;
        MixInfo& to = mixes_[static_cast<size_t>(m.to_mix)];
        for (u32 s = 0; s < m.buffers; ++s)
            for (u32 d = 0; d < to.buffers; ++d) AddRamp(m.samples[s], to.samples[d], m.last[s][d], m.gain[s][d]);
        m.last = m.gain;
        return;
    }
    if (m.to_splitter < 0 || static_cast<size_t>(m.to_splitter) >= splitters_.size() || !m.buffers) return;
    const auto& list = splitters_[static_cast<size_t>(m.to_splitter)];
    for (size_t i = 0; i < list.size(); ++i) { // the destinations are dealt out to the mix's buffers in turn
        if (list[i] < 0 || static_cast<size_t>(list[i]) >= destinations_.size()) continue;
        SplitterDestination& d = destinations_[static_cast<size_t>(list[i])];
        if (!d.in_use || d.mix_id >= mixes_.size() || !mixes_[d.mix_id].in_use) continue;
        MixInfo& to = mixes_[d.mix_id];
        std::vector<float> px = m.samples[i % m.buffers];
        for (u32 f = 0; f < 2; ++f) if (d.biquad[f].enabled) for (float& x : px) x = d.filter[f].Step(d.biquad[f], x);
        for (u32 b = 0; b < to.buffers; ++b) AddRamp(px, to.samples[b], d.last[b] * m.volume, d.volume[b] * m.volume);
        d.last = d.volume;
    }
}

void AudioRenderer::RunSinks(std::vector<float>& stereo) {
    const u32 n = p_.sample_count;
    MixInfo& m = mixes_[0];
    auto input = [&](const SinkInfo& s, u32 c) -> const std::vector<float>* { return c < s.inputs.size() && s.inputs[c] < m.samples.size() ? &m.samples[s.inputs[c]] : nullptr; };
    for (SinkInfo& s : sinks_) {
        if (!s.in_use || !m.in_use) continue;
        if (s.type == 2) { // each input's samples of the frame, one after the other, 16 bits
            std::vector<i16> px(n);
            for (u32 c = 0; c < s.inputs.size(); ++c) {
                const auto* in = input(s, c);
                for (u32 k = 0; k < n; ++k) px[k] = in ? static_cast<i16>(std::clamp((*in)[k], -32768.0f, 32767.0f)) : i16{0};
                if (u64{s.position} + n * 2 > s.size) s.position = 0;
                if (n * 2 > s.size || memory_->Write(s.address + s.position, px.data(), n * 2) != MemFault::None) { ++unreadable_; break; }
                s.position += n * 2;
                if (s.position >= s.size) s.position = 0;
            }
            continue;
        }
        const std::vector<float>* in[kMaxChannels] = {};
        for (u32 c = 0; c < kMaxChannels; ++c) in[c] = input(s, c);
        const size_t channels = s.inputs.size();
        for (u32 k = 0; k < n; ++k) {
            auto x = [&](u32 c) { return in[c] ? (*in[c])[k] : 0.0f; };
            float left = x(0), right = channels == 1 ? x(0) : x(1);
            if (channels == 6) { // front left and right, centre, low frequency, back left and right: to stereo
                const float shared = x(2) * s.coefficient[1] + x(3) * s.coefficient[2];
                left = x(0) * s.coefficient[0] + shared + x(4) * s.coefficient[3];
                right = x(1) * s.coefficient[0] + shared + x(5) * s.coefficient[3];
            }
            stereo[2 * k] += left;
            stereo[2 * k + 1] += right;
        }
    }
}

void AudioRenderer::Frame(std::vector<float>& out) {
    const u32 n = p_.sample_count;
    std::vector<float> stereo(size_t{n} * 2, 0.0f);
    for (MixInfo& m : mixes_) {
        if (!m.in_use) { m.samples.clear(); m.fade.clear(); continue; }
        m.samples.assign(m.buffers, std::vector<float>(n, 0.0f));
        m.fade.resize(m.buffers, 0.0f);
    }
    std::vector<Voice*> list;
    for (Voice& v : voices_) if (v.in_use) list.push_back(&v);
    std::stable_sort(list.begin(), list.end(), [](const Voice* a, const Voice* b) { return a->sort < b->sort; });
    for (Voice* v : list) RenderVoice(*v);
    std::vector<Effect*> effects;
    for (Effect& e : effects_) if (e.type) effects.push_back(&e);
    std::stable_sort(effects.begin(), effects.end(), [](const Effect* a, const Effect* b) { return a->order < b->order; });
    for (u32 id : MixOrder()) {
        MixInfo& m = mixes_[id];
        for (u32 b = 0; b < m.buffers; ++b) {
            float& f = m.fade[b];
            if (std::abs(f) < 1) { f = 0; continue; }
            for (u32 k = 0; k < n; ++k) { f *= 0.962f; m.samples[b][k] += f; }
        }
        for (Effect* e : effects)
            if (e->mix_id == static_cast<i32>(id)) { RunEffect(*e, m); e->reset = false; }
        if (id != 0) SendMix(m);
        else for (u32 b = 0; b < m.buffers; ++b) for (float& x : m.samples[b]) x *= m.volume;
    }
    RunSinks(stereo);
    ++frames_;
    if (p_.sample_rate == kSampleRate) { out = std::move(stereo); return; }
    // 32 kHz to 48 kHz: three samples for two, on straight lines between them
    out.resize(size_t{kTickFrames} * 2);
    for (u32 k = 0; k < kTickFrames; ++k) {
        const u32 pos = k * 2, whole = pos / 3;
        const float f = static_cast<float>(pos % 3) / 3.0f;
        for (u32 c = 0; c < 2; ++c) {
            const float a = whole ? stereo[2 * (whole - 1) + c] : last_out_[c], b = stereo[2 * whole + c];
            out[2 * k + c] = a + (b - a) * f;
        }
    }
    for (u32 c = 0; c < 2; ++c) last_out_[c] = stereo[2 * (n - 1) + c];
}

void AudioRenderer::Mix(i32* acc, u32 frames) {
    bool signal = false;
    {
        std::lock_guard<std::mutex> l(m_);
        if (!started_) return;
        while (pending_.size() < size_t{frames} * 2) {
            std::vector<float> f;
            Frame(f);
            pending_.insert(pending_.end(), f.begin(), f.end());
            signal = true;
        }
        const float volume = device_volume ? device_volume->load(std::memory_order_relaxed) : 1.0f;
        for (size_t k = 0; k < size_t{frames} * 2; ++k) acc[k] += static_cast<i32>(std::lrint(std::clamp(pending_[k] * volume, -1.0e6f, 1.0e6f)));
        pending_.erase(pending_.begin(), pending_.begin() + static_cast<long>(size_t{frames} * 2));
    }
    if (signal && on_frame) on_frame();
}

} // namespace nexus::audio
