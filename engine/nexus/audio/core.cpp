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
    for (size_t i = 0; i < acc_.size(); ++i) {
        const i32 v = gain == 1.0f ? acc_[i] : static_cast<i32>(acc_[i] * gain);
        if (v > 32767 || v < -32768) ++clipped_;
        out_[i] = static_cast<i16>(std::clamp(v, -32768, 32767));
    }
    sink_->Write(out_.data(), frames);
    mixed_ += frames;
}

} // namespace nexus::audio
