// SPDX-License-Identifier: GPL-3.0-or-later
// The guest's audio renderer (audren): voices with their wave buffers, pitch, filters and volumes,
// sub mixes and the final mix, splitters, effects and sinks. The guest describes all of it with
// update buffers (Update, in revisions 1 to 15 of the format); every 5 ms of guest time one frame of
// samples is made (Frame) and handed to the audio core.
//
// Sources: the update format's layout from libnx (audren.h, ISC licence) and, for what libnx does not
// describe (effects, splitters, revision differences), read as interface facts from the audio core
// headers of Lichii (GPL-3.0, commit ec988e1), docs/research/AUDREN.md. The processing is NEXUS's own:
// it works in floats, and the reverbs, the resampler and the limiter are NEXUS's designs with the
// guest's parameters, so they do not sound sample for sample as a console does. Original NEXUS code.
#pragma once

#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "audio/core.h"
#include "common/guest_memory.h"

namespace nexus::audio {

constexpr u32 kMaxChannels = 6, kMaxMixBuffers = 24, kMaxWaveBuffers = 4;

// OpenAudioRenderer's AudioRendererParameter (0x34 bytes, as sent).
struct RendererParams {
    u32 sample_rate = 48000, sample_count = 240;
    u32 mix_buffers = 0, sub_mixes = 0, voices = 0, sinks = 0, effects = 0, performance_frames = 0;
    u8 voice_drop = 0, unknown = 0, rendering_device = 0, manual = 0;
    u32 splitter_infos = 0;
    i32 splitter_destinations = 0;
    u32 external_context_size = 0;
    u32 revision = 0;
    // "REVn", and "REvn" from the Switch 2's SDK (Lichii: feature_support.h)
    bool Native() const { return (revision & 0xFFFFFF) == 0x764552; }
    u32 Revision() const { return ((revision & 0xFFFFFF) == 0x564552 || Native()) && (revision >> 24) > '0' ? (revision >> 24) - '0' : 0; }
};
static_assert(sizeof(RendererParams) == 0x34);

// "" when NEXUS can run a renderer with these parameters.
std::string CheckParams(const RendererParams& p);
// What GetWorkBufferSize answers. NEXUS keeps its state on the host and does not use the memory; the
// size is what the objects would need, a multiple of 4 KiB.
u64 WorkBufferSize(const RendererParams& p);

// ---- the parts of the update that are kept ----
struct WaveBuffer {
    u64 address = 0, size = 0;
    i32 start = 0, end = 0;             // in samples (per channel)
    bool loop = false, end_of_stream = false;
    i32 loop_count = 0;                 // repeats after the first time through; negative: for ever
    u32 loop_start = 0, loop_end = 0;   // revision 8: another region to loop (both 0: start..end)
    u64 context = 0, context_size = 0;  // ADPCM: the decoder's state at the start
};
struct Biquad {
    bool enabled = false;
    float b[3] = {}, a[2] = {};         // y = b0 x + b1 x1 + b2 x2 + a0 y1 + a1 y2
};
struct BiquadState { float x1 = 0, x2 = 0, y1 = 0, y2 = 0; float Step(const Biquad& f, float x); };

enum class SampleFormat : u8 { Invalid, Pcm8, Pcm16, Pcm24, Pcm32, Float, Adpcm };
enum class PlayState : u8 { Started, Stopped, Paused };

struct Voice {
    // from the update
    bool in_use = false;
    u32 node_id = 0;
    PlayState play = PlayState::Stopped;
    SampleFormat format = SampleFormat::Invalid;
    u32 sample_rate = 0, channels = 0;
    i32 priority = 0, sort = 0;
    float pitch = 1, volume = 0;
    Biquad biquad[2];
    u64 data = 0, data_size = 0;        // ADPCM: the coefficients
    u32 mix_id = 0x7FFFFFFF, splitter_id = ~0u;
    std::array<WaveBuffer, kMaxWaveBuffers> wave;
    std::array<u32, kMaxChannels> channel{};
    bool reset_count_at_loop = false, skip_src = false;
    u8 quality = 0;                     // 0 medium, 1 high, 2 low
    // the playback, for each channel
    struct Play {
        u64 played = 0;
        u32 offset = 0, index = 0;      // position in the current wave buffer; its slot
        std::array<bool, kMaxWaveBuffers> valid{};
        u32 consumed = 0;
        i32 loops = 0;
        double fraction = 0;
        std::array<float, 8> history{}; // the last source samples, for the resampler
        u16 header = 0;                 // ADPCM
        i16 yn[2] = {};
        BiquadState filter[2];
    };
    std::array<Play, kMaxChannels> state;
    float last_volume = 0;
    bool was_playing = false;
    std::array<std::array<float, kMaxMixBuffers>, kMaxChannels> tail{}; // the last sample sent to each buffer (for the fade when it stops)
    std::array<u32, kMaxChannels> tail_mix{};
};
struct ChannelMix { bool in_use = false; std::array<float, kMaxMixBuffers> volume{}, last{}; };

struct MixInfo {
    bool in_use = false;
    float volume = 0;
    u32 buffers = 0;
    i32 node_id = 0;
    std::array<std::array<float, kMaxMixBuffers>, kMaxMixBuffers> gain{}, last{}; // [source][destination]
    i32 to_mix = 0x7FFFFFFF;
    i32 to_splitter = -1;
    // the frame's samples, 16-bit scale
    std::vector<std::vector<float>> samples;
    std::vector<float> fade;            // what stopped voices left, decaying to 0
};
struct SplitterDestination {
    bool in_use = false;
    u32 mix_id = 0x7FFFFFFF;
    std::array<float, kMaxMixBuffers> volume{}, last{};
    Biquad biquad[2];
    std::array<BiquadState, 2> filter{};
};

class EffectState;
struct Effect {
    u8 type = 0;
    bool enabled = false, reset = true;
    i32 mix_id = 0;
    u32 order = 0;
    std::array<u8, 0xA0> param{};
    std::shared_ptr<EffectState> state;
    std::array<u8, 0x80> result{};      // revision 9: read back by the guest (the limiter's statistics)
};
struct SinkInfo {
    u8 type = 0;                        // 1 device, 2 circular buffer
    bool in_use = false;
    std::string name;
    std::vector<u8> inputs;
    bool downmix = false;
    float coefficient[4] = {1.0f, 0.707f, 0.251f, 0.707f}; // front, centre, low frequency, back
    u64 address = 0;
    u32 size = 0, position = 0, sample_count = 0;
};

class AudioRenderer final : public Source {
public:
    AudioRenderer(const RendererParams& p, std::shared_ptr<GuestMemory> memory);
    ~AudioRenderer() override;

