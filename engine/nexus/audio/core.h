// SPDX-License-Identifier: GPL-3.0-or-later
// The NEXUS audio core: one 48 kHz stereo mix of every guest audio source (audout sessions, audio
// renderers), made every 5 ms of emulated time from a kernel host timer and written to the host
// sink (audio/sink.h). Guest time drives it, so a buffer is released to the guest when its samples
// have been mixed, as on the console's audio clock, whatever the host's speed; the sink absorbs
// the difference (dropping or filling with silence, both counted). Original NEXUS code.
#pragma once

#include <atomic>
#include <memory>
#include <vector>

#include "audio/sink.h"

namespace nexus::kernel { class Kernel; }

namespace nexus::audio {

constexpr u32 kTickFrames = 240;           // 5 ms at 48 kHz
constexpr u64 kTickTicks = 19'200'000 / 200; // 5 ms of 19.2 MHz system ticks

class Source {
public:
    virtual ~Source() = default;
    // Adds `frames` stereo frames to `acc` (interleaved L, R; 16-bit scale, unclamped).
    virtual void Mix(i32* acc, u32 frames) = 0;
};

class AudioCore {
public:
    explicit AudioCore(std::unique_ptr<Sink> sink) : sink_(std::move(sink)) {}
    void Add(std::shared_ptr<Source> s);
    void Remove(const Source* s);
    // Starts the 5 ms timer on `k` (once).
    void Start(kernel::Kernel& k);
    // Mixes `frames` frames and writes them to the sink (the timer calls it; tests may too).
    void Tick(u32 frames = kTickFrames);
    Sink& sink() { return *sink_; }
    // The host's volume over the whole mix (0..2; the NEXUS app's 0-200 %), applied before clamping.
    void set_gain(float g) { gain_ = g < 0 ? 0 : g > 2 ? 2 : g; }
    void set_mono(bool on) { mono_ = on; } // both speakers get the middle of left and right
    u64 frames_mixed() const { return mixed_; }
    u64 clipped() const { return clipped_; } // samples over the 16-bit range: clamped, or with a gain above 1 rounded off (Limit)

private:
    std::unique_ptr<Sink> sink_;
    std::vector<std::weak_ptr<Source>> sources_;
    std::vector<i32> acc_;
    std::vector<i16> out_;
    bool started_ = false;
    std::atomic<bool> mono_{false};
    std::atomic<float> gain_{1.0f}; // set from the host's thread
    u64 mixed_ = 0, clipped_ = 0;
};

} // namespace nexus::audio
