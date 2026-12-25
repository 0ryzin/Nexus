// SPDX-License-Identifier: GPL-3.0-or-later
// audren:u through libnx's client: libnx's own audio driver (tests/third_party/libnx/audio) builds the
// updates and reads the answers, as homebrew does on a console, with the argument layouts of libnx's
// audren.c and auddev.c. Its buffers are copied to guest memory for the update command; the addresses it
// is given (memory pools, wave buffers) are guest addresses. Kernel side: test_ipc_harness.cpp. The
// rendering itself is checked in detail by test_audren.cpp.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio/driver.h"
#include "sf/service.h"
#include "sf/tipc.h"

Handle nx_connect_sm(void);
u64 nx_buffer(void);
void nx_write(u64 addr, const void* src, size_t n);
void nx_read(u64 addr, void* dst, size_t n);
int nx_event_signaled(u32 handle);
void nx_event_clear(u32 handle);
void nx_advance_ms(u64 ms);
size_t nx_audio_take(s16* out, size_t max_samples);
u32 nx_transfer_memory_at(u64 heap_offset, u64 size);
void nx_set_docked(int docked);

static int checks, failures;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
#define GAP 0xF601u

// what libnx's driver is linked with
u32 g_audrenRevision = AUDREN_REVISION_4;
void* __libnx_alloc(size_t size) { return malloc(size); }
void* __libnx_aligned_alloc(size_t alignment, size_t size) { return aligned_alloc(alignment, (size + alignment - 1) / alignment * alignment); }
void __libnx_free(void* p) { free(p); }
static Service renderer;
static u32 update_command = 10;
Result audrenRequestUpdateAudioRenderer(const void* in, size_t in_size, void* out, size_t out_size, void* perf, size_t perf_size) {
    const u64 gin = nx_buffer() + 0x40000, gout = nx_buffer() + 0x60000;
    (void)perf;
    nx_write(gin, in, in_size);
    const u32 attr = update_command == 10 ? SfBufferAttr_HipcAutoSelect : SfBufferAttr_HipcMapAlias;
    const Result rc = serviceDispatch(&renderer, update_command,
                                      .buffer_attrs = { attr | SfBufferAttr_Out, attr | SfBufferAttr_Out, attr | SfBufferAttr_In },
                                      .buffers = { { (void*)(uintptr_t)gout, out_size }, { NULL, perf_size }, { (void*)(uintptr_t)gin, in_size } });
    nx_read(gout, out, out_size);
    return rc;
}

static s16 pcm[960 * 2], mono[480], got[48000 * 2];
static AudioDeviceName name;

