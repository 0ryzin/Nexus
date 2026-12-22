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
    u32 Write(const i16* frames, u32 count);
    u32 Queued() const;                 // frames waiting in the ring
    const char* Name() const { return name_.c_str(); }
    u64 underruns() const { return underruns_; } // device periods filled with silence
    u64 dropped() const { return dropped_; }     // frames that did not fit
    u64 written() const { return written_; }     // frames handed to the device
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
    std::atomic<bool> stop_{false};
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

// The host's default output: NEXUS_AUDIO=pulse|alsa|wasapi|none picks one; otherwise the first
// that opens (Linux: PulseAudio, then ALSA; Windows: WASAPI). Falls back to a silent sink, with
// `why` saying what failed.
std::unique_ptr<Sink> OpenDefaultSink(std::string& why);
std::unique_ptr<Sink> OpenPulseSink(std::string& why);
std::unique_ptr<Sink> OpenAlsaSink(std::string& why);
std::unique_ptr<Sink> OpenWasapiSink(std::string& why);

} // namespace nexus::audio