    // RequestUpdate. Empty, or what is wrong with the update or not supported. `out` is filled (its size
    // is the guest's buffer) and `performance` receives the frame timings asked for.
    std::string Update(const std::vector<u8>& in, std::vector<u8>& out, std::vector<u8>& performance);
    void Start() { std::lock_guard<std::mutex> l(m_); started_ = true; }
    void Stop() { std::lock_guard<std::mutex> l(m_); started_ = false; }
    bool started() const { std::lock_guard<std::mutex> l(m_); return started_; }
    const RendererParams& params() const { return p_; }

    // Called after each frame (the service signals its event).
    std::function<void()> on_frame;
    // The volume of the output device (IAudioDevice SetAudioDeviceOutputVolume), applied to everything.
    std::shared_ptr<const std::atomic<float>> device_volume;

    void Mix(i32* acc, u32 frames) override;
    // One frame, stereo at 48 kHz, 16-bit scale (Mix calls it; tests may).
    void Frame(std::vector<float>& stereo);

    u64 frames() const { return frames_; }
    u64 unreadable() const { return unreadable_; } // times a wave buffer, or an effect's or sink's memory, could not be reached (silence)
    // The first thing NEXUS could not do while rendering (an unknown effect, unreadable memory). The next
    // Update reports it.
    std::string fault() const { std::lock_guard<std::mutex> l(m_); return fault_; }

private:
    friend class EffectState;
    void FadeOut(Voice& v);
    void RenderVoice(Voice& v);
    u32 Fetch(Voice& v, Voice::Play& p, u32 channel, float* out, u32 n);
    u32 Decode(Voice& v, Voice::Play& p, u32 channel, const WaveBuffer& w, u32 at, float* out, u32 n);
    void Resample(Voice& v, Voice::Play& p, u32 channel, std::vector<float>& out);
    void RunEffect(Effect& e, MixInfo& mix);
    void SendMix(MixInfo& mix);
    std::vector<u32> MixOrder() const;
    void RunSinks(std::vector<float>& stereo);
    void Fault(const std::string& what) { if (fault_.empty()) fault_ = what; }
    bool Read(u64 a, void* p, size_t n) { return memory_->Read(a, p, n, Access::Read) == MemFault::None; }

    mutable std::mutex m_;
    RendererParams p_;
    u32 rev_;
    std::shared_ptr<GuestMemory> memory_;
    bool started_ = false;
    std::vector<Voice> voices_;
    std::vector<ChannelMix> channels_;
    std::vector<MixInfo> mixes_;
    std::vector<Effect> effects_;
    std::vector<SinkInfo> sinks_;
    std::vector<std::vector<i32>> splitters_; // destination ids
    std::vector<SplitterDestination> destinations_;
    std::vector<float> pending_;              // stereo output not handed over yet (32 kHz renderers)
    std::array<float, 2> last_out_{};
    u64 frames_ = 0, unreadable_ = 0;
    std::string fault_;
};

} // namespace nexus::audio
