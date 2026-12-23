// SPDX-License-Identifier: GPL-3.0-or-later
// The state an audio renderer's effect keeps between frames. Original NEXUS code; see renderer.h.
#pragma once

#include <algorithm>
#include <array>
#include <vector>

#include "audio/renderer.h"

namespace nexus::audio {

// A delay line of whole samples.
struct Line {
    std::vector<float> data;
    size_t at = 0;
    void Size(size_t n) { data.assign(std::max<size_t>(n, 1), 0.0f); at = 0; }
    void Push(float v) { data[at] = v; at = at + 1 == data.size() ? 0 : at + 1; }
    float Tap(size_t back) const { // the sample pushed `back` pushes ago (1: the last)
        back = std::min(std::max<size_t>(back, 1), data.size());
        return data[at >= back ? at - back : at + data.size() - back];
    }
};

// NEXUS's reverberator, driven by either of the guest's two reverbs: a pre-delay line whose taps are the
// early reflections, and four delay lines fed back through a lossless matrix, each with the gain and the
// low-pass that give the asked decay time at low and at high frequencies.
struct Reverb {
    struct Settings {
        float rate = 48000;
        float pre_delay = 0, late_delay = 0;     // seconds
        float early_gain = 0, late_gain = 0;     // linear
        float decay = 1, high_ratio = 1;         // seconds; the decay time at high frequencies relative to it
        float diffusion = 1;                     // 0..1: an all-pass in front of each line
        float size = 1;                          // the lines' lengths relative to the usual ones
        float input_high = 1;                    // the input's gain above `corner`
        float corner = 5000;                     // Hz
    };
    void Reset(const Settings& s);
    void Set(const Settings& s);
    // One input sample to six decorrelated outputs.
    void Step(float in, std::array<float, 6>& out);

private:
    Settings s_;
    Line pre_, line_[4], diffuser_[4];
    std::array<size_t, 6> tap_{};
    size_t late_ = 1, length_[4] = {1, 1, 1, 1}, diffuse_[4] = {1, 1, 1, 1};
    float gain_[4] = {}, damp_[4] = {}, lp_[4] = {}, in_lp_ = 0, in_coefficient_ = 0;
};

class EffectState {
public:
    std::array<BiquadState, kMaxMixBuffers> biquad{};
    std::array<Line, kMaxChannels> line;   // delay, limiter look-ahead
    std::array<float, kMaxChannels> low_pass{};
    Reverb reverb;
    std::array<float, kMaxChannels> average{}, gain{};
    float envelope = 0;
    bool started = false;
};

} // namespace nexus::audio
