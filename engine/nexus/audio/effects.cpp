// SPDX-License-Identifier: GPL-3.0-or-later
// The audio renderer's effects. Original NEXUS code; see renderer.h for where the parameters' layouts
// come from. Fixed-point parameters have 14 fraction bits.
#include "audio/effects.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace nexus::audio {

namespace {
template <typename T> T At(const std::array<u8, 0xA0>& p, size_t o) { T v; std::memcpy(&v, p.data() + o, sizeof v); return v; }
float Q14(const std::array<u8, 0xA0>& p, size_t o) { return static_cast<float>(At<i32>(p, o)) / 16384.0f; }
float FromMillibels(float mb) { return mb <= -10000 ? 0.0f : std::pow(10.0f, std::min(mb, 2000.0f) / 2000.0f); }

// What each reverberator output i adds to channel c: outputs are used as they are, one for each channel.
constexpr float kLineSeconds[4] = {0.0297f, 0.0371f, 0.0411f, 0.0437f};       // co-prime-ish lengths (Schroeder)
constexpr float kDiffuserSeconds[4] = {0.0050f, 0.0017f, 0.0067f, 0.0031f};
constexpr float kEarlySeconds[6] = {0.0043f, 0.0215f, 0.0225f, 0.0268f, 0.0270f, 0.0298f}; // added to the pre-delay
constexpr float kEarlyGain[6] = {0.841f, 0.504f, 0.491f, 0.379f, 0.380f, 0.346f};
constexpr float kMaxPreDelay = 0.5f;
} // namespace

void Reverb::Reset(const Settings& s) {
    pre_.Size(static_cast<size_t>((kMaxPreDelay + 0.1f + 0.2f) * s.rate) + 2);
    for (int i = 0; i < 4; ++i) {
        line_[i].Size(static_cast<size_t>(kLineSeconds[i] * 2.1f * s.rate) + 2);
        diffuser_[i].Size(static_cast<size_t>(kDiffuserSeconds[i] * s.rate) + 2);
        lp_[i] = 0;
    }
    in_lp_ = 0;
    Set(s);
}

void Reverb::Set(const Settings& s) {
    s_ = s;
    const float pre = std::clamp(s.pre_delay, 0.0f, kMaxPreDelay);
    for (int i = 0; i < 6; ++i) tap_[i] = std::max<size_t>(1, static_cast<size_t>((pre + kEarlySeconds[i]) * s.rate));
    late_ = std::max<size_t>(1, static_cast<size_t>((pre + std::clamp(s.late_delay, 0.0f, 0.2f)) * s.rate));
    const float decay = std::max(s.decay, 0.01f), high = std::max(decay * std::clamp(s.high_ratio, 0.05f, 2.0f), 0.01f);
    const float w = std::cos(6.2831853f * std::min(s.corner, s.rate * 0.45f) / s.rate);
    for (int i = 0; i < 4; ++i) {
        length_[i] = std::max<size_t>(1, static_cast<size_t>(kLineSeconds[i] * std::clamp(s.size, 0.1f, 2.0f) * s.rate));
        diffuse_[i] = std::max<size_t>(1, static_cast<size_t>(kDiffuserSeconds[i] * s.rate));
        const float t = static_cast<float>(length_[i]) / s.rate;
        gain_[i] = std::pow(10.0f, -3.0f * t / decay); // 60 dB down after the decay time
        // a one-pole low-pass whose gain at the corner is the high frequencies' share
        const float g = std::min(std::pow(10.0f, -3.0f * t / high) / gain_[i], 0.9999f), g2 = g * g;
        const float a = 1 - g2, b = 2 * (1 - g2 * w);
        damp_[i] = g >= 0.999f ? 0.0f : std::clamp((b - std::sqrt(std::max(b * b - 4 * a * a, 0.0f))) / (2 * a), 0.0f, 0.99f);
    }
    const float g = std::clamp(s.input_high, 0.0f, 0.9999f), a = 1 - g * g, b = 2 * (1 - g * g * w);
    in_coefficient_ = g >= 0.999f ? 0.0f : std::clamp((b - std::sqrt(std::max(b * b - 4 * a * a, 0.0f))) / (2 * a), 0.0f, 0.99f);
}

