// SPDX-License-Identifier: GPL-3.0-or-later
// audout:u through libnx's IPC client code with the argument layouts of libnx's audout.c: list
// and open DeviceOut, the buffer event, two buffers played over emulated time (released in order
// when their samples have been mixed, the event signalled), the played sample count, the samples
// that reach the host sink, volume, flush, stop, and refusals. Kernel side: test_ipc_harness.cpp.
#include <stdio.h>
#include <string.h>

#include "switch/sf/service.h"
#include "switch/sf/tipc.h"

Handle nx_connect_sm(void);
u64 nx_buffer(void);
void nx_write(u64 addr, const void* src, size_t n);
void nx_read(u64 addr, void* dst, size_t n);
int nx_event_signaled(u32 handle);
void nx_event_clear(u32 handle);
void nx_advance_ms(u64 ms);
size_t nx_audio_take(s16* out, size_t max_samples); // what reached the host sink since the last call

static int checks, failures;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; printf("FAIL " __VA_ARGS__); printf("\n"); } } while (0)

static s16 bufA[480 * 2], bufB[240 * 2];
static s16 captured[48000 * 2];
static char text[0x100];
static const char* guest_str(u64 a) { nx_read(a, text, sizeof text); text[sizeof text - 1] = 0; return text; }

int nx_audout_tests(void) {
    TipcService sm;
    tipcCreate(&sm, nx_connect_sm());
    tipcDispatch(&sm, 0, .in_send_pid = true);
    u64 name = 0;
    memcpy(&name, "audout:u", 8);
    Handle h = 0;
    Service mgr, out;
    CHECK(tipcDispatchIn(&sm, 1, name, .out_handle_attrs = { SfOutHandleAttr_HipcMove }, .out_handles = &h) == 0, "audout:u from sm:");
    serviceCreate(&mgr, h);
    const u64 names = nx_buffer() + 0x20000, in_name = names + 0x100, out_name = names + 0x200;
    u32 count = 0;
    CHECK(serviceDispatchOut(&mgr, 0, count, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
                             .buffers = { { (void*)(uintptr_t)names, 0x100 } }) == 0 && count == 1, "ListAudioOuts: one output (%u)", count);
    CHECK(!strcmp(guest_str(names), "DeviceOut"), "ListAudioOuts: DeviceOut");
    static const char zeros[0x100];
    nx_write(in_name, zeros, sizeof zeros); // empty: the default output
    const struct { u32 sample_rate, channel_count; u64 aruid; } in = {48000, 2u << 16, 0x100};
    struct { u32 sample_rate, channel_count, pcm_format, state; } o = {0};
    const Handle self = 0xFFFF8001;
    CHECK(serviceDispatchInOut(&mgr, 1, in, o,
                               .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In, SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
                               .buffers = { { (void*)(uintptr_t)in_name, 0x100 }, { (void*)(uintptr_t)out_name, 0x100 } },
                               .in_send_pid = true, .in_num_handles = 1, .in_handles = { self },
                               .out_num_objects = 1, .out_objects = &out) == 0, "OpenAudioOut");
    CHECK(o.sample_rate == 48000 && o.channel_count == 2 && o.pcm_format == 2 && o.state == 1, "OpenAudioOut: 48000 Hz, 2 channels, Int16, stopped (%u %u %u %u)",
          o.sample_rate, o.channel_count, o.pcm_format, o.state);
    CHECK(!strcmp(guest_str(out_name), "DeviceOut"), "OpenAudioOut: the device name returned");
    Handle ev = 0;
    CHECK(serviceDispatch(&out, 4, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &ev) == 0 && ev, "RegisterBufferEvent");

    // two buffers: A 480 frames (L = 7 i, R = -7 i), B 240 frames (1000, -1000)
    for (int i = 0; i < 480; ++i) { bufA[2 * i] = (s16)(7 * i); bufA[2 * i + 1] = (s16)(-7 * i); }
    for (int i = 0; i < 240; ++i) { bufB[2 * i] = 1000; bufB[2 * i + 1] = -1000; }
    const u64 dataA = nx_buffer() + 0x30000, dataB = nx_buffer() + 0x32000, descA = nx_buffer() + 0x34000, descB = descA + 0x40;
    nx_write(dataA, bufA, sizeof bufA);
    nx_write(dataB, bufB, sizeof bufB);
    const u64 da[5] = {0, dataA, 0x1000, sizeof bufA, 0}, db[5] = {0, dataB, 0x1000, sizeof bufB, 0};
    nx_write(descA, da, sizeof da);
    nx_write(descB, db, sizeof db);
    s16 drain[16];
    nx_audio_take(drain, 0); // forget whatever the sink held before
    CHECK(serviceDispatchIn(&out, 3, descA, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In }, .buffers = { { (void*)(uintptr_t)descA, 0x28 } }) == 0, "AppendAudioOutBuffer A");
    CHECK(serviceDispatchIn(&out, 3, descB, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In }, .buffers = { { (void*)(uintptr_t)descB, 0x28 } }) == 0, "AppendAudioOutBuffer B");
    u32 n = 0;
    CHECK(serviceDispatchOut(&out, 9, n) == 0 && n == 2, "GetAudioOutBufferCount: 2 (%u)", n);
    u32 state = 9;
    CHECK(serviceDispatchOut(&out, 0, state) == 0 && state == 1, "GetAudioOutState: stopped");
    nx_advance_ms(10);
    u64 played = 1;
    CHECK(serviceDispatchOut(&out, 10, played) == 0 && played == 0, "stopped: nothing played (%llu)", (unsigned long long)played);
    CHECK(serviceDispatch(&out, 1) == 0, "StartAudioOut");
    CHECK(serviceDispatchOut(&out, 0, state) == 0 && state == 0, "GetAudioOutState: started");
    nx_event_clear(ev);
    nx_advance_ms(5);
    CHECK(!nx_event_signaled(ev), "after 5 ms (240 frames): A not finished, no event");
    nx_advance_ms(5);
    CHECK(nx_event_signaled(ev), "after 10 ms: A released, the event signalled");
    u64 rel[4] = {0};
    const u64 relbuf = nx_buffer() + 0x36000;
    CHECK(serviceDispatchOut(&out, 5, n, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out }, .buffers = { { (void*)(uintptr_t)relbuf, sizeof rel } }) == 0 && n == 1,
          "GetReleasedAudioOutBuffers: one (%u)", n);
    nx_read(relbuf, rel, sizeof rel);
    CHECK(rel[0] == descA, "the released key is A's");
    u8 contains = 9;
    CHECK(serviceDispatchInOut(&out, 6, descA, contains) == 0 && contains == 0, "ContainsAudioOutBuffer A: no longer");
    CHECK(serviceDispatchInOut(&out, 6, descB, contains) == 0 && contains == 1, "ContainsAudioOutBuffer B: queued");
    nx_advance_ms(5);
    CHECK(serviceDispatchOut(&out, 5, n, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out }, .buffers = { { (void*)(uintptr_t)relbuf, sizeof rel } }) == 0 && n == 1,
          "B released after 15 ms (%u)", n);
    CHECK(serviceDispatchOut(&out, 10, played) == 0 && played == 720, "GetAudioOutPlayedSampleCount: 720 (%llu)", (unsigned long long)played);
    // what reached the sink: 10 ms of silence while stopped, then A and B in order
    const size_t got = nx_audio_take(captured, sizeof captured / sizeof captured[0]);
    CHECK(got == (480 + 720) * 2, "the sink received 1200 frames (%zu samples)", got);
    int bad = 0;
    for (int i = 0; i < 480 && got >= 2400; ++i) bad += captured[2 * i] != 0 || captured[2 * i + 1] != 0;
    for (int i = 0; i < 480 && got >= 2400; ++i) bad += captured[960 + 2 * i] != bufA[2 * i] || captured[960 + 2 * i + 1] != bufA[2 * i + 1];
    for (int i = 0; i < 240 && got >= 2400; ++i) bad += captured[1920 + 2 * i] != 1000 || captured[1920 + 2 * i + 1] != -1000;
    CHECK(bad == 0, "the samples reached the sink unchanged and in order (%d differ)", bad);
    // volume halves the samples
    const float half = 0.5f;
    float vol = 0;
    CHECK(serviceDispatchIn(&out, 12, half) == 0 && serviceDispatchOut(&out, 13, vol) == 0 && vol == 0.5f, "SetAudioOutVolume / GetAudioOutVolume");
    CHECK(serviceDispatchIn(&out, 3, descB, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In }, .buffers = { { (void*)(uintptr_t)descB, 0x28 } }) == 0, "append B again");
    nx_advance_ms(5);
    nx_audio_take(captured, sizeof captured / sizeof captured[0]);
    CHECK(captured[0] == 500 && captured[1] == -500, "at volume 0.5: 500, -500 (%d %d)", captured[0], captured[1]);
    // flush releases what is queued
    CHECK(serviceDispatchIn(&out, 3, descA, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In }, .buffers = { { (void*)(uintptr_t)descA, 0x28 } }) == 0, "append A again");
    u8 flushed = 0;
    CHECK(serviceDispatchOut(&out, 11, flushed) == 0 && flushed == 1, "FlushAudioOutBuffers: something flushed");
    CHECK(serviceDispatchOut(&out, 9, n) == 0 && n == 0, "after the flush: none queued");
    CHECK(serviceDispatch(&out, 2) == 0 && serviceDispatchOut(&out, 0, state) == 0 && state == 1, "StopAudioOut");
    // a full queue; another sample rate
    const u64 dbad[5] = {0, dataB, 0x1000, sizeof bufB, 16};
    nx_write(descB, dbad, sizeof dbad);
    CHECK(serviceDispatchIn(&out, 3, descB, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In }, .buffers = { { (void*)(uintptr_t)descB, 0x28 } }) == 0,
          "a buffer with a data offset");
    int full = 1;
    while (full < 40 && serviceDispatchIn(&out, 3, descB, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In }, .buffers = { { (void*)(uintptr_t)descB, 0x28 } }) == 0) ++full;
    CHECK(full == 32, "32 buffers at once (%d)", full);
    CHECK(serviceDispatchOut(&out, 11, flushed) == 0, "FlushAudioOutBuffers");
    const struct { u32 sample_rate, channel_count; u64 aruid; } in44 = {44100, 2u << 16, 0x100};
    Service out2;
    CHECK(serviceDispatchInOut(&mgr, 1, in44, o,
                               .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In, SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
                               .buffers = { { (void*)(uintptr_t)in_name, 0x100 }, { (void*)(uintptr_t)out_name, 0x100 } },
                               .in_send_pid = true, .in_num_handles = 1, .in_handles = { self },
                               .out_num_objects = 1, .out_objects = &out2) == (153u | 3u << 9), "OpenAudioOut at 44100 Hz: invalid sample rate");
    // six channels: mixed to two
    const struct { u32 sample_rate, channel_count; u64 aruid; } in6 = {48000, 6, 0x100};
    CHECK(serviceDispatchInOut(&mgr, 1, in6, o,
                               .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In, SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
                               .buffers = { { (void*)(uintptr_t)in_name, 0x100 }, { (void*)(uintptr_t)out_name, 0x100 } },
                               .in_send_pid = true, .in_num_handles = 1, .in_handles = { self },
                               .out_num_objects = 1, .out_objects = &out2) == 0 && o.channel_count == 6, "OpenAudioOut with 6 channels (%u)", o.channel_count);
    for (int i = 0; i < 240; ++i) for (int k = 0; k < 6; ++k) bufA[6 * (i % 120) + k] = (s16)((k + 1) * 1000);
    nx_write(dataB, bufA, 120 * 12);
    nx_write(dataB + 120 * 12, bufA, 120 * 12);
    const u64 d6[5] = {0, dataB, 0x1000, 240 * 12, 0};
    nx_write(descB, d6, sizeof d6);
    CHECK(serviceDispatchIn(&out2, 3, descB, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In }, .buffers = { { (void*)(uintptr_t)descB, 0x28 } }) == 0 && serviceDispatch(&out2, 1) == 0, "append and start");
    nx_audio_take(captured, sizeof captured / sizeof captured[0]);
    nx_advance_ms(5);
    nx_audio_take(captured, sizeof captured / sizeof captured[0]);
    // left 1000 + 0.707 * 3000 + 0.251 * 4000 + 0.707 * 5000, right 2000 + ... + 0.707 * 6000
    CHECK(captured[0] == 7660 && captured[1] == 9367 && captured[478] == 7660, "mixed to two (%d %d %d)", captured[0], captured[1], captured[478]);
    CHECK(serviceDispatchOut(&out2, 5, n, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out }, .buffers = { { (void*)(uintptr_t)relbuf, sizeof rel } }) == 0 && n == 1, "released after 240 frames");
    printf("audout: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
