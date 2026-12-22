// SPDX-License-Identifier: GPL-3.0-or-later
// Linux audio sinks: PulseAudio's simple API (libpulse-simple, which PipeWire also provides) and
// ALSA (libasound), both loaded at run time so that NEXUS neither needs their headers to build nor
// fails to start where they are missing. Only the public functions and structures used are
// declared here, as the libraries' documented ABI gives them. A library, once loaded, stays loaded
// (unloading sound libraries with threads or atexit handlers of their own is unsafe, and their
// own allocations stay attributable to them). Original NEXUS code.
#include "audio/sink.h"

#ifndef _WIN32
#include <dlfcn.h>

#include <cstring>

namespace nexus::audio {

namespace {
// ---- PulseAudio simple API ----
struct PaSampleSpec { int format; u32 rate; u8 channels; };        // pa_sample_spec
struct PaBufferAttr { u32 maxlength, tlength, prebuf, minreq, fragsize; }; // pa_buffer_attr
constexpr int kPaSampleS16LE = 3;   // PA_SAMPLE_S16LE
constexpr int kPaStreamPlayback = 1; // PA_STREAM_PLAYBACK
using PaSimpleNew = void* (*)(const char*, const char*, int, const char*, const char*, const PaSampleSpec*, const void*, const PaBufferAttr*, int*);
using PaSimpleWrite = int (*)(void*, const void*, size_t, int*);
using PaSimpleFree = void (*)(void*);

class PulseSink final : public Sink {
public:
    PulseSink() : Sink("pulse", kSampleRate / 5, kSampleRate / 100) {} // 200 ms ring, 10 ms periods
    ~PulseSink() override { Close(); }
    bool Open(std::string& why) {
        lib_ = dlopen("libpulse-simple.so.0", RTLD_NOW | RTLD_LOCAL);
        if (!lib_) { why = "PulseAudio: libpulse-simple.so.0 not found"; return false; }
        auto n = reinterpret_cast<PaSimpleNew>(dlsym(lib_, "pa_simple_new"));
        write_ = reinterpret_cast<PaSimpleWrite>(dlsym(lib_, "pa_simple_write"));
        free_ = reinterpret_cast<PaSimpleFree>(dlsym(lib_, "pa_simple_free"));
        if (!n || !write_ || !free_) { why = "PulseAudio: libpulse-simple lacks the simple API"; return false; }
        const PaSampleSpec ss{kPaSampleS16LE, kSampleRate, static_cast<u8>(kChannels)};
        // about 40 ms of buffering in the server: low latency without underruns at 10 ms periods
        const PaBufferAttr attr{~0u, kSampleRate * kChannels * 2 / 25, ~0u, ~0u, ~0u};
        int err = 0;
        pa_ = n(nullptr, "NEXUS", kPaStreamPlayback, nullptr, "Game audio", &ss, nullptr, &attr, &err);
        if (!pa_) { why = "PulseAudio: cannot connect to a sound server (error " + std::to_string(err) + ")"; return false; }
        return StartThread(why);
    }

protected:
    bool DeviceWrite(const i16* f, u32 count) override {
        int err = 0;
        return write_(pa_, f, size_t{count} * kChannels * 2, &err) == 0;
    }
    void DeviceClose() override {
        if (pa_) { free_(pa_); pa_ = nullptr; }
    }

private:
    void* lib_ = nullptr;
    void* pa_ = nullptr;
    PaSimpleWrite write_ = nullptr;
    PaSimpleFree free_ = nullptr;
};

// ---- ALSA ----
constexpr int kAlsaPlayback = 0;      // SND_PCM_STREAM_PLAYBACK
constexpr int kAlsaS16LE = 2;         // SND_PCM_FORMAT_S16_LE
constexpr int kAlsaRwInterleaved = 3; // SND_PCM_ACCESS_RW_INTERLEAVED
using AlsaErrorHandler = void (*)(const char* file, int line, const char* function, int err, const char* format, ...);
void NoAlsaLog(const char*, int, const char*, int, const char*, ...) {}
using AlsaOpen = int (*)(void**, const char*, int, int);
using AlsaSetParams = int (*)(void*, int, int, unsigned, unsigned, int, unsigned);
using AlsaWritei = long (*)(void*, const void*, unsigned long);
using AlsaRecover = int (*)(void*, int, int);
using AlsaClose = int (*)(void*);

class AlsaSink final : public Sink {
public:
    AlsaSink() : Sink("alsa", kSampleRate / 5, kSampleRate / 100) {}
    ~AlsaSink() override { Close(); }
    bool Open(std::string& why) {
        lib_ = dlopen("libasound.so.2", RTLD_NOW | RTLD_LOCAL);
        if (!lib_) { why = "ALSA: libasound.so.2 not found"; return false; }
        // ALSA writes to stderr by itself, at every attempt to open a missing device; the reason is reported below
        if (auto handler = reinterpret_cast<int (*)(AlsaErrorHandler)>(dlsym(lib_, "snd_lib_error_set_handler"))) handler(NoAlsaLog);
        auto open = reinterpret_cast<AlsaOpen>(dlsym(lib_, "snd_pcm_open"));
        auto params = reinterpret_cast<AlsaSetParams>(dlsym(lib_, "snd_pcm_set_params"));
        writei_ = reinterpret_cast<AlsaWritei>(dlsym(lib_, "snd_pcm_writei"));
        recover_ = reinterpret_cast<AlsaRecover>(dlsym(lib_, "snd_pcm_recover"));
        close_ = reinterpret_cast<AlsaClose>(dlsym(lib_, "snd_pcm_close"));
        if (!open || !params || !writei_ || !recover_ || !close_) { why = "ALSA: libasound lacks the PCM API"; return false; }
        if (int e = open(&pcm_, "default", kAlsaPlayback, 0); e < 0) { pcm_ = nullptr; why = "ALSA: cannot open the default device (error " + std::to_string(e) + ")"; return false; }
        if (int e = params(pcm_, kAlsaS16LE, kAlsaRwInterleaved, kChannels, kSampleRate, 1, 50000); e < 0) {
            why = "ALSA: the default device refuses 48 kHz stereo 16-bit (error " + std::to_string(e) + ")";
            return false;
        }
        return StartThread(why);
    }

protected:
    bool DeviceWrite(const i16* f, u32 count) override {
        u32 done = 0;
        while (done < count) {
            long r = writei_(pcm_, f + u64{done} * kChannels, count - done);
            if (r < 0) {
                if (recover_(pcm_, static_cast<int>(r), 1) < 0) return false; // an underrun (EPIPE) or a suspend recovers
                continue;
            }
            done += static_cast<u32>(r);
        }
        return true;
    }
    void DeviceClose() override {
        if (pcm_) { close_(pcm_); pcm_ = nullptr; }
    }

private:
    void* lib_ = nullptr;
    void* pcm_ = nullptr;
    AlsaWritei writei_ = nullptr;
    AlsaRecover recover_ = nullptr;
    AlsaClose close_ = nullptr;
};
} // namespace

std::unique_ptr<Sink> OpenPulseSink(std::string& why) {
    auto s = std::make_unique<PulseSink>();
    if (!s->Open(why)) return nullptr;
    return s;
}

std::unique_ptr<Sink> OpenAlsaSink(std::string& why) {
    auto s = std::make_unique<AlsaSink>();
    if (!s->Open(why)) return nullptr;
    return s;
}

std::unique_ptr<Sink> OpenWasapiSink(std::string& why) { why = "WASAPI is Windows only"; return nullptr; }

} // namespace nexus::audio
#endif
