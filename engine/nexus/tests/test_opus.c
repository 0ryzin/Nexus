// SPDX-License-Identifier: GPL-3.0-or-later
// hwopus through libnx's IPC client, with the argument layouts of libnx's hwopus.c (and Lichii's table for
// the commands libnx does not use). libopus's encoder makes the packets from tones; the samples must be the
// ones libopus's decoder gives here, and close to the tones. Kernel side: test_ipc_harness.cpp.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "opus.h"
#include "opus_multistream.h"
#include "switch/sf/service.h"
#include "switch/sf/tipc.h"

Handle nx_connect_sm(void);
u64 nx_buffer(void);
void nx_read(u64 addr, void* dst, size_t n);
void nx_write(u64 addr, const void* src, size_t n);
u32 nx_transfer_memory_at(u64 heap_offset, u64 size);

static int checks, failures;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
#define OPUS(d) (111u | (u32)(d) << 9)
#define GAP 0xF601u

static Service mgr;
static u64 in_at(void) { return nx_buffer() + 0x10000; }
static u64 out_at(void) { return nx_buffer() + 0x30000; }

typedef struct { s32 bytes, samples; u64 us; } Out;
static u32 pack(const u8* packet, u32 n, u32 range) { // the header and the packet, in guest memory
    u8 b[8] = {(u8)(n >> 24), (u8)(n >> 16), (u8)(n >> 8), (u8)n, (u8)(range >> 24), (u8)(range >> 16), (u8)(range >> 8), (u8)range};
    nx_write(in_at(), b, 8);
    nx_write(in_at() + 8, packet, n);
    return n + 8;
}
static Result decode(Service* s, u32 cmd, u32 in_size, u32 out_size, u8 reset, Out* o) {
    memset(o, 0, sizeof *o);
#define BUFFERS .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In, SfBufferAttr_HipcMapTransferAllowsNonSecure | SfBufferAttr_HipcMapAlias | SfBufferAttr_Out }, \
                .buffers = { { (void*)(uintptr_t)in_at(), in_size }, { (void*)(uintptr_t)out_at(), out_size } }
    if (cmd >= 6) return serviceDispatchInOut(s, cmd, reset, *o, BUFFERS);
    if (cmd >= 4) return serviceDispatchOut(s, cmd, *o, BUFFERS);
    struct { s32 bytes, samples; } old;
    Result r = serviceDispatchOut(s, cmd, old, BUFFERS);
    if (r == 0) { o->bytes = old.bytes; o->samples = old.samples; }
    return r;
}
static Result open_one(u32 cmd, s32 rate, s32 channels, Service* out) { // OpenHardwareOpusDecoder(Ex)
    u32 size = 0;
    Result r;
    Handle tm;
    if (cmd == 0) {
        const struct { s32 rate, channels; } q = {rate, channels};
        r = serviceDispatchInOut(&mgr, 1, q, size);
        if (r) return r;
        tm = nx_transfer_memory_at(0x100000, (size + 0xFFF) & ~0xFFFu);
        const struct { s32 rate, channels; u32 size; } in = {rate, channels, size};
        return serviceDispatchIn(&mgr, 0, in, .in_num_handles = 1, .in_handles = { tm }, .out_num_objects = 1, .out_objects = out);
    }
    const struct { s32 rate, channels; u8 large, pad[7]; } q = {rate, channels, 1, {0}};
    u32 small = 0;
    r = serviceDispatchInOut(&mgr, 8, q, size);
    const struct { s32 rate, channels; u8 large, pad[7]; } q2 = {rate, channels, 0, {0}};
    if (r == 0) r = serviceDispatchInOut(&mgr, 5, q2, small);
    CHECK(r || size > small, "larger frames need a larger work buffer (%u, %u)", size, small);
    if (r) return r;
    tm = nx_transfer_memory_at(0x100000, (size + 0xFFF) & ~0xFFFu);
    const struct { s32 rate, channels; u8 large, pad[7]; u32 size; } in = {rate, channels, 1, {0}, size};
    return serviceDispatchIn(&mgr, 4, in, .in_num_handles = 1, .in_handles = { tm }, .out_num_objects = 1, .out_objects = out);
}

static double tone(int ch, int k, double rate) { return 9000 * sin(2 * M_PI * (440 + 220 * ch) * k / rate); }
// share of the source tone's energy missing from channel ch of the last part, at the codec's delay
static double error_of(const s16* pcm, int n, int channels, int ch, double rate, int delay) {
    double e = 0, all = 0;
    for (int k = n / 2; k < n; ++k) { const double t = tone(ch, k - delay, rate), d = pcm[k * channels + ch] - t; e += d * d; all += t * t; }
    return e / all;
}

