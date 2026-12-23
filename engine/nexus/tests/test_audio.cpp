// SPDX-License-Identifier: GPL-3.0-or-later
// The audio sink and core (audio/sink.h, audio/core.h): the ring (frames kept in order, overflow
// dropped and counted), a device thread (every frame reaches the device, underruns filled with
// silence and counted, a clean shutdown), the mix of several sources with clamping, and the
// choice of host back end (on a machine without a sound server: a silent sink and the reason).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>

#include "audio/core.h"
#include "audio/sink.h"

using namespace nexus;
using namespace nexus::audio;

static int checks, failures;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL " __VA_ARGS__); std::printf("\n"); } } while (0)

namespace {
// A sink with a device thread that records what the "device" received.
class RecordingSink final : public Sink {
public:
    RecordingSink() : Sink("recording", 4800, 480) {}
    ~RecordingSink() override { Close(); }
    bool Start(std::string& why) { return StartThread(why); }
    std::vector<i16> got;
    std::mutex m;

protected:
    bool DeviceWrite(const i16* f, u32 count) override {
        std::lock_guard<std::mutex> g(m);
        got.insert(got.end(), f, f + u64{count} * kChannels);
        return true;
    }
};

struct Tone final : Source {
    i16 l, r;
    Tone(i16 a, i16 b) : l(a), r(b) {}
    void Mix(i32* acc, u32 frames) override { for (u32 i = 0; i < frames; ++i) { acc[2 * i] += l; acc[2 * i + 1] += r; } }
};
} // namespace

