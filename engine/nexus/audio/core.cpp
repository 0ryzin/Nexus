// SPDX-License-Identifier: GPL-3.0-or-later
// The audio core (see core.h). Original NEXUS code.
#include "audio/core.h"

#include <algorithm>

#include "kernel/kernel.h"

namespace nexus::audio {

void AudioCore::Add(std::shared_ptr<Source> s) { sources_.push_back(s); }

void AudioCore::Remove(const Source* s) {
    sources_.erase(std::remove_if(sources_.begin(), sources_.end(), [s](const std::weak_ptr<Source>& w) {
        auto p = w.lock();
        return !p || p.get() == s;
    }), sources_.end());
}

void AudioCore::Start(kernel::Kernel& k) {
    if (started_) return;
    started_ = true;
    k.AddHostTimer(kTickTicks, [this] { Tick(); });
}

// Louder than the game's own level: what goes over three quarters of the range is bent towards its end instead of cut off.
static i32 Limit(i32 v) {
    constexpr i32 kFrom = 24576, kRoom = 32767 - kFrom;
    const i64 over = std::abs(i64{v}) - kFrom;
    if (over <= 0) return v;
    const i32 out = kFrom + static_cast<i32>(over * kRoom / (over + kRoom));
    return v < 0 ? -out : out;
}

void AudioCore::Tick(u32 frames) {
    acc_.assign(u64{frames} * kChannels, 0);
    // sources may go away between ticks: their weak pointers are dropped here
    for (size_t i = 0; i < sources_.size();) {
        auto s = sources_[i].lock();
        if (!s) { sources_.erase(sources_.begin() + static_cast<long>(i)); continue; }
        s->Mix(acc_.data(), frames);
        ++i;
    }
    out_.resize(acc_.size());
    const float gain = gain_.load(std::memory_order_relaxed);
    if (mono_.load(std::memory_order_relaxed))
        for (size_t i = 0; i < acc_.size(); i += 2) acc_[i] = acc_[i + 1] = (acc_[i] + acc_[i + 1]) / 2;
    for (size_t i = 0; i < acc_.size(); ++i) {
        const i32 v = gain == 1.0f ? acc_[i] : static_cast<i32>(acc_[i] * gain);
        if (v > 32767 || v < -32768) ++clipped_;
        out_[i] = static_cast<i16>(gain > 1.0f ? Limit(v) : std::clamp(v, -32768, 32767));
    }
    sink_->Write(out_.data(), frames);
    mixed_ += frames;
}

} // namespace nexus::audio