static void one_stream(u32 open_cmd, s32 rate, int channels, int app, int frame_ms, u32 cmd) {
    Service d;
    const int frame = rate / 1000 * frame_ms, frames = 1000 / frame_ms / 2;
    CHECK(open_one(open_cmd, rate, channels, &d) == 0, "open %d Hz, %d channels", rate, channels);
    int e = 0;
    OpusEncoder* enc = opus_encoder_create(rate, channels, app, &e);
    OpusDecoder* ref = opus_decoder_create(rate, channels, &e);
    opus_int32 delay = 0;
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(64000 * channels));
    opus_encoder_ctl(enc, OPUS_GET_LOOKAHEAD(&delay));
    s16 *src = malloc((size_t)(frame * channels) * 2), *want = malloc((size_t)(frame * channels) * 2), *all = malloc((size_t)(frame * frames * channels) * 2);
    int same = 1, sizes = 1;
    for (int f = 0; f < frames; ++f) {
        for (int k = 0; k < frame; ++k) for (int c = 0; c < channels; ++c) src[k * channels + c] = (s16)lrint(tone(c, f * frame + k, rate));
        u8 packet[4000];
        const int n = opus_encode(enc, src, frame, packet, sizeof packet);
        opus_uint32 range = 0;
        opus_encoder_ctl(enc, OPUS_GET_FINAL_RANGE(&range));
        Out o;
        const Result r = decode(&d, cmd, pack(packet, (u32)n, range), (u32)(frame * channels) * 2, 0, &o);
        sizes &= r == 0 && o.bytes == n + 8 && o.samples == frame;
        same &= opus_decode(ref, packet, n, want, frame, 0) == frame;
        s16* got = all + f * frame * channels;
        nx_read(out_at(), got, (size_t)(frame * channels) * 2);
        same &= memcmp(got, want, (size_t)(frame * channels) * 2) == 0;
    }
    CHECK(sizes, "every packet decodes, with its size and samples (%d Hz, %d channels, %d ms)", rate, channels, frame_ms);
    CHECK(same, "the samples are libopus's");
    if (app == OPUS_APPLICATION_AUDIO) for (int c = 0; c < channels; ++c) {
        const double err = error_of(all, frame * frames, channels, c, rate, delay);
        CHECK(err < 0.01, "channel %d is the tone that was encoded (error %.4f)", c, err);
    }
    free(src); free(want); free(all);
    opus_encoder_destroy(enc);
    opus_decoder_destroy(ref);
    serviceClose(&d);
}

static void refusals(void) {
    Service d;
    Out o;
    CHECK(open_one(0, 44100, 2, &d) == OPUS(1001) && open_one(0, 48000, 3, &d) == OPUS(1002) && open_one(0, 48000, 0, &d) == OPUS(1002), "44.1 kHz, 3 and 0 channels are refused");
    CHECK(open_one(0, 48000, 2, &d) == 0, "open");
    int e = 0;
    OpusEncoder* enc = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &e);
    s16 src[960 * 2], first[960 * 2], again[960 * 2];
    u8 packet[4000];
    for (int k = 0; k < 960 * 2; ++k) src[k] = (s16)lrint(tone(k & 1, k / 2, 48000));
    const int n = opus_encode(enc, src, 960, packet, sizeof packet);
    opus_uint32 range = 0;
    opus_encoder_ctl(enc, OPUS_GET_FINAL_RANGE(&range));
    u32 in = pack(packet, (u32)n, 0);
    CHECK(decode(&d, 6, in, 960 * 4, 0, &o) == 0 && o.samples == 960, "a final range of 0 is not checked");
    nx_read(out_at(), first, sizeof first);
    CHECK(decode(&d, 6, in, 960 * 4, 0, &o) == 0, "the same packet again");
    nx_read(out_at(), again, sizeof again);
    CHECK(memcmp(first, again, sizeof first) != 0, "carries on from the decoder's state");
    CHECK(decode(&d, 8, in, 960 * 4, 1, &o) == 0, "after a reset");
    nx_read(out_at(), again, sizeof again);
    CHECK(memcmp(first, again, sizeof first) == 0, "it is the first packet again");
    CHECK(decode(&d, 6, in, 959 * 4, 0, &o) == OPUS(3), "too little room for the samples");
    CHECK(decode(&d, 6, in - 1, 960 * 4, 0, &o) == OPUS(8) && decode(&d, 6, 7, 960 * 4, 0, &o) == OPUS(8), "a packet or header cut short");
    pack(packet, (u32)n, range ^ 1);
    CHECK(decode(&d, 6, in, 960 * 4, 1, &o) == OPUS(17), "a final range that does not match");
    const u8 bad[2] = {0xFF, 0xFF}; // 63 frames of 20 ms
    CHECK(decode(&d, 6, pack(bad, 2, 0), 960 * 4, 0, &o) == OPUS(17), "a malformed packet");
    CHECK(decode(&d, 6, pack(bad, 0, 0), 960 * 4, 0, &o) == OPUS(17), "an empty packet");
    CHECK(decode(&d, 7, in, 960 * 4, 0, &o) == OPUS(6), "the many-stream command on a one-stream decoder");
    CHECK(serviceDispatch(&d, 1, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In }, .buffers = { { (void*)(uintptr_t)in_at(), 64 } }) == GAP, "SetContext is a gap");
    opus_encoder_destroy(enc);
    serviceClose(&d);
}