void Reverb::Step(float in, std::array<float, 6>& out) {
    in_lp_ += (1 - in_coefficient_) * (in - in_lp_);
    pre_.Push(in_lp_);
    for (int i = 0; i < 6; ++i) out[i] = pre_.Tap(tap_[i]) * kEarlyGain[i] * s_.early_gain;
    const float feed = pre_.Tap(late_);
    float l[4], sum = 0;
    for (int i = 0; i < 4; ++i) {
        lp_[i] += (1 - damp_[i]) * (line_[i].Tap(length_[i]) - lp_[i]);
        l[i] = lp_[i] * gain_[i];
        sum += l[i];
    }
    for (int i = 0; i < 4; ++i) { // Householder: each line gets itself minus half of the sum (keeps the energy)
        float v = feed * (i & 1 ? -0.5f : 0.5f) + l[i] - 0.5f * sum;
        const float g = 0.6f * std::clamp(s_.diffusion, 0.0f, 1.0f), d = diffuser_[i].Tap(diffuse_[i]);
        const float x = v - g * d;
        diffuser_[i].Push(x);
        line_[i].Push(d + g * x);
    }
    const float late[6] = {l[0] + l[1], l[2] + l[3], l[0] - l[2], l[1] - l[3], l[0] - l[3], l[1] - l[2]};
    for (int i = 0; i < 6; ++i) out[i] += late[i] * s_.late_gain;
}

float BiquadState::Step(const Biquad& f, float x) {
    const float y = f.b[0] * x + f.b[1] * x1 + f.b[2] * x2 + f.a[0] * y1 + f.a[1] * y2;
    x2 = x1; x1 = x; y2 = y1;
    y1 = std::abs(y) < 1e-15f ? 0.0f : y; // (no denormals circling in the filter)
    return y;
}

