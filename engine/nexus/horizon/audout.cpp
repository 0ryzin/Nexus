// SPDX-License-Identifier: GPL-3.0-or-later
// audout:u, the simple audio output service: IAudioOutManager (list and open the "DeviceOut"
// output) and IAudioOut (start, stop, append and release buffers, the buffer event, played sample
// count, flush, volume). Command numbers and argument layouts as libnx's client sends them
// (services/audout.c; ISC licence, read, not copied). Each opened output is a source of the audio
// core (audio/core.h): while started, it plays its queued buffers in order, 48 kHz stereo 16-bit,
// and releases each one, signalling the buffer event, once its samples have been mixed. Original
// NEXUS code.
#include <algorithm>
#include <cstring>
#include <deque>
#include <mutex>

#include "audio/core.h"
#include "horizon/services.h"
#include "horizon/table_service.h"
#include "kernel/kernel.h"
#include "memory/address_space.h"

namespace nexus::horizon {

namespace audio = nexus::audio;

namespace {
constexpr u32 kStarted = 0, kStopped = 1; // AudioOutState
constexpr u32 kPcmInt16 = 2;              // PcmFormat_Int16
constexpr u32 kMaxBuffers = 32;           // buffers an output holds at once (the console's limit)
constexpr size_t kNameBytes = 0x100;
constexpr kernel::Result AudioError(u32 description) { return {153, description}; }
constexpr kernel::Result kNotFound = AudioError(1), kInvalidSampleRate = AudioError(3), kBufferCountReached = AudioError(8), kInvalidChannelCount = AudioError(10);

struct AudioOut final : audio::Source {
    struct Buf { u64 tag, address, bytes, played = 0; };
    std::mutex m;
    std::shared_ptr<mem::AddressSpace> memory;
    kernel::Kernel* kernel = nullptr;
    std::shared_ptr<kernel::ReadableEvent> event = std::make_shared<kernel::ReadableEvent>();
    std::deque<Buf> queued;
    std::deque<u64> released;
    u32 channels = audio::kChannels; // of the queued samples: 2, or 6 (front, centre, low frequency, back), which are mixed to 2
    u32 state = kStopped;
    float volume = 1.0f;
    u64 played_frames = 0;
    std::string fault; // a guest buffer that could not be read (reported at the next command)

