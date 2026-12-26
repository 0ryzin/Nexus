// SPDX-License-Identifier: GPL-3.0-or-later
// A film as a program hands it over: compressed frames with their times go in, pictures in the shape of the program's images come
// out in the order they are shown. AV1, VP9 and H.264, all NEXUS's own decoders; the work is done on a thread of its own, ahead of time.
// Original NEXUS code.
#pragma once

#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "common/types.h"

namespace nexus::video {

class Movie {
public:
    enum class Format { Nv12, Bgra, Rgba };
    // Where the samples of an image are: rows of `pitch` bytes, for NV12 the chroma at `chroma`.
    struct Shape {
        Format format = Format::Nv12;
        u32 width = 0, height = 0;
        u64 pitch = 0, chroma = 0;
        bool operator==(const Shape&) const = default;
    };
    struct Shot {
        u64 time = 0;
        u32 width = 0, height = 0;                     // of the picture, not more than the shape's
        bool last = false;
        Shape shape;
        std::shared_ptr<const std::vector<u8>> luma, chroma; // rows as in the shape (chroma only for NV12)
    };
    static bool Knows(const std::string& codec); // "video/av1", "video/vp9", "video/avc" ...

    explicit Movie(const std::string& codec);
    ~Movie();
    Movie(const Movie&) = delete;
    Movie& operator=(const Movie&) = delete;

    void SetShape(const Shape& s); // nothing is decoded before it is known
    void Submit(std::vector<u8> data, u64 time, bool last);
    size_t Waiting() const;       // frames that are not decoded yet
    const Shot* Next() const;     // the next picture, if it is ready; valid until Pop, Flush
    void Pop();
    void Flush();                 // a jump: everything that waits is forgotten
    // What happened so far, for the report; an error is told once.
    struct Told { u64 pictures = 0; double average_ms = 0, longest_ms = 0; std::string error; std::string kind; };
    Told Tell();

private:
    struct Codec;
    struct Av1;
    struct Vp9;
    struct H264;
    struct Decoded; // a picture as a decoder has it
    struct Piece { std::vector<u8> data; u64 time = 0; bool last = false; };
    void Work();
    Shot Shape_(const Decoded& d, const Shape& s) const;
    std::unique_ptr<Codec> codec_;
    mutable std::mutex m_;
    std::condition_variable cv_;
    std::deque<Piece> in_;
    std::deque<Shot> out_;
    Shape shape_;
    Shot before_; // shown again when a frame cannot be decoded
    Told told_;
    double total_ms_ = 0;
    u64 turn_ = 0; // counts jumps
    bool stop_ = false;
    std::thread thread_;
};

} // namespace nexus::video