void AudioRenderer::RunEffect(Effect& e, MixInfo& mix) {
    const auto& p = e.param;
    const u32 n = p_.sample_count;
    auto buffer = [&](size_t offset) -> std::vector<float>* { // the mix's buffer named at an offset of the parameters
        const i8 b = At<i8>(p, offset);
        return b >= 0 && static_cast<u32>(b) < mix.samples.size() ? &mix.samples[static_cast<size_t>(b)] : nullptr;
    };
    auto pass = [&](u32 count, size_t outputs) { // disabled: the inputs go to the outputs unchanged
        std::vector<std::vector<float>> in(count);
        for (u32 i = 0; i < count; ++i) if (auto* b = buffer(i)) in[i] = *b;
        for (u32 i = 0; i < count; ++i) if (auto* b = buffer(outputs + i); b && !in[i].empty()) *b = in[i];
    };
    if (!e.state) e.state = std::make_shared<EffectState>();
    EffectState& s = *e.state;

    switch (e.type) {
    case 1: { // buffer mixer: each pair's input times a volume is added to its output
        if (!e.enabled) return;
        const u32 count = std::min(At<u32>(p, 0x90), kMaxMixBuffers);
        for (u32 i = 0; i < count; ++i) {
            auto *in = buffer(i), *out = buffer(0x18 + i);
            const float g = At<float>(p, 0x30 + 4 * i);
            if (in && out && g != 0) for (u32 k = 0; k < n; ++k) (*out)[k] += (*in)[k] * g;
        }
        return;
    }
    case 2: case 8: { // aux: the inputs go to the guest, its samples come back; capture: only the first half
        const u32 count = std::min(At<u32>(p, 0x30), kMaxMixBuffers), max = At<u32>(p, 0x38);
        // each area: the guest's counters (0x40 bytes), the renderer's (read offset, write offset), the samples
        const u64 send = At<u64>(p, 0x40), back = At<u64>(p, 0x50);
        auto ring = [&](u64 area, bool write) {
            u32 info[2];
            if (!area || !max || n * count > max || !Read(area + 0x40, info, 8)) { ++unreadable_; return; }
            if (!e.enabled) { // starts again from the beginning when it is enabled
                const u32 zero[4] = {};
                if (memory_->Write(area + 0x40, zero, 8) != MemFault::None || memory_->Write(area + 0x4C, zero, 4) != MemFault::None) ++unreadable_;
                return;
            }
            u32& at = info[write ? 1 : 0];
            at %= max;
            std::vector<i32> px(n);
            for (u32 c = 0; c < count; ++c) { // one channel's frame after the other
                auto* b = buffer(write ? c : 0x18 + c);
                if (write && b) for (u32 k = 0; k < n; ++k) px[k] = static_cast<i32>(std::clamp((*b)[k], -8388608.0f, 8388607.0f));
                const u32 from = (at + c * n) % max, first = std::min(n, max - from);
                const u64 data = area + 0x80;
                const bool ok = write ? memory_->Write(data + 4ull * from, px.data(), 4 * first) == MemFault::None &&
                                            (first == n || memory_->Write(data, px.data() + first, 4 * (n - first)) == MemFault::None)
                                      : Read(data + 4ull * from, px.data(), 4 * first) && (first == n || Read(data, px.data() + first, 4 * (n - first)));
                if (!ok) { ++unreadable_; return; }
                if (!write && b) for (u32 k = 0; k < n; ++k) (*b)[k] = static_cast<float>(px[k]);
            }
            at = (at + n * count) % max;
            if (memory_->Write(area + 0x40, info, 8) != MemFault::None) ++unreadable_;
        };
        ring(send, true);
        if (e.type == 8) return;
        ring(back, false);
        if (!e.enabled) pass(count, 0x18);
        return;
    }
    case 3: { // delay: feedback to the own channel and (channel spread) to the neighbours, low-passed
        const u32 count = std::min<u32>(At<u16>(p, 0x0E), kMaxChannels);
        if (!e.enabled) { pass(count, 6); s.started = false; return; }
        const float rate = std::max(Q14(p, 0x18), 1.0f); // kHz
        if (!s.started || e.reset) {
            for (Line& l : s.line) l.Size(static_cast<size_t>(std::clamp(static_cast<float>(At<u32>(p, 0x10)) * rate, 1.0f, 480000.0f)) + 1);
            s.low_pass = {};
        }
        const size_t back = std::max<size_t>(1, static_cast<size_t>(std::clamp(static_cast<float>(At<u32>(p, 0x14)) * rate, 1.0f, 480000.0f)));
        const float in_gain = Q14(p, 0x1C), feedback = Q14(p, 0x20), wet = Q14(p, 0x24), dry = Q14(p, 0x28), spread = Q14(p, 0x2C), low = std::clamp(Q14(p, 0x30), 0.0f, 1.0f) * 0.95f;
        std::vector<float>* in[kMaxChannels] = {};
        std::vector<float>* out[kMaxChannels] = {};
        for (u32 c = 0; c < count; ++c) { in[c] = buffer(c); out[c] = buffer(6 + c); }
        for (u32 k = 0; k < n; ++k) {
            float x[kMaxChannels] = {}, d[kMaxChannels] = {};
            for (u32 c = 0; c < count; ++c) { x[c] = in[c] ? (*in[c])[k] : 0; d[c] = s.line[c].Tap(back); }
            for (u32 c = 0; c < count; ++c) {
                // stereo pairs: (0, 1), (2, 3), (4, 5); a single channel keeps everything
                const u32 other = count > 1 ? (c ^ 1u) < count ? c ^ 1u : 0 : c;
                const float v = x[c] * in_gain + feedback * ((1 - spread) * d[c] + spread * d[other]);
                s.low_pass[c] += (1 - low) * (v - s.low_pass[c]);
                s.line[c].Push(s.low_pass[c]);
                if (out[c]) (*out[c])[k] = x[c] * dry + d[c] * wet;
            }
        }
        s.started = true;
        return;
    }
    case 4: case 5: { // reverb, and the one with the I3DL2 parameters
        const u32 count = std::min<u32>(At<u16>(p, 0x0E), kMaxChannels);
        if (!e.enabled) { pass(count, 6); s.started = false; return; }
        Reverb::Settings r;
        float dry, wet = 1;
        if (e.type == 4) {
            r.rate = std::max(Q14(p, 0x10) * 1000, 8000.0f);
            r.early_gain = Q14(p, 0x18);
            r.pre_delay = Q14(p, 0x1C) / 1000;
            r.late_gain = Q14(p, 0x24);
            r.decay = Q14(p, 0x28);
            r.high_ratio = Q14(p, 0x2C);
            r.diffusion = Q14(p, 0x30);
            // the early and late modes (0..4: small room, large room, hall, cathedral, none): the lines' size
            static const float kSize[5] = {0.6f, 1.0f, 1.5f, 2.0f, 1.0f};
            const u32 early = At<u32>(p, 0x14), late = At<u32>(p, 0x20);
            r.size = kSize[std::min(late, 4u)];
            if (early >= 5) r.early_gain = 0;
            const float base = Q14(p, 0x34);
            r.early_gain *= base; r.late_gain *= base;
            r.late_delay = 0.02f;
            wet = Q14(p, 0x38);
            dry = Q14(p, 0x3C);
        } else {
            r.rate = static_cast<float>(std::clamp<u32>(At<u32>(p, 0x14), 8000, 48000));
            const float room = FromMillibels(At<float>(p, 0x28));
            r.input_high = FromMillibels(At<float>(p, 0x18));
            r.corner = std::clamp(At<float>(p, 0x1C), 20.0f, 20000.0f);
            r.decay = At<float>(p, 0x20);
            r.high_ratio = At<float>(p, 0x24);
            r.early_gain = room * FromMillibels(At<float>(p, 0x2C));
            r.late_gain = room * FromMillibels(At<float>(p, 0x30));
            r.diffusion = At<float>(p, 0x34) / 100;
            r.pre_delay = At<float>(p, 0x38);
            r.late_delay = At<float>(p, 0x3C);
            r.size = 0.5f + std::clamp(At<float>(p, 0x40), 0.0f, 100.0f) / 100;
            dry = At<float>(p, 0x44);
        }
        if (!s.started || e.reset) s.reverb.Reset(r); else s.reverb.Set(r);
        s.started = true;
        std::vector<float>* in[kMaxChannels] = {};
        std::vector<float>* out[kMaxChannels] = {};
        for (u32 c = 0; c < count; ++c) { in[c] = buffer(c); out[c] = buffer(6 + c); }
        const float share = count ? 1.0f / std::sqrt(static_cast<float>(count)) : 0;
        for (u32 k = 0; k < n; ++k) {
            float x[kMaxChannels] = {}, sum = 0;
            for (u32 c = 0; c < count; ++c) { x[c] = in[c] ? (*in[c])[k] : 0; if (c != 3) sum += x[c]; } // (not the low-frequency channel)
            std::array<float, 6> y;
            s.reverb.Step(sum * share, y);
            for (u32 c = 0; c < count; ++c) if (out[c]) (*out[c])[k] = x[c] * dry + (c == 3 ? 0 : y[c] * wet);
        }
        return;
    }
    case 6: { // biquad filter
        Biquad f;
        u32 count;
        if (rev_ >= 15) { // floats
            for (u32 i = 0; i < 3; ++i) f.b[i] = At<float>(p, 0x10 + 4 * i);
            for (u32 i = 0; i < 2; ++i) f.a[i] = At<float>(p, 0x1C + 4 * i);
            count = static_cast<u32>(std::max<i8>(At<i8>(p, 0x24), 0));
        } else {
            for (u32 i = 0; i < 3; ++i) f.b[i] = At<i16>(p, 0x0C + 2 * i) / 16384.0f;
            for (u32 i = 0; i < 2; ++i) f.a[i] = At<i16>(p, 0x12 + 2 * i) / 16384.0f;
            count = static_cast<u32>(std::max<i8>(At<i8>(p, 0x16), 0));
        }
        count = std::min(count, kMaxChannels);
        if (!e.enabled) { pass(count, 6); s.biquad = {}; return; }
        if (e.reset) s.biquad = {};
        for (u32 c = 0; c < count; ++c) {
            auto *in = buffer(c), *out = buffer(6 + c);
            if (in && out) for (u32 k = 0; k < n; ++k) (*out)[k] = s.biquad[c].Step(f, (*in)[k]);
        }
        return;
    }
    case 7: { // limiter: gain falls ahead of a peak by the look-ahead, and comes back slowly
        const u32 count = std::min<u32>(At<u16>(p, 0x0E), kMaxChannels);
        if (!e.enabled) { pass(count, 6); s.started = false; return; }
        const size_t ahead = static_cast<size_t>(std::clamp(At<i32>(p, 0x38), 1, 48000)), longest = static_cast<size_t>(std::clamp(At<i32>(p, 0x3C), 1, 48000));
        if (!s.started || e.reset) {
            for (auto& l : s.line) l.Size(std::max(ahead, longest) + 1);
            s.average = {};
            s.gain.fill(1.0f);
        }
        const float attack = std::clamp(At<float>(p, 0x24), 0.0f, 1.0f), release = std::clamp(At<float>(p, 0x28), 0.0f, 1.0f);
        const float threshold = std::max(At<float>(p, 0x2C), 1e-4f), in_gain = At<float>(p, 0x30), out_gain = At<float>(p, 0x34);
        const bool statistics = p[0x41] && rev_ >= 9;
        float peak[kMaxChannels] = {}, least[kMaxChannels];
        std::memcpy(peak, e.result.data(), sizeof peak);
        std::memcpy(least, e.result.data() + sizeof peak, sizeof least);
        if (!s.started || p[0x42]) { std::fill_n(peak, kMaxChannels, 0.0f); std::fill_n(least, kMaxChannels, 1.0f); }
        for (u32 c = 0; c < count; ++c) {
            auto *in = buffer(c), *out = buffer(6 + c);
            if (!in || !out) continue;
            for (u32 k = 0; k < n; ++k) {
                const float x = (*in)[k] / 32768.0f * in_gain, a = std::abs(x);
                s.average[c] += (a - s.average[c]) * (a > s.average[c] ? attack : release); // (the coefficients are steps towards the target)
                const float want = s.average[c] > threshold ? threshold / s.average[c] : 1.0f;
                s.gain[c] += (want - s.gain[c]) * (want < s.gain[c] ? attack : release);
                const float d = s.line[c].Tap(ahead);
                s.line[c].Push(x);
                (*out)[k] = std::clamp(d * s.gain[c] * out_gain, -1.0f, 1.0f) * 32768.0f;
                peak[c] = std::max(peak[c], a);
                least[c] = std::min(least[c], s.gain[c]);
            }
        }
        s.started = true;
        if (statistics) {
            std::memcpy(e.result.data(), peak, sizeof peak);
            std::memcpy(e.result.data() + sizeof peak, least, sizeof least);
        }
        return;
    }
    case 9: { // compressor: one gain for all channels, from their mean square
        const u32 count = std::min<u32>(At<u16>(p, 0x0E), kMaxChannels);
        if (!e.enabled) { pass(count, 6); s.started = false; return; }
        if (!s.started || e.reset) { s.envelope = 0; s.gain[0] = 1; }
        const float rate = static_cast<float>(std::max(At<i32>(p, 0x10), 8000));
        const float threshold = At<float>(p, 0x14), ratio = std::max(At<float>(p, 0x18), 1.0f), out_gain = At<float>(p, 0x30); // dB, x:1, dB
        auto step = [&](i32 us) { return 1 - std::exp(-1.0f / (std::max(static_cast<float>(us) * 1e-6f, 1e-5f) * rate)); };
        const float attack = step(At<i32>(p, 0x1C)), release = step(At<i32>(p, 0x20));
        const float makeup = p[0x35] ? -threshold * (1 - 1 / ratio) * 0.5f : 0;
        std::vector<float>* in[kMaxChannels] = {};
        std::vector<float>* out[kMaxChannels] = {};
        for (u32 c = 0; c < count; ++c) { in[c] = buffer(c); out[c] = buffer(6 + c); }
        for (u32 k = 0; k < n; ++k) {
            float x[kMaxChannels] = {}, sum = 0;
            for (u32 c = 0; c < count; ++c) { x[c] = in[c] ? (*in[c])[k] : 0; sum += x[c] * x[c]; }
            const float level = sum / (static_cast<float>(std::max(count, 1u)) * 32768.0f * 32768.0f);
            s.envelope += (level - s.envelope) * (level > s.envelope ? attack : release);
            const float db = 10 * std::log10(std::max(s.envelope, 1e-12f)), over = std::max(db - threshold, 0.0f);
            const float g = std::pow(10.0f, (makeup + out_gain - over * (1 - 1 / ratio)) / 20);
            for (u32 c = 0; c < count; ++c) if (out[c]) (*out[c])[k] = x[c] * g;
        }
        s.started = true;
        return;
    }
    default: Fault("audio effect type " + std::to_string(e.type)); return;
    }
}

} // namespace nexus::audio
