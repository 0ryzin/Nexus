// SPDX-License-Identifier: GPL-3.0-or-later
// audren:u, the audio renderer service: IAudioRendererManager (work buffer size, open a renderer, the
// audio device interface), IAudioRenderer (update, start, stop, the frame event) and IAudioDevice (the
// output devices, their volumes, the active one). Command numbers and argument layouts as libnx's client
// sends them (services/audren.c, auddev.c; ISC licence, read, not copied) and switchbrew's list of the
// commands libnx does not use. The rendering is audio/renderer.h; each opened renderer is a source of
// the audio core, which makes one frame every 5 ms of guest time. Original NEXUS code.
#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
#include <mutex>

#include "audio/core.h"
#include "audio/renderer.h"
#include "horizon/services.h"
#include "horizon/table_service.h"
#include "kernel/kernel.h"
#include "memory/address_space.h"

namespace nexus::horizon {

namespace audio = nexus::audio;

namespace {
constexpr size_t kNameBytes = 0x100;
// The console's output devices. NEXUS plays all of them on the host's output; which one is "active"
// follows the configured console state.
constexpr const char* kDevices[] = {"AudioStereoJackOutput", "AudioBuiltInSpeakerOutput", "AudioTvOutput", "AudioUsbDeviceOutput"};
constexpr size_t kDeviceCount = std::size(kDevices);

struct Devices {
    std::mutex m;
    std::array<float, kDeviceCount> volume{1, 1, 1, 1};
    std::shared_ptr<std::atomic<float>> active_volume = std::make_shared<std::atomic<float>>(1.0f);
    std::shared_ptr<HostConfig> cfg;
    bool auto_tune = false;
    size_t Active() const { return cfg->docked ? 2 : 1; }
    void Apply() { active_volume->store(volume[Active()], std::memory_order_relaxed); }
};

struct Renderer {
    std::shared_ptr<audio::AudioRenderer> r;
    std::shared_ptr<kernel::ReadableEvent> event = std::make_shared<kernel::ReadableEvent>();
    std::vector<kernel::ObjectPtr> held; // the work buffer's transfer memory stays the service's while the renderer is open
    std::atomic<u32> time_limit{100};
    std::atomic<float> voice_drop{1.0f};
};

std::shared_ptr<kernel::ServiceObject> MakeRendererSession(std::shared_ptr<Renderer> o) {
    auto s = std::make_shared<TableService>("IAudioRenderer");
    s->On(0, [o](CmifContext& c) { c.Out<u32>(o->r->params().sample_rate); return kReplied; });
    s->On(1, [o](CmifContext& c) { c.Out<u32>(o->r->params().sample_count); return kReplied; });
    s->On(2, [o](CmifContext& c) { c.Out<u32>(o->r->params().mix_buffers); return kReplied; });
    s->On(3, [o](CmifContext& c) { c.Out<u32>(o->r->started() ? 0 : 1); return kReplied; }); // GetState: 0 started, 1 stopped
    auto update = [o](bool autosel) {
        return [o, autosel](CmifContext& c) {
            std::vector<u8> in;
            if (!(autosel ? c.ReadAutoBuffer(0, in) : c.ReadInBuffer(0, in, true))) return c.Gap("RequestUpdateAudioRenderer without its parameters");
            auto size = [&](unsigned i) -> u64 { return autosel ? c.AutoBufferSize(i, true) : i < c.request.b.size() ? c.request.b[i].size : 0; };
            const u64 out_size = size(0), perf_size = size(1);
            if (out_size > 0x1000000 || perf_size > 0x1000000) return c.Gap("RequestUpdateAudioRenderer with an answer of more than 16 MiB");
            std::vector<u8> out(out_size), perf(perf_size);
            const std::string e = o->r->Update(in, out, perf);
            if (!e.empty()) return c.Gap(e);
            size_t w = 0;
            if (!(autosel ? c.WriteAutoBuffer(0, out.data(), out.size(), &w) : c.WriteOutBuffer(0, out.data(), out.size(), &w))) return c.Gap("RequestUpdateAudioRenderer without an answer buffer");
            if (perf_size && !(autosel ? c.WriteAutoBuffer(1, perf.data(), perf.size(), &w) : c.WriteOutBuffer(1, perf.data(), perf.size(), &w))) return c.Gap("RequestUpdateAudioRenderer: the performance buffer cannot be written");
            return kReplied;
        };
    };
    s->On(4, update(false));
    s->On(10, update(true));
    s->On(5, [o](CmifContext&) { o->r->Start(); return kReplied; });
    s->On(6, [o](CmifContext&) { o->r->Stop(); return kReplied; });
    s->On(7, GivesEvent(o->event)); // QuerySystemEvent: signalled after each frame
    s->On(8, [o](CmifContext& c) { u32 v = 0; if (!c.In(0, v)) return c.Gap("SetAudioRendererRenderingTimeLimit without its value"); o->time_limit = v; return kReplied; });
    s->On(9, [o](CmifContext& c) { c.Out<u32>(o->time_limit); return kReplied; });
    s->On(12, [o](CmifContext& c) { float v = 0; if (!c.In(0, v)) return c.Gap("SetVoiceDropParameter without its value"); o->voice_drop = v; return kReplied; }); // (NEXUS never drops voices)
    s->On(13, [o](CmifContext& c) { c.Out<float>(o->voice_drop); return kReplied; });
    return s;
}

std::shared_ptr<kernel::ServiceObject> MakeAudioDevice(std::shared_ptr<Devices> d, u32 revision) {
    auto s = std::make_shared<TableService>("IAudioDevice");
    const size_t shown = revision >= 4 ? kDeviceCount : kDeviceCount - 1; // the USB output came with revision 4
    auto put_names = [](CmifContext& c, bool autosel, const std::vector<std::string>& names, u32& written) {
        const u64 room = (autosel ? c.AutoBufferSize(0, true) : c.request.b.empty() ? 0 : c.request.b[0].size) / kNameBytes;
        written = static_cast<u32>(std::min<u64>(room, names.size()));
        std::vector<u8> b(written * kNameBytes, 0);
        for (u32 i = 0; i < written; ++i) std::memcpy(b.data() + i * kNameBytes, names[i].data(), names[i].size());
        size_t w = 0;
        return b.empty() || (autosel ? c.WriteAutoBuffer(0, b.data(), b.size(), &w) : c.WriteOutBuffer(0, b.data(), b.size(), &w));
    };
    auto device = [shown](CmifContext& c, bool autosel, size_t& index, std::string& name) {
        std::vector<u8> b;
        if (!(autosel ? c.ReadAutoBuffer(0, b) : c.ReadInBuffer(0, b, true))) return false;
        name.assign(b.begin(), std::find(b.begin(), b.end(), u8{0}));
        for (index = 0; index < shown; ++index) if (name == kDevices[index]) return true;
        return false;
    };
    auto list = [put_names, shown](bool autosel) {
        return [=](CmifContext& c) {
            u32 n = 0;
            if (!put_names(c, autosel, std::vector<std::string>(kDevices, kDevices + shown), n)) return c.Gap("ListAudioDeviceName: the buffer cannot be written");
            c.Out<u32>(n);
            return kReplied;
        };
    };
    auto set = [d, device](bool autosel) {
        return [=](CmifContext& c) {
            size_t i = 0;
            std::string name;
            float v = 0;
            if (!c.In(0, v)) return c.Gap("SetAudioDeviceOutputVolume without its volume");
            if (!device(c, autosel, i, name)) return kReplied; // a name that is no device: nothing to set
            std::lock_guard<std::mutex> l(d->m);
            d->volume[i] = std::clamp(v, 0.0f, 1.0f);
            d->Apply();
            return kReplied;
        };
    };
    auto get = [d, device](bool autosel) {
        return [=](CmifContext& c) {
            size_t i = 0;
            std::string name;
            // a name that is no device is at full volume (Ocarina of Time asks for the empty name; Lichii: audio_device.cpp)
            if (!device(c, autosel, i, name)) { c.Out<float>(1.0f); return kReplied; }
            std::lock_guard<std::mutex> l(d->m);
            c.Out<float>(d->volume[i]);
            return kReplied;
        };
    };
    auto active = [d, put_names](bool autosel) {
        return [=](CmifContext& c) {
            u32 n = 0;
            if (!put_names(c, autosel, {kDevices[d->Active()]}, n) || !n) return c.Gap("GetActiveAudioDeviceName without room for the name");
            return kReplied;
        };
    };
    s->On(0, list(false)).On(6, list(true));
    s->On(1, set(false)).On(7, set(true));
    s->On(2, get(false)).On(8, get(true));
    s->On(3, active(false)).On(10, active(true));
    // the output and input devices of a running program do not change in NEXUS, so these stay unsignalled
    s->On(4, GivesEvent(std::make_shared<kernel::ReadableEvent>()));  // QueryAudioDeviceSystemEvent
    s->On(5, Returns<u32>(audio::kChannels));                        // GetActiveChannelCount
    s->On(13, active(false)).On(14, list(false));                    // the output devices alone: all of these are
    for (u32 cmd : {15u, 17u}) s->On(cmd, GivesEvent(std::make_shared<kernel::ReadableEvent>())); // Acquire(Input,Output)DeviceNotification
    s->On(16, Ack()).On(18, Ack());
    s->On(19, [d](CmifContext& c) { u8 on = 0; c.In(0, on); d->auto_tune = on != 0; return kReplied; }); // SetAudioDeviceOutputVolumeAutoTuneEnabled
    s->On(20, [d](CmifContext& c) { c.Out<u8>(d->auto_tune); return kReplied; });
    s->On(21, Returns<u8>(1)); // IsActiveOutputDeviceEstimatedLowLatency
    s->On(11, GivesEvent(std::make_shared<kernel::ReadableEvent>())); // QueryAudioDeviceInputEvent
    s->On(12, GivesEvent(std::make_shared<kernel::ReadableEvent>())); // QueryAudioDeviceOutputEvent
    return s;
}
} // namespace

std::shared_ptr<kernel::ServiceObject> MakeAudren(std::shared_ptr<HostConfig> cfg) {
    auto s = std::make_shared<TableService>("audren:u");
    auto devices = std::make_shared<Devices>();
    devices->cfg = cfg;
    s->On(0, [cfg, devices](CmifContext& c) { // OpenAudioRenderer: parameters, work buffer size, applet resource user id; transfer memory, process
        audio::RendererParams p;
        u64 size = 0;
        if (!c.In(0, p) || !c.In(0x38, size)) return c.Gap("OpenAudioRenderer without its parameters");
        std::string e = audio::CheckParams(p);
        if (!e.empty()) return c.Gap(e);
        if (size < audio::WorkBufferSize(p)) return c.Gap("OpenAudioRenderer with a work buffer smaller than GetWorkBufferSize said");
        if (!cfg->audio) return c.Gap("audren: no audio core (the host configuration has none)");
        auto o = std::make_shared<Renderer>();
        o->r = std::make_shared<audio::AudioRenderer>(p, c.client.memory);
        o->held = c.in_copy;
        o->held.erase(std::remove_if(o->held.begin(), o->held.end(), [](const kernel::ObjectPtr& h) { return !h || h->type() != kernel::ObjectType::TransferMemory; }), o->held.end());
        devices->Apply();
        o->r->device_volume = devices->active_volume;
        o->r->on_frame = [k = &c.kernel, ev = o->event] { k->SignalEvent(*ev); };
        cfg->audio->Add(o->r);
        cfg->audio->Start(c.kernel);
        c.out_objects.push_back(MakeRendererSession(o));
        return kReplied;
    });
    s->On(1, [](CmifContext& c) { // GetWorkBufferSize
        audio::RendererParams p;
        if (!c.In(0, p)) return c.Gap("GetWorkBufferSize without its parameters");
        const std::string e = audio::CheckParams(p);
        if (!e.empty()) return c.Gap(e);
        c.Out<u64>(audio::WorkBufferSize(p));
        return kReplied;
    });
    s->On(2, [devices](CmifContext& c) { c.out_objects.push_back(MakeAudioDevice(devices, 1)); return kReplied; }); // GetAudioDeviceService
    s->On(4, [devices](CmifContext& c) { // GetAudioDeviceServiceWithRevisionInfo
        audio::RendererParams p;
        c.In(0, p.revision);
        c.out_objects.push_back(MakeAudioDevice(devices, p.Revision()));
        return kReplied;
    });
    return s;
}

} // namespace nexus::horizon