int main() {
    { // the capture sink: frames kept in order; past its capacity (4 s) the rest is dropped and counted
        CaptureSink s;
        std::vector<i16> f(2 * 1000);
        for (int i = 0; i < 1000; ++i) { f[2 * i] = static_cast<i16>(i); f[2 * i + 1] = static_cast<i16>(-i); }
        CHECK(s.Write(f.data(), 1000) == 1000 && s.Queued() == 1000, "capture: 1000 frames queued");
        std::vector<i16> out;
        s.Take(out);
        CHECK(out == f && s.Queued() == 0, "capture: the same frames back, in order");
        std::vector<i16> big(2 * 48000 * 5, 1);
        CHECK(s.Write(big.data(), 48000 * 5) == 48000 * 4 && s.dropped() == 48000, "capture: 5 s into a 4 s ring keeps 4 s, drops 1 s (%llu)", (unsigned long long)s.dropped());
    }
    { // a device thread: everything written reaches the device; waiting longer gives silent periods (underruns)
        RecordingSink s;
        std::string why;
        CHECK(s.Start(why), "device thread starts: %s", why.c_str());
        std::vector<i16> f(2 * 960);
        for (int i = 0; i < 960; ++i) { f[2 * i] = static_cast<i16>(i + 1); f[2 * i + 1] = static_cast<i16>(-(i + 1)); }
        s.Write(f.data(), 960);
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        s.Close();
        std::lock_guard<std::mutex> g(s.m);
        CHECK(s.got.size() >= f.size() && std::equal(f.begin(), f.end(), s.got.begin()), "device thread: the 960 frames first and unchanged (%zu samples)", s.got.size());
        bool silent = true;
        for (size_t i = f.size(); i < s.got.size(); ++i) silent &= s.got[i] == 0;
        CHECK(s.written() == 960 && s.underruns() >= 1 && silent, "device thread: after the frames, silent periods counted as underruns (%llu)", (unsigned long long)s.underruns());
    }
    { // the core: two sources add up; past 16 bits the samples are clamped and counted
        auto sink = std::make_unique<CaptureSink>();
        CaptureSink* cs = sink.get();
        AudioCore core(std::move(sink));
        auto a = std::make_shared<Tone>(1000, -2000), b = std::make_shared<Tone>(500, -500);
        core.Add(a);
        core.Add(b);
        core.Tick(240);
        std::vector<i16> out;
        cs->Take(out);
        CHECK(out.size() == 480 && out[0] == 1500 && out[1] == -2500 && out[478] == 1500, "core: two sources mixed (%d %d)", out.empty() ? 0 : out[0], out.size() > 1 ? out[1] : 0);
        auto loud = std::make_shared<Tone>(32000, -32000);
        core.Add(loud);
        core.Tick(10);
        out.clear();
        cs->Take(out);
        CHECK(out.size() == 20 && out[0] == 32767 && out[1] == -32768 && core.clipped() == 20, "core: clamped to 16 bits and counted (%llu)", (unsigned long long)core.clipped());
        core.set_gain(2); // above the game's own level: rounded off, never cut
        core.Tick(1);
        out.clear();
        cs->Take(out);
        CHECK(out.size() == 2 && out[0] > 31000 && out[0] < 32767 && out[1] < -31000, "core: the limiter (%d)", out.empty() ? 0 : out[0]);
        core.set_gain(1);
        core.set_mono(true);
        core.Tick(1);
        out.clear();
        cs->Take(out);
        CHECK(out.size() == 2 && out[0] == out[1] && out[0] == -500, "core: mono (%d)", out.empty() ? 0 : out[0]);
        core.set_mono(false);
        loud.reset(); // a source that goes away is dropped from the mix
        core.Tick(1);
        out.clear();
        cs->Take(out);
        CHECK(out.size() == 2 && out[0] == 1500, "core: a released source is no longer mixed");
        core.Remove(a.get());
        core.Tick(1);
        out.clear();
        cs->Take(out);
        CHECK(out.size() == 2 && out[0] == 500 && core.frames_mixed() == 254, "core: a removed source is no longer mixed");
    }
    { // an output that comes back: none at first, then a device, which goes away, then another
        struct Fragile final : Sink { // plays until it is told to break
            explicit Fragile(std::shared_ptr<std::atomic<bool>> b, std::shared_ptr<std::atomic<u64>> n) : Sink("fragile", 4800, 48), broken(std::move(b)), frames(std::move(n)) {}
            ~Fragile() override { Close(); }
            bool Start(std::string& why) { return StartThread(why); }
            bool DeviceWrite(const i16* f, u32 count) override { for (u32 i = 0; i < count; ++i) *frames += f[2 * i] != 0; return !*broken; }
            std::shared_ptr<std::atomic<bool>> broken;
            std::shared_ptr<std::atomic<u64>> frames;
        };
        auto broken = std::make_shared<std::atomic<bool>>(false);
        auto played = std::make_shared<std::atomic<u64>>(0);
        std::atomic<int> tries{0};
        std::atomic<bool> device{false};
        HostSink h([&](std::string& why) -> std::unique_ptr<Sink> {
            ++tries;
            if (!device) { why = "no device"; return nullptr; }
            auto s = std::make_unique<Fragile>(broken, played);
            return s->Start(why) ? std::move(s) : nullptr;
        }, 5);
        auto until = [&](auto done) { for (int i = 0; i < 2000 && !done(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1)); return done(); };
        std::vector<i16> f(2 * 480, 5);
        CHECK(h.Write(f.data(), 480) == 0 && h.dropped() == 480 && h.Using().empty() && h.Why() == "no device", "no device: silent, and why (%s)", h.Why().c_str());
        CHECK(until([&] { return tries >= 3; }), "it is tried again");
        device = true;
        CHECK(until([&] { return h.Using() == "fragile"; }) && h.reopened() == 1, "a device that appears is used");
        CHECK(h.Write(f.data(), 480) == 480 && until([&] { return *played == 480; }), "and plays (%llu)", (unsigned long long)played->load());
        device = false;
        *broken = true;
        CHECK(until([&] { return h.Using().empty(); }), "a device that goes away is noticed");
        *broken = false;
        CHECK(until([&] { return h.Why() == "no device"; }), "with nothing to replace it: why");
        device = true;
        CHECK(until([&] { return h.Using() == "fragile"; }) && h.reopened() == 2 && h.written() == 480, "the next one is used, the counts go on (%llu)", (unsigned long long)h.written());
        CHECK(h.Write(f.data(), 480) == 480 && until([&] { return *played == 960; }), "and plays too");
    }
    { // the host's default sink: here (no sound server in CI) a silent sink with the reason; never a crash
        std::string why;
        auto s = OpenDefaultSink(why);
        CHECK(s != nullptr, "a default sink always exists");
        std::printf("default sink: %s%s%s\n", static_cast<HostSink*>(s.get())->Using().c_str(), why.empty() ? "" : " - ", why.c_str());
        std::vector<i16> f(2 * 480, 0);
        s->Write(f.data(), 480);
        s->Close();
#ifndef _WIN32
        setenv("NEXUS_AUDIO", "none", 1);
        auto n = OpenDefaultSink(why);
        CHECK(n && std::string(n->Name()) == "none", "NEXUS_AUDIO=none: the silent sink");
        unsetenv("NEXUS_AUDIO");
#endif
    }
    std::printf("audio: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