int nx_audren_tests(void) {
    TipcService sm;
    tipcCreate(&sm, nx_connect_sm());
    tipcDispatch(&sm, 0, .in_send_pid = true);
    u64 sname = 0;
    memcpy(&sname, "audren:u", 8);
    Handle h = 0;
    Service mgr, dev;
    CHECK(tipcDispatchIn(&sm, 1, sname, .out_handle_attrs = { SfOutHandleAttr_HipcMove }, .out_handles = &h) == 0, "audren:u from sm:");
    serviceCreate(&mgr, h);

    // ---- IAudioDevice ----
    const u64 aruid = 0x100;
    CHECK(serviceDispatchIn(&mgr, 2, aruid, .out_num_objects = 1, .out_objects = &dev) == 0, "GetAudioDeviceService");
    const u64 names = nx_buffer() + 0x70000;
    s32 count = 0;
    CHECK(serviceDispatchOut(&dev, 6, count, .buffer_attrs = { SfBufferAttr_HipcAutoSelect | SfBufferAttr_Out }, .buffers = { { (void*)(uintptr_t)names, 8 * 0x100 } }) == 0 && count == 3, "ListAudioDeviceNameAuto: three devices (%d)", count);
    nx_read(names + 0x200, &name, sizeof name);
    CHECK(!strcmp(name.name, "AudioTvOutput"), "the third is the television (%s)", name.name);
    CHECK(serviceDispatchOut(&dev, 0, count, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out }, .buffers = { { (void*)(uintptr_t)names, 0x200 } }) == 0 && count == 2, "ListAudioDeviceName with room for two (%d)", count);
    for (int docked = 0; docked < 2; ++docked) {
        nx_set_docked(docked);
        CHECK(serviceDispatch(&dev, 10, .buffer_attrs = { SfBufferAttr_HipcAutoSelect | SfBufferAttr_Out }, .buffers = { { (void*)(uintptr_t)names, 0x100 } }) == 0, "GetActiveAudioDeviceNameAuto");
        nx_read(names, &name, sizeof name);
        CHECK(!strcmp(name.name, docked ? "AudioTvOutput" : "AudioBuiltInSpeakerOutput"), "the active device, %s (%s)", docked ? "docked" : "handheld", name.name);
    }
    nx_set_docked(0);
    u32 channels = 0;
    CHECK(serviceDispatchOut(&dev, 5, channels) == 0 && channels == 2, "GetActiveChannelCount (%u)", channels);

    // ---- open: the same numbers as libnx's audrenInitialize ----
    static const AudioRendererConfig config = { .output_rate = AudioRendererOutputRate_48kHz, .num_voices = 4, .num_effects = 0, .num_sinks = 1, .num_mix_objs = 2, .num_mix_buffers = 4 };
    struct { s32 sample_rate, sample_count, mix_buffers, submixes, voices, sinks, effects, unk1; u8 unk2, pad[3]; s32 splitters, unk3, unk4; u32 revision; } param = {48000, 240, 4, 1, 4, 1, 0, 0, 0, {0}, 0, 0, 0, AUDREN_REVISION_4};
    _Static_assert(sizeof param == 0x34, "AudioRendererParameter");
    u64 size = 0;
    CHECK(serviceDispatchInOut(&mgr, 1, param, size) == 0 && size && size % 0x1000 == 0 && size <= 0x80000, "GetWorkBufferSize (%llx)", (unsigned long long)size);
    __typeof__(param) bad = param;
    bad.sample_rate = 44100;
    u64 none = 0;
    CHECK(serviceDispatchInOut(&mgr, 1, bad, none) == GAP, "44.1 kHz: a gap");
    const Handle work = nx_transfer_memory_at(0x280000, size), self = 0xFFFF8001;
    struct { __typeof__(param) p; u32 pad; u64 size, aruid; } in = {param, 0, size - 0x1000, aruid};
    CHECK(serviceDispatchIn(&mgr, 0, in, .in_send_pid = true, .in_num_handles = 2, .in_handles = { work, self }, .out_num_objects = 1, .out_objects = &renderer) == GAP, "a work buffer too small: a gap");
    in.size = size;
    CHECK(serviceDispatchIn(&mgr, 0, in, .in_send_pid = true, .in_num_handles = 2, .in_handles = { work, self }, .out_num_objects = 1, .out_objects = &renderer) == 0, "OpenAudioRenderer");
    Handle ev = 0;
    CHECK(serviceDispatch(&renderer, 7, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &ev) == 0 && ev, "QuerySystemEvent");
    u32 v = 9;
    CHECK(serviceDispatchOut(&renderer, 0, v) == 0 && v == 48000, "GetSampleRate (%u)", v);
    CHECK(serviceDispatchOut(&renderer, 1, v) == 0 && v == 240, "GetSampleCount (%u)", v);
    CHECK(serviceDispatchOut(&renderer, 2, v) == 0 && v == 4, "GetMixBufferCount (%u)", v);
    CHECK(serviceDispatchOut(&renderer, 3, v) == 0 && v == 1, "GetState: stopped (%u)", v);
    const s32 limit = 80;
    CHECK(serviceDispatchIn(&renderer, 8, limit) == 0 && serviceDispatchOut(&renderer, 9, v) == 0 && v == 80, "the rendering time limit (%u)", v);

    // ---- libnx's driver: a stereo voice, two mono wave buffers through a sub mix, the final mix ----
    AudioDriver drv;
    // (libnx refuses more mix buffers than the final mix has: its check is the wrong way round, so all four go to it)
    AudioRendererConfig c = config;
    c.num_mix_buffers = 2;
    CHECK(audrvCreate(&drv, &c, 2) == 0, "audrvCreate");
    static const u8 ids[] = {0, 1};
    const int sink = audrvDeviceSinkAdd(&drv, AUDREN_DEFAULT_DEVICE_NAME, 2, ids);
    CHECK(audrvUpdate(&drv) == 0, "audrvUpdate");
    CHECK(serviceDispatch(&renderer, 5) == 0 && serviceDispatchOut(&renderer, 3, v) == 0 && v == 0, "StartAudioRenderer: started (%u)", v);
    for (int k = 0; k < 960; ++k) { pcm[2 * k] = (s16)(20 * k); pcm[2 * k + 1] = (s16)(-10 * k); }
    for (int k = 0; k < 480; ++k) mono[k] = (s16)(1000 + k);
    const u64 pool = nx_buffer() + 0x80000;
    nx_write(pool, pcm, sizeof pcm);
    nx_write(pool + 0x4000, mono, sizeof mono);
    const int mp = audrvMemPoolAdd(&drv, (void*)(uintptr_t)pool, 0x8000);
    audrvMemPoolAttach(&drv, mp);
    AudioDriverWaveBuf stereo = {0}, first = {0}, second = {0};
    stereo.data_raw = (void*)(uintptr_t)pool; stereo.size = sizeof pcm; stereo.end_sample_offset = 960;
    first.data_raw = second.data_raw = (void*)(uintptr_t)(pool + 0x4000);
    first.size = second.size = sizeof mono;
    first.end_sample_offset = second.end_sample_offset = 480;
    CHECK(audrvVoiceInit(&drv, 0, 2, PcmFormat_Int16, 48000), "audrvVoiceInit");
    audrvVoiceSetDestinationMix(&drv, 0, AUDREN_FINAL_MIX_ID);
    audrvVoiceSetMixFactor(&drv, 0, 1.0f, 0, 0);
    audrvVoiceSetMixFactor(&drv, 0, 0.5f, 1, 1);
    CHECK(audrvVoiceAddWaveBuf(&drv, 0, &stereo), "audrvVoiceAddWaveBuf");
    audrvVoiceStart(&drv, 0);
    nx_audio_take(got, sizeof got / 2);
    CHECK(audrvUpdate(&drv) == 0 && drv.in_mempools[mp].state == AudioRendererMemPoolState_Attached, "the memory pool is attached (%d)", drv.in_mempools[mp].state);
    nx_event_clear(ev);
    nx_advance_ms(5);
    CHECK(nx_event_signaled(ev), "the frame event after 5 ms");
    CHECK(audrvUpdate(&drv) == 0 && audrvVoiceIsPlaying(&drv, 0) && audrvVoiceGetPlayedSampleCount(&drv, 0) == 240 && stereo.state == AudioDriverWaveBufState_Playing, "240 samples played (%u)", audrvVoiceGetPlayedSampleCount(&drv, 0));
    nx_advance_ms(15);
    size_t n = nx_audio_take(got, sizeof got / 2);
    int wrong = n != 1920;
    for (int k = 0; k < 960; ++k) wrong += got[2 * k] != pcm[2 * k] || abs(got[2 * k + 1] - pcm[2 * k + 1] / 2) > 1;
    CHECK(!wrong, "the stereo voice reaches the host's output (%zu samples, %d differ)", n, wrong);
    CHECK(audrvUpdate(&drv) == 0 && stereo.state == AudioDriverWaveBufState_Done && audrvVoiceGetWaveBufSeq(&drv, 0) == 1 && !audrvVoiceIsPlaying(&drv, 0), "the wave buffer is done");

    // a mono voice with two buffers queued, half volume, by the older update command
    update_command = 4;
    CHECK(audrvVoiceInit(&drv, 1, 1, PcmFormat_Int16, 48000), "a second voice");
    audrvVoiceSetDestinationMix(&drv, 1, AUDREN_FINAL_MIX_ID);
    audrvVoiceSetMixFactor(&drv, 1, 1.0f, 0, 0);
    audrvVoiceSetVolume(&drv, 1, 0.5f);
    audrvVoiceAddWaveBuf(&drv, 1, &first);
    audrvVoiceAddWaveBuf(&drv, 1, &second);
    audrvVoiceStart(&drv, 1);
    CHECK(audrvUpdate(&drv) == 0, "RequestUpdateAudioRenderer (4)");
    nx_advance_ms(20);
    n = nx_audio_take(got, sizeof got / 2);
    wrong = n != 1920;
    for (int k = 0; k < 960; ++k) wrong += abs(got[2 * k] - mono[k % 480] / 2) > 1 || got[2 * k + 1] != 0;
    CHECK(!wrong, "two buffers in a row at half volume (%zu samples, %d differ)", n, wrong);
    CHECK(audrvUpdate(&drv) == 0 && first.state == AudioDriverWaveBufState_Done && second.state == AudioDriverWaveBufState_Done, "both done");
    nx_advance_ms(20); // (silence, so that nothing is left to fade out)
    nx_audio_take(got, sizeof got / 2);
    // stop and play again: libnx starts its counts afresh and so must the renderer
    audrvVoiceStop(&drv, 1);
    CHECK(audrvUpdate(&drv) == 0 && audrvVoiceGetWaveBufSeq(&drv, 1) == 0, "audrvVoiceStop: the counts start again (%u)", audrvVoiceGetWaveBufSeq(&drv, 1));
    audrvVoiceAddWaveBuf(&drv, 1, &first);
    first.is_looping = false;
    audrvVoiceStart(&drv, 1);
    audrvUpdate(&drv);
    nx_advance_ms(10);
    nx_audio_take(got, sizeof got / 2);
    CHECK(audrvUpdate(&drv) == 0 && first.state == AudioDriverWaveBufState_Done && got[0] == 500, "and it plays again (%d)", got[0]);

    // the output device's volume
    static AudioDeviceName speaker = {"AudioBuiltInSpeakerOutput"}, unknown = {"Nothing"};
    const float half = 0.5f;
    float vol = 0;
    nx_write(names, &speaker, sizeof speaker);
    CHECK(serviceDispatchIn(&dev, 7, half, .buffer_attrs = { SfBufferAttr_HipcAutoSelect | SfBufferAttr_In }, .buffers = { { (void*)(uintptr_t)names, 0x100 } }) == 0, "SetAudioDeviceOutputVolumeAuto");
    CHECK(serviceDispatchOut(&dev, 2, vol, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In }, .buffers = { { (void*)(uintptr_t)names, 0x100 } }) == 0 && vol == 0.5f, "GetAudioDeviceOutputVolume (%f)", vol);
    audrvVoiceAddWaveBuf(&drv, 1, &second);
    audrvUpdate(&drv);
    nx_advance_ms(10);
    nx_audio_take(got, sizeof got / 2);
    CHECK(got[0] == 250, "the active device's volume is heard (%d)", got[0]);
    const float full = 1.0f;
    serviceDispatchIn(&dev, 7, full, .buffer_attrs = { SfBufferAttr_HipcAutoSelect | SfBufferAttr_In }, .buffers = { { (void*)(uintptr_t)names, 0x100 } });
    nx_write(names, &unknown, sizeof unknown);
    CHECK(serviceDispatchOut(&dev, 2, vol, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In }, .buffers = { { (void*)(uintptr_t)names, 0x100 } }) == 0 && vol == 1.0f, "a name that is no device: full volume (%f)", vol);

    // stop: silence and no more events; closing the session ends it
    CHECK(serviceDispatch(&renderer, 6) == 0 && serviceDispatchOut(&renderer, 3, v) == 0 && v == 1, "StopAudioRenderer (%u)", v);
    nx_event_clear(ev);
    nx_advance_ms(10);
    CHECK(!nx_event_signaled(ev), "stopped: no frame event");
    audrvSinkRemove(&drv, sink);
    audrvMemPoolDetach(&drv, mp);
    CHECK(audrvUpdate(&drv) == 0 && drv.in_mempools[mp].state == AudioRendererMemPoolState_Detached && audrvMemPoolRemove(&drv, mp), "the memory pool is detached (%d)", drv.in_mempools[mp].state);
    audrvClose(&drv);
    serviceClose(&renderer);
    svcCloseHandle(work);
    printf("audren: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
