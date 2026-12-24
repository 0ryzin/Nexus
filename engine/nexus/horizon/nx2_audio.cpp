// SPDX-License-Identifier: GPL-3.0-or-later
// The Switch 2's audio services. Original NEXUS code; the commands and layouts are facts from Lichii's source
// (service/audio/nx2_*) and its log of a game.
//
//   aud:u      hands out the managers of the first console's services: 0 audin:u, 1 audout:u, 2 audren:u
//   auddmg:u   the devices: one to play on, one to record from
//   audsmx:u   streams in the program's own memory: a ring of frames with a word that says how far it was read (+0x44) and one
//              how far it was written (+0x1004); the frames begin at +0x1040. The one side is the program's, the other ours.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

#include "audio/core.h"
#include "horizon/services.h"
#include "horizon/table_service.h"
#include "kernel/kernel.h"
#include "memory/address_space.h"

namespace nexus::horizon {
namespace {
using EventPtr = std::shared_ptr<kernel::ReadableEvent>;
constexpr kernel::Result AudioError(u32 n) { return {153, n}; }
constexpr kernel::Result kNotFound = AudioError(1), kFailed = AudioError(2), kTooSmall = AudioError(4), kBadAddress = AudioError(42), kNotSupported = AudioError(513), kBadArgument = AudioError(900);
constexpr size_t kNameBytes = 0x100;
constexpr u32 kPcm16 = 2, kPcmFloat = 5;
HandlerStatus Say(CmifContext& c, kernel::Result r) { c.result = r; return kReplied; }

// A stream: what the mix takes from the program's ring (output), or silence put into it (input: NEXUS records nothing).
struct Stream final : audio::Source {
    static constexpr u64 kRead = 0x44, kWrite = 0x1004, kFrames = 0x1040;
    mutable std::mutex m;
    std::shared_ptr<mem::AddressSpace> memory;
    kernel::Kernel* kernel = nullptr;
    EventPtr state = std::make_shared<kernel::ReadableEvent>(), data = std::make_shared<kernel::ReadableEvent>();
    u64 address = 0, size = 0;
    bool input = false, open = false, engaged = false;
    u32 type = kPcm16, channels = 2, slots = 0, threshold = 0;
    bool tells = false; // `data` is signalled when `threshold` frames can be read (input) or written (output)
    float gain = 1.0f;

