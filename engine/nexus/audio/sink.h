// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS host audio output. A Sink takes 48 kHz stereo signed 16-bit frames from the audio core
// (audio/core.h) into a ring buffer, and a thread of its own hands them to the host's audio
// system. When the ring runs dry the device gets silence (an underrun, counted); when it is full,
// the frames that do not fit are dropped (an overrun, counted). Write never blocks the emulator.
// Back ends: PulseAudio's simple API (also served by PipeWire, as on the Steam Deck) or ALSA on
// Linux, both loaded at run time; WASAPI on Windows; and a capture sink for tests and for running
// without sound. Original NEXUS code.
#pragma once

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "common/types.h"

namespace nexus::audio {

constexpr u32 kSampleRate = 48000;
constexpr u32 kChannels = 2;

class Sink {
public:
    virtual ~Sink();
    // Queues frames (interleaved L, R); returns how many were taken (the rest are dropped).
    virtual u32 Write(const i16* frames, u32 count);
    virtual u32 Queued() const;                  // frames waiting in the ring
    const char* Name() const { return name_.c_str(); }
    virtual u64 underruns() const { return underruns_; } // device periods filled with silence
    virtual u64 dropped() const { return dropped_; }     // frames that did not fit
    virtual u64 written() const { return written_; }     // frames handed to the device
    bool lost() const { return lost_; }          // the device went away: nothing more is played
    void Close();                                // stops the thread and the device

protected:
    // ring_frames: the ring's capacity; period: frames per device write
    Sink(std::string name, u32 ring_frames, u32 period);
    // Starts the device thread; it calls ThreadInit first (back ends whose objects belong to the
    // thread that made them, such as COM's), and StartThread returns its result.
    bool StartThread(std::string& why);
    virtual bool ThreadInit(std::string&) { return true; }
    virtual void ThreadExit() {}
    // Back end: write one period to the device (blocking is fine: the sink's own thread).
    virtual bool DeviceWrite(const i16* frames, u32 count) = 0;
    virtual void DeviceClose() {}
    // Capture sinks have no device thread: they pull from the ring themselves.
    u32 Pull(i16* out, u32 count);

private:
    void Run();
    std::string name_;
    std::vector<i16> ring_;
    u32 cap_, period_;
    u64 head_ = 0, tail_ = 0; // frames written / read (monotonic)
    mutable std::mutex m_;
    std::condition_variable cv_;
    std::thread thread_;
    std::atomic<bool> stop_{false}, lost_{false};
    std::atomic<u64> underruns_{0}, dropped_{0}, written_{0};
};

// A sink that keeps everything written (tests; NEXUS_AUDIO=none keeps nothing).
class CaptureSink final : public Sink {
public:
    explicit CaptureSink(bool keep = true) : Sink(keep ? "capture" : "none", 48000 * 4, 0), keep_(keep) {}
    // Moves what has been written so far into `out` (appended).
    void Take(std::vector<i16>& out);

protected:
    bool DeviceWrite(const i16*, u32) override { return true; }

private:
    bool keep_;
};

// An output that comes back: it plays through a sink made by `open`; when there is none (no device yet)
// or its device goes away (unplugged headphones, a restarted sound server, another default device), it
// is silent and `open` is tried again after `retry_ms` (and then less often, up to 8 times that) on a
// thread of its own, never holding up Write.
class HostSink final : public Sink {
public:
    using Opener = std::function<std::unique_ptr<Sink>(std::string& why)>;
    HostSink(Opener open, u32 retry_ms);
    ~HostSink() override;
    u32 Write(const i16* frames, u32 count) override;
    u32 Queued() const override;
    u64 underruns() const override { return Total(&Sink::underruns, 0); }
    u64 dropped() const override { return Total(&Sink::dropped, 1) + silent_; }
    u64 written() const override { return Total(&Sink::written, 2); }
    // The sink in use ("" while there is none), why there is none, and how often it was opened again.
    std::string Using() const;
    std::string Why() const;
    u64 reopened() const { return reopened_; }

protected:
    bool DeviceWrite(const i16*, u32) override { return true; }

private:
    void Watch();
    u64 Total(u64 (Sink::*count)() const, int which) const;
    Opener open_;
    u32 retry_ms_;
    mutable std::mutex m_;
    std::condition_variable cv_;
    std::shared_ptr<Sink> now_;
    std::string why_;
    u64 before_[3] = {}; // the counts of the sinks before this one
    bool stop_ = false;
    std::atomic<u64> reopened_{0}, silent_{0};
    std::thread watch_;
};

// The host's default output, as a HostSink: NEXUS_AUDIO=pulse|alsa|wasapi|none picks one; otherwise the
// first that opens (Linux: PulseAudio, then ALSA; Windows: WASAPI). When none opens now, `why` says what
// failed, and it is tried again every second. NEXUS_AUDIO=none: a silent sink. NEXUS_AUDIO=file:<path>: what would be
// played is written to that file as it would be played (16-bit stereo, 48 kHz, no header), for tests of the whole.
std::unique_ptr<Sink> OpenDefaultSink(std::string& why);
std::unique_ptr<Sink> OpenPulseSink(std::string& why);
std::unique_ptr<Sink> OpenAlsaSink(std::string& why);
std::unique_ptr<Sink> OpenWasapiSink(std::string& why);

} // namespace nexus::audio
