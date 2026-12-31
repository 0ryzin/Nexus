// SPDX-License-Identifier: GPL-3.0-or-later
// AV1 films (main profile: 8 and 10 bits, 4:2:0 or grey; the other layouts are decoded too), as Switch 2 games bring them.
// Written from the AV1 Bitstream & Decoding Process Specification of the Alliance for Open Media, whose tables it uses
// (av1_tables.inc), and checked against the output of other decoders. No other decoder's source was used. Original NEXUS code.
//
// How it goes: the headers and the tiles of a picture are read and its samples put together by the calling thread and, for
// pictures of several tiles, helpers; the filters that come after (deblocking, CDEF, enlarging, restoration) go over the
// picture in rows of blocks on the helpers while the next picture is read already, which waits only for what it takes from there.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "common/types.h"

namespace nexus::video {

struct Av1Picture {
    u32 width = 0, height = 0;   // of the luma plane
    u32 bit_depth = 8;           // samples are bytes for 8, else 16-bit words
    bool mono = false;
    u32 sub_x = 1, sub_y = 1;    // chroma: halved this many times
    const u8* plane[3] = {};     // valid while this is kept
    u32 stride[3] = {};          // in bytes
    bool full_range = false;
    u32 matrix = 2, primaries = 2, transfer = 2;
    u64 tag = 0;                 // what Decode was given with its frame
    std::shared_ptr<const void> keep;
};

class Av1Decoder {
public:
    // helpers: threads besides the calling one (0: none; the default: by the processor)
    explicit Av1Decoder(int helpers = -1);
    ~Av1Decoder();
    Av1Decoder(const Av1Decoder&) = delete;
    Av1Decoder& operator=(const Av1Decoder&) = delete;

    // One temporal unit, or any run of OBUs. The pictures to show are added to `out`, finished. "" or what is wrong; the decoder goes on
    // with the next key frame then.
    std::string Decode(const u8* data, size_t size, std::vector<Av1Picture>& out, u64 tag = 0);
    // Pictures come one call later, so that their last filters run while the next frame is read already. Drain gives the last.
    void SetAhead(bool on);
    void Drain(std::vector<Av1Picture>& out);
    // With `ahead`: the pictures that are not given out yet, and those of them that are finished, without a wait for the others.
    size_t Held() const;
    void TakeFinished(std::vector<Av1Picture>& out);
    // In a hurry: a picture that no other refers to is not decoded, and the one shown before it comes in its place. How many were left out.
    void Hurry(bool on);
    u64 LeftOut() const;
    // Forgets everything (a jump within a film).
    void Reset();
    // Without film grain the picture is what references use (for tests; films want it).
    void SetGrain(bool on);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nexus::video