static void many_streams(int ex) { // 5.1: four streams, two of them stereo
    struct { s32 rate, channels, streams, coupled; u8 mapping[256]; } st = {48000, 6, 0, 0, {0}};
    struct { s32 rate, channels, streams, coupled; u8 large, pad[7]; u8 mapping[256]; } sx;
    int e = 0, streams = 0, coupled = 0;
    unsigned char mapping[6];
    OpusMSEncoder* enc = opus_multistream_surround_encoder_create(48000, 6, 1, &streams, &coupled, mapping, OPUS_APPLICATION_AUDIO, &e);
    OpusMSDecoder* ref = opus_multistream_decoder_create(48000, 6, streams, coupled, mapping, &e);
    st.streams = streams;
    st.coupled = coupled;
    memcpy(st.mapping, mapping, 6);
    memcpy(&sx, &st, 16);
    sx.large = 0;
    memset(sx.pad, 0, 7);
    memcpy(sx.mapping, st.mapping, 256);
    const u64 at = nx_buffer() + 0x8000;
    if (ex) nx_write(at, &sx, sizeof sx); else nx_write(at, &st, sizeof st);
    const u32 psize = ex ? sizeof sx : sizeof st;
    u32 size = 0;
    CHECK(serviceDispatchOut(&mgr, ex ? 9 : 3, size, .buffer_attrs = { SfBufferAttr_HipcPointer | SfBufferAttr_In }, .buffers = { { (void*)(uintptr_t)at, psize } }) == 0 && size > 0x10000, "GetWorkBufferSizeForMultiStream (%x)", size);
    const Handle tm = nx_transfer_memory_at(0x100000, (size + 0xFFF) & ~0xFFFu);
    Service d;
    const u64 tsize = size;
    CHECK(serviceDispatchIn(&mgr, ex ? 6 : 2, tsize, .buffer_attrs = { SfBufferAttr_HipcPointer | SfBufferAttr_In }, .buffers = { { (void*)(uintptr_t)at, psize } },
                            .in_num_handles = 1, .in_handles = { tm }, .out_num_objects = 1, .out_objects = &d) == 0, "OpenHardwareOpusDecoderForMultiStream");
    static s16 src[960 * 6], want[960 * 6], got[960 * 6];
    int same = 1;
    for (int f = 0; f < 10; ++f) {
        for (int k = 0; k < 960; ++k) for (int c = 0; c < 6; ++c) src[k * 6 + c] = (s16)lrint(tone(c, f * 960 + k, 48000));
        u8 packet[4000];
        const int n = opus_multistream_encode(enc, src, 960, packet, sizeof packet);
        opus_uint32 range = 0;
        opus_multistream_encoder_ctl(enc, OPUS_GET_FINAL_RANGE(&range));
        Out o;
        same &= decode(&d, ex ? 9 : 7, pack(packet, (u32)n, range), sizeof got, 0, &o) == 0 && o.samples == 960 && o.bytes == n + 8;
        same &= opus_multistream_decode(ref, packet, n, want, 960, 0) == 960;
        nx_read(out_at(), got, sizeof got);
        same &= memcmp(got, want, sizeof got) == 0;
    }
    CHECK(same, "six channels, as libopus decodes them");
    Out o;
    CHECK(decode(&d, 6, 8, 64, 0, &o) == OPUS(6), "the one-stream command on a many-stream decoder");
    serviceClose(&d);
    st.coupled = streams + 1;
    nx_write(at, &st, sizeof st);
    CHECK(serviceDispatchOut(&mgr, 3, size, .buffer_attrs = { SfBufferAttr_HipcPointer | SfBufferAttr_In }, .buffers = { { (void*)(uintptr_t)at, sizeof st } }) == OPUS(1002), "more stereo streams than streams");
    opus_multistream_encoder_destroy(enc);
    opus_multistream_decoder_destroy(ref);
}

int nx_opus_tests(void) {
    TipcService sm;
    tipcCreate(&sm, nx_connect_sm());
    CHECK(tipcDispatch(&sm, 0, .in_send_pid = true) == 0, "sm RegisterClient");
    u64 name = 0;
    memcpy(&name, "hwopus", 6);
    Handle h = 0;
    CHECK(tipcDispatchIn(&sm, 1, name, .out_handle_attrs = { SfOutHandleAttr_HipcMove }, .out_handles = &h) == 0, "hwopus");
    serviceCreate(&mgr, h);
    one_stream(0, 48000, 2, OPUS_APPLICATION_AUDIO, 20, 6);
    one_stream(0, 48000, 1, OPUS_APPLICATION_AUDIO, 10, 0);
    one_stream(0, 24000, 2, OPUS_APPLICATION_AUDIO, 20, 4);
    one_stream(0, 16000, 1, OPUS_APPLICATION_VOIP, 20, 8); // speech coding (SILK)
    one_stream(4, 48000, 2, OPUS_APPLICATION_AUDIO, 60, 8); // three 20 ms frames in a packet
    refusals();
    many_streams(0);
    many_streams(1);
    serviceClose(&mgr);
    tipcClose(&sm);
    printf("hwopus: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
