// SPDX-License-Identifier: GPL-3.0-or-later
// The sink's ring buffer and device thread (see sink.h), the capture sink and the choice of back
// end. Original NEXUS code.
#include "audio/sink.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>

namespace nexus::audio {

Sink::Sink(std::string name, u32 ring_frames, u32 period)
    : name_(std::move(name)), ring_(u64{ring_frames} * kChannels), cap_(ring_frames), period_(period) {}

Sink::~Sink() { Close(); }

bool Sink::StartThread(std::string& why) {
    std::promise<std::string> init;
    auto result = init.get_future();
    thread_ = std::thread([this, &init] {
        std::string w;
        const bool ok = ThreadInit(w);
        init.set_value(ok ? std::string() : (w.empty() ? "the audio device thread failed to start" : w));
        if (ok) Run();
        ThreadExit();
    });
    why = result.get();
    if (!why.empty()) { thread_.join(); return false; }
    return true;
}

void Sink::Close() {
    if (thread_.joinable()) {
        stop_ = true;
        cv_.notify_all();
        thread_.join();
    }
    DeviceClose();
}

u32 Sink::Write(const i16* frames, u32 count) {
    u32 take;
    {
        std::lock_guard<std::mutex> g(m_);
        const u64 room = cap_ - (head_ - tail_);
        take = static_cast<u32>(std::min<u64>(count, room));
        for (u32 i = 0; i < take; ++i) {
            const u64 at = ((head_ + i) % cap_) * kChannels;
            ring_[at] = frames[i * kChannels];
            ring_[at + 1] = frames[i * kChannels + 1];
        }
        head_ += take;
    }
    dropped_ += count - take;
    if (take) cv_.notify_all();
    return take;
}

u32 Sink::Queued() const {
    std::lock_guard<std::mutex> g(m_);
    return static_cast<u32>(head_ - tail_);
}

u32 Sink::Pull(i16* out, u32 count) {
    std::lock_guard<std::mutex> g(m_);
    const u32 n = static_cast<u32>(std::min<u64>(count, head_ - tail_));
    for (u32 i = 0; i < n; ++i) {
        const u64 at = ((tail_ + i) % cap_) * kChannels;
        out[i * kChannels] = ring_[at];
        out[i * kChannels + 1] = ring_[at + 1];
    }
    tail_ += n;
    return n;
}

void Sink::Run() {
    std::vector<i16> buf(u64{period_} * kChannels);
    bool started = false; // no underruns are counted before the first frames arrive
    while (!stop_) {
        u32 n;
        {
            std::unique_lock<std::mutex> l(m_);
            // wait up to one period for a full period of frames
            cv_.wait_for(l, std::chrono::microseconds(u64{period_} * 1000000 / kSampleRate), [&] { return stop_ || head_ - tail_ >= period_; });
            if (stop_) break;
            n = static_cast<u32>(std::min<u64>(period_, head_ - tail_));
            for (u32 i = 0; i < n; ++i) {
                const u64 at = ((tail_ + i) % cap_) * kChannels;
                buf[i * kChannels] = ring_[at];
                buf[i * kChannels + 1] = ring_[at + 1];
            }
            tail_ += n;
        }
        if (n) started = true;
        if (!started) continue;
        if (n < period_) { // underrun: the rest of the period is silence
            std::fill(buf.begin() + u64{n} * kChannels, buf.end(), i16{0});
            ++underruns_;
        }
        if (!DeviceWrite(buf.data(), period_)) { lost_ = true; break; } // the device went away: frames are dropped from now on
        written_ += n;
    }
}

void CaptureSink::Take(std::vector<i16>& out) {
    std::vector<i16> tmp(u64{48000} * kChannels);
    for (;;) {
        const u32 n = Pull(tmp.data(), 48000);
        if (!n) break;
        if (keep_) out.insert(out.end(), tmp.begin(), tmp.begin() + u64{n} * kChannels);
    }
}

HostSink::HostSink(Opener open, u32 retry_ms) : Sink("host", 0, 0), open_(std::move(open)), retry_ms_(retry_ms) {
    now_ = open_(why_);
    watch_ = std::thread([this] { Watch(); });
}

HostSink::~HostSink() {
    { std::lock_guard<std::mutex> g(m_); stop_ = true; }
    cv_.notify_all();
    watch_.join();
    if (now_) now_->Close();
}

void HostSink::Watch() {
    std::unique_lock<std::mutex> l(m_);
    u32 wait = retry_ms_;
    while (!cv_.wait_for(l, std::chrono::milliseconds(wait), [&] { return stop_; })) {
        if (now_ && !now_->lost()) continue;
        if (now_) {
            before_[0] += now_->underruns();
            before_[1] += now_->dropped();
            before_[2] += now_->written();
            auto old = std::move(now_);
            now_ = nullptr;
            why_ = "the output device went away";
            l.unlock(); // closing and opening may take a while; Write goes on (into nothing)
            old.reset();
            l.lock();
        }
        std::string why;
        l.unlock();
        std::shared_ptr<Sink> next = open_(why);
        l.lock();
        if (next) { now_ = std::move(next); why_.clear(); ++reopened_; wait = retry_ms_; } else { why_ = why; wait = std::min(wait * 2, retry_ms_ * 8); }
    }
}

u32 HostSink::Write(const i16* frames, u32 count) {
    std::shared_ptr<Sink> s;
    { std::lock_guard<std::mutex> g(m_); s = now_; }
    if (s && !s->lost()) return s->Write(frames, count);
    silent_ += count;
    return 0;
}
u32 HostSink::Queued() const { std::lock_guard<std::mutex> g(m_); return now_ ? now_->Queued() : 0; }
u64 HostSink::Total(u64 (Sink::*count)() const, int which) const { std::lock_guard<std::mutex> g(m_); return before_[which] + (now_ ? (now_.get()->*count)() : 0); }
std::string HostSink::Using() const { std::lock_guard<std::mutex> g(m_); return now_ && !now_->lost() ? now_->Name() : ""; }
std::string HostSink::Why() const { std::lock_guard<std::mutex> g(m_); return why_; }

namespace {
// A file that takes the sound at the speed of a device (added to what it holds: a session may open it again).
class FileSink final : public Sink {
public:
    explicit FileSink(const std::string& path) : Sink("file", kSampleRate / 5, kSampleRate / 100), file_(std::fopen(path.c_str(), "ab")) {}
    ~FileSink() override { Close(); }
    bool Open(std::string& why) {
        if (!file_) { why = "the sound file cannot be made"; return false; }
        next_ = std::chrono::steady_clock::now();
        return StartThread(why);
    }

protected:
    bool DeviceWrite(const i16* f, u32 count) override {
        next_ += std::chrono::microseconds(u64{count} * 1000000 / kSampleRate);
        std::this_thread::sleep_until(next_);
        return std::fwrite(f, 2 * kChannels, count, file_) == count && std::fflush(file_) == 0;
    }
    void DeviceClose() override { if (file_) std::fclose(file_); file_ = nullptr; }

private:
    std::FILE* file_;
    std::chrono::steady_clock::time_point next_;
};

std::unique_ptr<Sink> OpenBackEnd(const std::string& want, std::string& why) {
    std::string w;
    std::unique_ptr<Sink> s;
#ifdef _WIN32
    if (want.empty() || want == "wasapi") s = OpenWasapiSink(w);
#else
    if (want.empty() || want == "pulse") s = OpenPulseSink(w);
    if (!s && (want.empty() || want == "alsa")) {
        std::string w2;
        s = OpenAlsaSink(w2);
        if (!s) w += (w.empty() ? "" : "; ") + w2;
    }
#endif
    if (!s && want.rfind("file:", 0) == 0) {
        auto f = std::make_unique<FileSink>(want.substr(5));
        if (f->Open(w)) s = std::move(f);
    }
    if (!s) why = (w.empty() ? "no audio back end named " + want : w) + " (no sound)";
    return s;
}
} // namespace

std::unique_ptr<Sink> OpenDefaultSink(std::string& why) {
    const char* e = std::getenv("NEXUS_AUDIO");
    const std::string want = e ? e : "";
    if (want == "none") { why = "NEXUS_AUDIO=none"; return std::make_unique<CaptureSink>(false); }
    auto s = std::make_unique<HostSink>([want](std::string& w) { return OpenBackEnd(want, w); }, 1000);
    why = s->Why();
    return s;
}

} // namespace nexus::audio