    u32 FrameBytes() const { return channels * (type == kPcm16 ? 2 : 4); }
    bool Word(u64 at, u32& v) const { return memory->Read(address + at, &v, 4, Access::Read) == MemFault::None; }
    bool Places(u32& read, u32& write) const { return Word(kRead, read) && Word(kWrite, write) && read < slots && write < slots; }
    static bool Formats(u32 type, u32 channels, u32 rate, bool input) {
        return (type == kPcm16 || type == kPcmFloat) && rate == audio::kSampleRate && (input ? channels == 1 || channels == 2 : channels == 2 || channels == 6);
    }
    void Tell(u32 read, u32 write) {
        const u32 filled = (write + slots - read) % slots;
        if (tells && (input ? filled : slots - 1 - filled) >= threshold) kernel->SignalEvent(*data);
    }
    void Mix(i32* acc, u32 frames) override {
        std::lock_guard<std::mutex> g(m);
        u32 read = 0, write = 0;
        if (!open || !engaged || !Places(read, write)) return;
        const u32 filled = (write + slots - read) % slots, n = std::min(frames, input ? slots - 1 - filled : filled), bytes = FrameBytes();
        std::vector<u8> frame(u64{n} * bytes);
        for (u32 done = 0; done < n;) { // (in one or two pieces)
            const u32 at = ((input ? write : read) + done) % slots, piece = std::min(n - done, slots - at);
            if (input) memory->Write(address + kFrames + u64{at} * bytes, frame.data() + u64{done} * bytes, u64{piece} * bytes);
            else memory->Read(address + kFrames + u64{at} * bytes, frame.data() + u64{done} * bytes, u64{piece} * bytes, Access::Read);
            done += piece;
        }
        if (!input) {
            const auto sample = [&](u32 f, u32 ch) { // on the scale of 16 bits
                if (type == kPcm16) { i16 v; std::memcpy(&v, &frame[u64{f} * bytes + ch * 2], 2); return static_cast<float>(v); }
                float v;
                std::memcpy(&v, &frame[u64{f} * bytes + ch * 4], 4);
                return std::isfinite(v) ? std::clamp(v, -8.0f, 8.0f) * 32768.0f : 0.0f;
            };
            for (u32 f = 0; f < n; ++f)
                for (u32 side = 0; side < 2; ++side) {
                    float v = sample(f, side);
                    if (channels == 6) v += 0.707f * sample(f, 2) + 0.251f * sample(f, 3) + 0.707f * sample(f, 4 + side); // (as audout)
                    acc[f * 2 + side] += static_cast<i32>(v * gain);
                }
        }
        u32& moved = input ? write : read;
        moved = (moved + n) % slots;
        memory->Write(address + (input ? kWrite : kRead), &moved, 4);
        Tell(read, write);
    }
};
struct Streams { std::mutex m; std::map<u32, std::weak_ptr<Stream>> of; u32 next = 1; };
using StreamsPtr = std::shared_ptr<Streams>;

kernel::Result Engage(const StreamsPtr& s, u32 id, bool on) {
    std::shared_ptr<Stream> x;
    { std::lock_guard<std::mutex> g(s->m); if (const auto i = s->of.find(id); i != s->of.end()) x = i->second.lock(); }
    if (!x) return kNotFound;
    std::lock_guard<std::mutex> g(x->m);
    if (!x->open) return kFailed;
    if (x->engaged != on) { x->engaged = on; x->kernel->SignalEvent(*x->state); }
    return kernel::result::Success;
}

std::shared_ptr<kernel::ServiceObject> MakeStream(StreamsPtr all, std::shared_ptr<Stream> x, u32 id) {
    auto s = std::make_shared<TableService>("audsmx:u stream");
    s->On(0, [x](CmifContext& c) { // {sample type, channels, rate, frames, prefill, flags}
        u32 a[6] = {};
        for (u32 k = 0; k < 6; ++k) c.In(4 * k, a[k]);
        std::lock_guard<std::mutex> g(x->m);
        if (x->open) return Say(c, kFailed);
        if (!Stream::Formats(a[0], a[1], a[2], x->input) || a[4] || a[5]) return Say(c, kNotSupported);
        if (!a[3] || a[3] >= 0x7FFFFFFF) return Say(c, kBadArgument);
        x->type = a[0]; x->channels = a[1]; x->slots = a[3] + 1;
        u32 read = 0, write = 0;
        if (Stream::kFrames + u64{x->slots} * x->FrameBytes() > x->size) return Say(c, kTooSmall);
        if (!x->Places(read, write)) return Say(c, kBadAddress);
        x->open = true;
        x->engaged = false;
        x->gain = 1.0f;
        x->kernel->SignalEvent(*x->state);
        return kReplied;
    });
    s->On(1, [x](CmifContext&) { std::lock_guard<std::mutex> g(x->m); x->open = x->engaged = x->tells = false; x->kernel->SignalEvent(*x->state); return kReplied; });
    s->On(2, [x](CmifContext& c) { std::lock_guard<std::mutex> g(x->m); c.Out<u32>(!x->open ? 0 : x->engaged ? 2 : 1); return kReplied; });
    s->On(3, [x](CmifContext& c) { std::lock_guard<std::mutex> g(x->m); c.Out<float>(x->gain); return kReplied; });
    s->On(4, [x](CmifContext& c) { // {gain, .., s64 how long the change takes}
        float v = 0;
        if (!c.In(0, v) || !(v >= 0 && v <= 128)) return Say(c, kBadArgument);
        std::lock_guard<std::mutex> g(x->m);
        x->gain = v;
        return kReplied;
    });
    s->On(5, GivesEvent(x->state)).On(6, Ack());
    s->On(7, [x](CmifContext& c) { // {mode: 0 never, 2 from so many frames on, frames}
        u32 mode = 0, frames = 0;
        c.In(0, mode); c.In(4, frames);
        std::lock_guard<std::mutex> g(x->m);
        if (mode != 0 && mode != 2) return Say(c, kNotSupported);
        u32 read = 0, write = 0;
        if (!x->open || frames >= x->slots) return Say(c, kBadArgument);
        if (!x->Places(read, write)) return Say(c, kBadAddress);
        x->tells = mode == 2;
        x->threshold = frames;
        x->Tell(read, write);
        c.out_copy.push_back(x->data);
        return kReplied;
    });
    s->On(8, [x](CmifContext&) { std::lock_guard<std::mutex> g(x->m); x->tells = false; return kReplied; });
    s->On(11, [x](CmifContext& c) { // so many frames (0: all) are thrown away
        u32 frames = 0, read = 0, write = 0;
        c.In(0, frames);
        std::lock_guard<std::mutex> g(x->m);
        if (!x->open || !x->Places(read, write)) return Say(c, kFailed);
        const u32 filled = (write + x->slots - read) % x->slots, n = frames ? std::min(frames, filled) : filled;
        read = (read + n) % x->slots;
        x->memory->Write(x->address + Stream::kRead, &read, 4);
        x->Tell(read, write);
        c.Out<u32>(n);
        return kReplied;
    });
    s->On(12, Ack()); // its name
    struct Listed { StreamsPtr all; u32 id; ~Listed() { std::lock_guard<std::mutex> g(all->m); all->of.erase(id); } };
    auto listed = std::make_shared<Listed>(all, id);
    s->On(0xFFFFFFFF, [listed](CmifContext&) { return kReplied; }); // (holds on to the entry in the list as long as the session lives)
    return s;
}

std::shared_ptr<kernel::ServiceObject> MakeMixer(std::shared_ptr<HostConfig> cfg, StreamsPtr all) {
    auto s = std::make_shared<TableService>("audsmx:u session");
    s->On(1, [cfg, all](CmifContext& c) { // {direction: 1 play, 2 record, flags, u64 applet's number, u64 address, u64 size} -> number, stream
        u32 way = 0, flags = 0;
        u64 address = 0, size = 0;
        if (!c.In(0, way) || !c.In(4, flags) || !c.In(16, address) || !c.In(24, size)) return c.Gap("a stream without its memory");
        if (way != 1 && way != 2) return Say(c, kBadArgument);
        if (!address || ((address | size) & 0xFFF) || size < 0x2000) return Say(c, kBadAddress);
        if (!cfg->audio) return c.Gap("audsmx: no audio core (the host configuration has none)");
        auto x = std::make_shared<Stream>();
        x->memory = c.client.memory;
        x->kernel = &c.kernel;
        x->address = address;
        x->size = size;
        x->input = way == 2;
        u32 id;
        { std::lock_guard<std::mutex> g(all->m); id = all->next++; all->of[id] = x; }
        cfg->audio->Add(x);
        cfg->audio->Start(c.kernel);
        c.Out<u32>(id);
        c.out_objects.push_back(MakeStream(all, x, id));
        return kReplied;
    });
    const auto several = [all](bool on) {
        return [all, on](CmifContext& c) {
            std::vector<u8> b;
            c.ReadAutoBuffer(0, b);
            for (size_t k = 0; k + 4 <= b.size(); k += 4) {
                u32 id;
                std::memcpy(&id, &b[k], 4);
                if (const auto r = Engage(all, id, on); r != kernel::result::Success) return Say(c, r);
            }
            return kReplied;
        };
    };
    s->On(2, several(true)).On(3, several(false));
    return s;
}

std::shared_ptr<kernel::ServiceObject> MakeDevices(StreamsPtr all) {
    auto s = std::make_shared<TableService>("auddmg:u devices");
    // (the first word: 1 to play on, 2 to record from)
    const auto name = [](u32 way) { std::vector<u8> n(kNameBytes, 0); const char* t = way == 2 ? "AudioVirtualInput0" : "AudioVirtualOutput0"; std::memcpy(n.data(), t, std::strlen(t)); return n; };
    const auto put = [](CmifContext& c, const std::vector<u8>& b) { size_t w = 0; return c.AutoBufferSize(0, true) >= b.size() ? c.WriteAutoBuffer(0, b.data(), b.size(), &w) : !c.request.b.empty() && c.request.b[0].size >= b.size() && c.WriteOutBuffer(0, b.data(), b.size(), &w); };
    s->On(0, [name, put](CmifContext& c) { u32 way = 0; c.In(0, way); c.Out<u32>(put(c, name(way)) ? 1 : 0); return kReplied; });
    s->On(100, [name, put](CmifContext& c) { u32 way = 0; c.In(0, way); return put(c, name(way)) ? kReplied : c.Gap("no room for a device's name"); });
    s->On(300, [](CmifContext& c) { // {sample type, channels, rate, way}
        u32 a[4] = {};
        for (u32 k = 0; k < 4; ++k) c.In(4 * k, a[k]);
        return Say(c, (a[3] == 1 || a[3] == 2) && Stream::Formats(a[0], a[1], a[2], a[3] == 2) ? kernel::result::Success : kNotSupported);
    });
    s->On(401, [name, put](CmifContext& c) { // what a device is: names, channels, rate, delay in ns, its number
        u32 way = 0;
        c.In(0, way);
        std::vector<u8> asked, b(0x228, 0);
        c.ReadAutoBuffer(0, asked);
        const std::vector<u8> own = name(way);
        std::memcpy(b.data(), asked.empty() || !asked[0] ? own.data() : asked.data(), asked.empty() || !asked[0] ? kNameBytes : std::min(asked.size(), kNameBytes - 1));
        const auto set = [&b](size_t at, u64 v, size_t n) { std::memcpy(&b[at], &v, n); };
        set(0x100, 3, 4); set(0x104, 2, 4); set(0x108, 2, 4); set(0x10C, audio::kSampleRate, 4);
        const char* real = way == 2 ? "AudioBuiltInMicrophone" : "AudioTvOutput";
        std::memcpy(&b[0x110], real, std::strlen(real));
        set(0x218, 10'000'000, 8);
        set(0x220, way == 2 ? 2 : 1, 4);
        return put(c, b) ? kReplied : c.Gap("no room for what a device is");
    });
    s->On(500, GivesEvent(std::make_shared<kernel::ReadableEvent>())); // when a device changes: never here
    s->On(700, [all](CmifContext& c) { u32 id = 0; c.In(0, id); return Say(c, Engage(all, id, true)); });
    s->On(800, [all](CmifContext& c) { u32 id = 0; c.In(0, id); return Say(c, Engage(all, id, false)); });
    return s;
}
} // namespace

void RegisterSwitch2Audio(kernel::Kernel& k, std::shared_ptr<HostConfig> cfg, std::function<std::shared_ptr<kernel::ServiceObject>(const char*)> manager) {
    k.RegisterService("aud:u", [manager] {
        auto s = std::make_shared<TableService>("aud:u");
        s->On(0, Opens([manager] { return manager("audin:u"); })).On(1, Opens([manager] { return manager("audout:u"); })).On(2, Opens([manager] { return manager("audren:u"); }));
        return s;
    });
    auto all = std::make_shared<Streams>();
    k.RegisterService("auddmg:u", [all] { auto s = std::make_shared<TableService>("auddmg:u"); s->On(0, Opens([all] { return MakeDevices(all); })); return s; });
    k.RegisterService("audsmx:u", [cfg, all] { auto s = std::make_shared<TableService>("audsmx:u"); s->On(0, Opens([cfg, all] { return MakeMixer(cfg, all); })); return s; });
}
} // namespace nexus::horizon
