// SPDX-License-Identifier: GPL-3.0-or-later
// The Windows audio sink: WASAPI in shared mode on the default render device, 48 kHz stereo
// 16-bit, with Windows converting to the device's mix format (AUTOCONVERTPCM). Written against the
// Windows SDK's documented Core Audio API. Original NEXUS code.
#include "audio/sink.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace nexus::audio {

namespace {
constexpr REFERENCE_TIME kBufferHns = 50 * 10000; // 50 ms device buffer

class WasapiSink final : public Sink {
public:
    WasapiSink() : Sink("wasapi", kSampleRate / 5, kSampleRate / 100) {}
    ~WasapiSink() override { Close(); }
    bool Open(std::string& why) { return StartThread(why); }

protected:
    // everything COM happens on the sink's own thread (its own multithreaded apartment)
    bool ThreadInit(std::string& why) override {
        const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        com_ = SUCCEEDED(co);
        IMMDeviceEnumerator* en = nullptr;
        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&en));
        if (FAILED(hr)) { why = "WASAPI: no device enumerator (" + Hex(hr) + ")"; return false; }
        hr = en->GetDefaultAudioEndpoint(eRender, eConsole, &device_);
        en->Release();
        if (FAILED(hr)) { why = "WASAPI: no default output device (" + Hex(hr) + ")"; return false; }
        hr = device_->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client_));
        if (FAILED(hr)) { why = "WASAPI: cannot activate the output device (" + Hex(hr) + ")"; return false; }
        WAVEFORMATEX wf{};
        wf.wFormatTag = WAVE_FORMAT_PCM;
        wf.nChannels = kChannels;
        wf.nSamplesPerSec = kSampleRate;
        wf.wBitsPerSample = 16;
        wf.nBlockAlign = kChannels * 2;
        wf.nAvgBytesPerSec = kSampleRate * wf.nBlockAlign;
        hr = client_->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY, kBufferHns, 0, &wf, nullptr);
        if (FAILED(hr)) { why = "WASAPI: the device refuses 48 kHz stereo 16-bit (" + Hex(hr) + ")"; return false; }
        if (FAILED(client_->GetBufferSize(&frames_))) { why = "WASAPI: GetBufferSize failed"; return false; }
        hr = client_->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(&render_));
        if (FAILED(hr)) { why = "WASAPI: no render client (" + Hex(hr) + ")"; return false; }
        if (FAILED(client_->Start())) { why = "WASAPI: Start failed"; return false; }
        return true;
    }
    void ThreadExit() override { Release(); }
    bool DeviceWrite(const i16* f, u32 count) override {
        u32 done = 0;
        while (done < count) {
            UINT32 padding = 0;
            if (FAILED(client_->GetCurrentPadding(&padding))) return false;
            const u32 room = frames_ - padding;
            if (!room) { Sleep(1); continue; }
            const u32 n = std::min(room, count - done);
            BYTE* data = nullptr;
            if (FAILED(render_->GetBuffer(n, &data))) return false;
            std::memcpy(data, f + u64{done} * kChannels, size_t{n} * kChannels * 2);
            if (FAILED(render_->ReleaseBuffer(n, 0))) return false;
            done += n;
        }
        return true;
    }
    void Release() {
        if (client_) client_->Stop();
        if (render_) { render_->Release(); render_ = nullptr; }
        if (client_) { client_->Release(); client_ = nullptr; }
        if (device_) { device_->Release(); device_ = nullptr; }
        if (com_) { CoUninitialize(); com_ = false; }
    }

private:
    static std::string Hex(HRESULT hr) {
        char b[16];
        std::snprintf(b, sizeof b, "0x%08lX", static_cast<unsigned long>(hr));
        return b;
    }
    bool com_ = false;
    IMMDevice* device_ = nullptr;
    IAudioClient* client_ = nullptr;
    IAudioRenderClient* render_ = nullptr;
    UINT32 frames_ = 0;
};
} // namespace

std::unique_ptr<Sink> OpenWasapiSink(std::string& why) {
    auto s = std::make_unique<WasapiSink>();
    if (!s->Open(why)) return nullptr;
    return s;
}
std::unique_ptr<Sink> OpenPulseSink(std::string& why) { why = "PulseAudio is not used on Windows"; return nullptr; }
std::unique_ptr<Sink> OpenAlsaSink(std::string& why) { why = "ALSA is not used on Windows"; return nullptr; }

} // namespace nexus::audio
#endif
