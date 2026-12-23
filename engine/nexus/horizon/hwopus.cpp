// SPDX-License-Identifier: GPL-3.0-or-later
// hwopus, the Opus decoder service (the console decodes on its audio processor): decoders for one stream
// (mono or stereo) and for several streams with a channel mapping. Command numbers, argument layouts and
// the packet header as libnx's client sends them (services/hwopus.c; ISC licence, read, not copied);
// commands 4-9 of both interfaces, which libnx does not use, and the result codes from Lichii's service
// tables. Decoding is done by libopus (third_party/opus, BSD), in host memory: the work buffer the
// program lends is held for as long as the decoder lives, as on the console, but not used. Original NEXUS code.
#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>
#include <vector>

#include "horizon/services.h"
#include "horizon/table_service.h"
#include "kernel/kernel.h"
#include "opus.h"
#include "opus_multistream.h"

namespace nexus::horizon {
namespace {
constexpr kernel::Result Code(u32 description) { return kernel::Result{111 | description << 9}; } // module 111: hwopus
constexpr u32 kHeaderBytes = 8;
constexpr u32 kMaxFrames = 1920, kMaxLargeFrames = 5760; // 40 ms and 120 ms at 48 kHz
constexpr u32 kMaxPacketBytes = 1536;

struct Params {
    i32 rate = 0, channels = 0, streams = 1, coupled = 0;
    bool large = false, multi = false;
    u8 mapping[256] = {};
};
kernel::Result Check(const Params& p) {
    if (p.rate != 48000 && p.rate != 24000 && p.rate != 16000 && p.rate != 12000 && p.rate != 8000) return Code(1001);
    if (p.channels < 1 || p.channels > (p.multi ? 255 : 2)) return Code(1002);
    if (p.multi && (p.streams < 1 || p.coupled < 0 || p.coupled > p.streams || p.streams + p.coupled > 255)) return Code(1002);
    return kernel::result::Success;
}
// The memory the program lends: enough for the decoder's state, one packet a stream and one frame.
u32 WorkBytes(const Params& p) {
    const u32 state = static_cast<u32>(p.multi ? opus_multistream_decoder_get_size(p.streams, p.coupled) : opus_decoder_get_size(p.channels));
    const u32 frame = (p.large ? kMaxLargeFrames : kMaxFrames) * static_cast<u32>(p.channels) * 2 / (48000 / static_cast<u32>(p.rate));
    auto up = [](u32 v) { return (v + 63) & ~63u; };
    return up(state) + up(frame) + kMaxPacketBytes * static_cast<u32>(p.streams);
}
kernel::Result FromOpus(int e) {
    switch (e) {
    case OPUS_BAD_ARG: return Code(2);
    case OPUS_BUFFER_TOO_SMALL: return Code(3);
    case OPUS_INVALID_PACKET: return Code(17);
    case OPUS_UNIMPLEMENTED: return Code(5);
    case OPUS_INVALID_STATE: return Code(6);
    case OPUS_ALLOC_FAIL: return Code(7);
    default: return Code(4); // OPUS_INTERNAL_ERROR
    }
}
u32 BigEndian(const u8* p) { return u32{p[0]} << 24 | u32{p[1]} << 16 | u32{p[2]} << 8 | p[3]; }

struct Decoder {
    Params p;
    OpusDecoder* one = nullptr;
    OpusMSDecoder* many = nullptr;
    kernel::ObjectPtr work; // the lent memory stays lent until the decoder is closed
    ~Decoder() {
        if (one) opus_decoder_destroy(one);
        if (many) opus_multistream_decoder_destroy(many);
    }
    int Open() {
        int e = OPUS_OK;
        if (p.multi) many = opus_multistream_decoder_create(p.rate, p.channels, p.streams, p.coupled, p.mapping, &e);
        else one = opus_decoder_create(p.rate, p.channels, &e);
        return e;
    }
    void Reset() { if (one) opus_decoder_ctl(one, OPUS_RESET_STATE); else opus_multistream_decoder_ctl(many, OPUS_RESET_STATE); }
    u32 FinalRange() {
        opus_uint32 r = 0;
        if (one) opus_decoder_ctl(one, OPUS_GET_FINAL_RANGE(&r)); else opus_multistream_decoder_ctl(many, OPUS_GET_FINAL_RANGE(&r));
        return r;
    }
    int Decode(const u8* packet, u32 bytes, i16* pcm, int frames) {
        return one ? opus_decode(one, packet, static_cast<opus_int32>(bytes), pcm, frames, 0)
                   : opus_multistream_decode(many, packet, static_cast<opus_int32>(bytes), pcm, frames, 0);
    }
};

HandlerStatus Fail(CmifContext& c, kernel::Result r) { c.result = r; return kReplied; }

// The packet is an 8-byte big-endian header (the packet's size, the encoder's final range or 0) and the packet.
TableService::Fn Decode(std::shared_ptr<Decoder> d, bool multi, bool timed, bool may_reset) {
    return [=](CmifContext& c) {
        if (multi != d->p.multi) return Fail(c, Code(6));
        u8 reset = 0;
        if (may_reset && !c.In(0, reset)) return c.Gap("hwopus: DecodeInterleaved without its reset flag");
        std::vector<u8> in;
        if (!c.ReadInBuffer(0, in, true)) return c.Gap("hwopus: DecodeInterleaved: the packet cannot be read");
        if (in.size() < kHeaderBytes) return Fail(c, Code(8));
        const u32 bytes = BigEndian(in.data()), range = BigEndian(in.data() + 4);
        if (bytes > in.size() - kHeaderBytes) return Fail(c, Code(8));
        if (!bytes) return Fail(c, Code(17)); // (libopus itself would take "no packet" as a lost one)
        const u64 room = c.request.b.empty() ? 0 : c.request.b[0].size;
        const int frames = static_cast<int>(std::min<u64>(room / (2 * static_cast<u32>(d->p.channels)), kMaxLargeFrames));
        if (!frames) return Fail(c, Code(3));
        if (reset) d->Reset();
        std::vector<i16> pcm(static_cast<size_t>(frames) * static_cast<u32>(d->p.channels));
        const auto t0 = std::chrono::steady_clock::now();
        const int n = d->Decode(in.data() + kHeaderBytes, bytes, pcm.data(), frames);
        const u64 us = static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
        if (n < 0) return Fail(c, FromOpus(n));
        if (range && d->FinalRange() != range) return Fail(c, Code(17)); // decoded to something else than was encoded
        size_t w = 0;
        if (!c.WriteOutBuffer(0, pcm.data(), static_cast<size_t>(n) * static_cast<u32>(d->p.channels) * 2, &w)) return c.Gap("hwopus: DecodeInterleaved: the samples cannot be written");
        c.Out<u32>(kHeaderBytes + bytes);
        c.Out<i32>(n);
        if (timed) c.Out<u64>(us);
        return kReplied;
    };
}

std::shared_ptr<kernel::ServiceObject> MakeDecoder(std::shared_ptr<Decoder> d) {
    auto s = std::make_shared<TableService>("IHardwareOpusDecoder");
    // SetContext (1, 3) loads a decoder state in the console library's own memory layout: a gap
    s->On(0, Decode(d, false, false, false)).On(2, Decode(d, true, false, false));
    s->On(4, Decode(d, false, true, false)).On(5, Decode(d, true, true, false));
    s->On(6, Decode(d, false, true, true)).On(7, Decode(d, true, true, true));
    s->On(8, Decode(d, false, true, true)).On(9, Decode(d, true, true, true));
    return s;
}

bool ReadParams(CmifContext& c, bool multi, bool ex, Params& p) {
    p.multi = multi;
    u8 large = 0;
    if (!multi) {
        if (!c.In(0, p.rate) || !c.In(4, p.channels) || (ex && !c.In(8, large))) return false;
        p.streams = 1;
        p.coupled = p.channels == 2;
    } else {
        std::vector<u8> b;
        const size_t mapping = ex ? 0x18 : 0x10;
        if (!c.ReadInBuffer(0, b) || b.size() < mapping + sizeof p.mapping) return false;
        std::memcpy(&p.rate, b.data(), 4);
        std::memcpy(&p.channels, b.data() + 4, 4);
        std::memcpy(&p.streams, b.data() + 8, 4);
        std::memcpy(&p.coupled, b.data() + 12, 4);
        if (ex) large = b[0x10];
        std::memcpy(p.mapping, b.data() + mapping, sizeof p.mapping);
    }
    p.large = large != 0;
    return true;
}
TableService::Fn WorkSize(bool multi, bool ex) {
    return [=](CmifContext& c) {
        Params p;
        if (!ReadParams(c, multi, ex, p)) return c.Gap("hwopus: GetWorkBufferSize without its parameters");
        if (const kernel::Result r = Check(p); r != kernel::result::Success) return Fail(c, r);
        c.Out<u32>(WorkBytes(p));
        return kReplied;
    };
}
TableService::Fn Open(bool multi, bool ex) {
    return [=](CmifContext& c) {
        auto d = std::make_shared<Decoder>();
        if (!ReadParams(c, multi, ex, d->p) || c.in_copy.empty() || !c.in_copy[0]) return c.Gap("hwopus: OpenHardwareOpusDecoder without its parameters or work buffer");
        if (const kernel::Result r = Check(d->p); r != kernel::result::Success) return Fail(c, r);
        if (const int e = d->Open(); e != OPUS_OK) return Fail(c, FromOpus(e));
        d->work = c.in_copy[0];
        c.out_objects.push_back(MakeDecoder(d));
        return kReplied;
    };
}
} // namespace

std::shared_ptr<kernel::ServiceObject> MakeHwopus() {
    auto s = std::make_shared<TableService>("hwopus");
    s->On(0, Open(false, false)).On(1, WorkSize(false, false)).On(2, Open(true, false)).On(3, WorkSize(true, false));
    s->On(4, Open(false, true)).On(5, WorkSize(false, true)).On(6, Open(true, true)).On(7, WorkSize(true, true));
    s->On(8, WorkSize(false, true)).On(9, WorkSize(true, true));
    return s;
}

} // namespace nexus::horizon