    void Release(Buf& b) {
        released.push_back(b.tag);
        if (kernel) kernel->SignalEvent(*event);
    }
    void Mix(i32* acc, u32 frames) override {
        std::lock_guard<std::mutex> g(m);
        if (state != kStarted) return;
        u32 done = 0;
        std::vector<i16> px;
        while (done < frames && !queued.empty()) {
            Buf& b = queued.front();
            const u64 left = (b.bytes - b.played) / (channels * 2);
            const u32 n = static_cast<u32>(std::min<u64>(left, frames - done));
            px.resize(u64{n} * channels);
            if (n && memory->Read(b.address + b.played, px.data(), px.size() * 2, Access::Read) != MemFault::None) {
                fault = "audout: a queued buffer is in unmapped memory";
                px.assign(px.size(), 0);
            }
            if (channels == 6) { // with the console's default coefficients (audio/renderer.h)
                for (u32 i = 0; i < n; ++i) {
                    const i16* s = &px[u64{i} * 6];
                    const float middle = 0.707f * s[2] + 0.251f * s[3];
                    for (u32 side = 0; side < 2; ++side) acc[(u64{done} + i) * 2 + side] += static_cast<i32>((s[side] + middle + 0.707f * s[4 + side]) * volume);
                }
            } else {
                for (u32 i = 0; i < n * audio::kChannels; ++i) acc[u64{done} * audio::kChannels + i] += static_cast<i32>(px[i] * volume);
            }
            b.played += u64{n} * channels * 2;
            done += n;
            played_frames += n;
            if ((b.bytes - b.played) < channels * 2) { Release(b); queued.pop_front(); }
        }
    }
};

std::shared_ptr<kernel::ServiceObject> MakeAudioOutSession(std::shared_ptr<AudioOut> o) {
    auto s = std::make_shared<TableService>("IAudioOut");
    s->On(0, [o](CmifContext& c) { std::lock_guard<std::mutex> g(o->m); c.Out<u32>(o->state); return kReplied; }); // GetAudioOutState
    s->On(1, [o](CmifContext&) { std::lock_guard<std::mutex> g(o->m); o->state = kStarted; return kReplied; });     // StartAudioOut
    s->On(2, [o](CmifContext&) { std::lock_guard<std::mutex> g(o->m); o->state = kStopped; return kReplied; });     // StopAudioOut
    auto append = [o](bool autosel) {
        return [o, autosel](CmifContext& c) {
            u64 tag = 0;
            std::vector<u8> desc;
            if (!c.In(0, tag)) return c.Gap("AppendAudioOutBuffer without its key");
            if (!(autosel ? c.ReadAutoBuffer(0, desc) : c.ReadInBuffer(0, desc, true)) || desc.size() < 0x28)
                return c.Gap("AppendAudioOutBuffer without an AudioOutBuffer");
            u64 f[5];
            std::memcpy(f, desc.data(), sizeof f); // next, buffer, buffer_size, data_size, data_offset
            // (the data offset, f[4], plays no part: as in Lichii)
            if (f[3] > f[2]) return c.Gap("AppendAudioOutBuffer with more data than the buffer holds");
            std::lock_guard<std::mutex> g(o->m);
            if (o->queued.size() >= kMaxBuffers) { c.result = kBufferCountReached; return kReplied; }
            o->queued.push_back({tag, f[1], f[3] - f[3] % (o->channels * 2)});
            if (o->queued.back().bytes == 0) { o->Release(o->queued.back()); o->queued.pop_back(); }
            return kReplied;
        };
    };
    s->On(3, append(false));
    s->On(7, append(true));
    s->On(4, GivesEvent(o->event)); // RegisterBufferEvent
    auto get_released = [o](bool autosel) {
        return [o, autosel](CmifContext& c) {
            std::lock_guard<std::mutex> g(o->m);
            const u64 room = (autosel ? c.AutoBufferSize(0, true) : c.request.b.empty() ? 0 : c.request.b[0].size) / 8;
            std::vector<u64> tags;
            while (tags.size() < room && !o->released.empty()) { tags.push_back(o->released.front()); o->released.pop_front(); }
            size_t w = 0;
            if (!tags.empty() && !(autosel ? c.WriteAutoBuffer(0, tags.data(), tags.size() * 8, &w) : c.WriteOutBuffer(0, tags.data(), tags.size() * 8, &w)))
                return c.Gap("GetReleasedAudioOutBuffers without an output buffer");
            c.Out<u32>(static_cast<u32>(tags.size()));
            return kReplied;
        };
    };
    s->On(5, get_released(false));
    s->On(8, get_released(true));
    s->On(6, [o](CmifContext& c) { // ContainsAudioOutBuffer
        u64 tag = 0;
        c.In(0, tag);
        std::lock_guard<std::mutex> g(o->m);
        const bool in = std::any_of(o->queued.begin(), o->queued.end(), [tag](const AudioOut::Buf& b) { return b.tag == tag; });
        c.Out<u8>(in ? 1 : 0);
        return kReplied;
    });
    s->On(9, [o](CmifContext& c) { std::lock_guard<std::mutex> g(o->m); c.Out<u32>(static_cast<u32>(o->queued.size())); return kReplied; });
    s->On(10, [o](CmifContext& c) { std::lock_guard<std::mutex> g(o->m); c.Out<u64>(o->played_frames); return kReplied; });
    s->On(11, [o](CmifContext& c) { // FlushAudioOutBuffers: every queued buffer is released unplayed
        std::lock_guard<std::mutex> g(o->m);
        const bool any = !o->queued.empty();
        while (!o->queued.empty()) { o->Release(o->queued.front()); o->queued.pop_front(); }
        c.Out<u8>(any ? 1 : 0);
        return kReplied;
    });
    s->On(12, [o](CmifContext& c) { float v = 1; c.In(0, v); std::lock_guard<std::mutex> g(o->m); o->volume = std::clamp(v, 0.0f, 1.0f); return kReplied; });
    s->On(13, [o](CmifContext& c) { std::lock_guard<std::mutex> g(o->m); c.Out<float>(o->volume); return kReplied; });
    return s;
}
} // namespace

std::shared_ptr<kernel::ServiceObject> MakeAudout(std::shared_ptr<HostConfig> cfg) {
    auto s = std::make_shared<TableService>("audout:u");
    static const char kName[] = "DeviceOut";
    auto list = [](bool autosel) {
        return [autosel](CmifContext& c) {
            std::vector<u8> name(kNameBytes, 0);
            std::memcpy(name.data(), kName, sizeof kName);
            size_t w = 0;
            const bool room = autosel ? c.AutoBufferSize(0, true) >= kNameBytes : !c.request.b.empty() && c.request.b[0].size >= kNameBytes;
            if (room && !(autosel ? c.WriteAutoBuffer(0, name.data(), name.size(), &w) : c.WriteOutBuffer(0, name.data(), name.size(), &w)))
                return c.Gap("ListAudioOuts without an output buffer");
            c.Out<u32>(room ? 1 : 0);
            return kReplied;
        };
    };
    s->On(0, list(false));
    s->On(2, list(true));
    auto open = [cfg](bool autosel) {
        return [cfg, autosel](CmifContext& c) {
            u32 rate = 0, channels = 0;
            c.In(0, rate);
            c.In(4, channels);
            std::vector<u8> in_name;
            if (autosel) c.ReadAutoBuffer(0, in_name); else c.ReadInBuffer(0, in_name, true);
            const std::string want(in_name.begin(), std::find(in_name.begin(), in_name.end(), u8{0}));
            if (!want.empty() && want != kName) { c.result = kNotFound; return kReplied; }
            if (rate != 0 && rate != audio::kSampleRate) { c.result = kInvalidSampleRate; return kReplied; }
            // the channel count: libnx sends 2 << 16; the low half, where set, is taken as the count
            const u32 n = (channels & 0xFFFF) ? (channels & 0xFFFF) : (channels >> 16);
            if (n != 0 && n != 2 && n != 6) { c.result = kInvalidChannelCount; return kReplied; }
            if (!cfg->audio) return c.Gap("audout: no audio core (the host configuration has none)");
            auto o = std::make_shared<AudioOut>();
            o->memory = c.client.memory;
            if (n == 6) o->channels = 6;
            o->kernel = &c.kernel;
            cfg->audio->Add(o);
            cfg->audio->Start(c.kernel);
            std::vector<u8> name(kNameBytes, 0);
            std::memcpy(name.data(), kName, sizeof kName);
            size_t w = 0;
            if (autosel) c.WriteAutoBuffer(0, name.data(), name.size(), &w); else c.WriteOutBuffer(0, name.data(), name.size(), &w);
            c.Out<u32>(audio::kSampleRate);
            c.Out<u32>(o->channels);
            c.Out<u32>(kPcmInt16);
            c.Out<u32>(kStopped);
            c.out_objects.push_back(MakeAudioOutSession(o));
            return kReplied;
        };
    };
    s->On(1, open(false));
    s->On(3, open(true));
    return s;
}

} // namespace nexus::horizon
