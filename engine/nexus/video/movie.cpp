// SPDX-License-Identifier: GPL-3.0-or-later
#include "common/work.h"
#include "video/movie.h"

#include <algorithm>
#include <chrono>
#include <cstring>

#include "video/av1.h"
#include "video/h264_stream.h"
#include "video/vp9_stream.h"

namespace nexus::video {

struct Movie::Decoded {
    u32 width = 0, height = 0, bits = 8, sub_x = 1, sub_y = 1, matrix = 2;
    bool mono = false, full = false;
    const u8* plane[3] = {};
    size_t stride[3] = {}; // bytes
    u64 time = 0;
    std::shared_ptr<const void> keep;
};
struct Movie::Codec {
    virtual ~Codec() = default;
    virtual std::string Decode(const std::vector<u8>& d, u64 time, std::vector<Decoded>& out) = 0;
    virtual void End(std::vector<Decoded>&) {}  // no more frames
    virtual void Idle(std::vector<Decoded>&) {} // no more for now: what is finished but for a later call
    virtual void Reset() = 0;
};

struct Movie::Av1 final : Codec {
    Av1Decoder d;
    Av1() { d.SetAhead(true); }
    std::string Decode(const std::vector<u8>& b, u64 time, std::vector<Decoded>& out) override {
        std::vector<Av1Picture> p;
        std::string e = d.Decode(b.data(), b.size(), p, time);
        Take(p, out);
        return e;
    }
    void Take(std::vector<Av1Picture>& p, std::vector<Decoded>& out) {
        for (Av1Picture& q : p) {
            Decoded o;
            o.width = q.width; o.height = q.height; o.bits = q.bit_depth; o.sub_x = q.sub_x; o.sub_y = q.sub_y; o.mono = q.mono; o.full = q.full_range; o.matrix = q.matrix; o.time = q.tag;
            for (int k = 0; k < 3; ++k) { o.plane[k] = q.plane[k]; o.stride[k] = q.stride[k]; }
            o.keep = std::move(q.keep);
            out.push_back(std::move(o));
        }
    }
    void End(std::vector<Decoded>& out) override { std::vector<Av1Picture> p; d.Drain(p); Take(p, out); }
    void Idle(std::vector<Decoded>& out) override { End(out); }
    void Reset() override { d.Reset(); }
};
struct Movie::Vp9 final : Codec {
    std::unique_ptr<Vp9Stream> d = std::make_unique<Vp9Stream>();
    std::string Decode(const std::vector<u8>& b, u64 time, std::vector<Decoded>& out) override {
        std::string e = d->Packet(b.data(), b.size());
        for (const auto& q : d->shown) {
            Decoded o;
            o.width = q->width; o.height = q->height; o.time = time;
            for (int k = 0; k < 3; ++k) { o.plane[k] = q->plane[k].data(); o.stride[k] = q->stride(k); }
            o.keep = q;
            out.push_back(std::move(o));
        }
        d->shown.clear();
        return e;
    }
    void Reset() override { d = std::make_unique<Vp9Stream>(); }
};
struct Movie::H264 final : Codec {
    std::unique_ptr<H264Stream> d = std::make_unique<H264Stream>();
    std::vector<H264Stream::Out> wait; // not shown yet: their order is known when enough have come
    std::vector<u64> times;
    void Give(size_t keep, std::vector<Decoded>& out) {
        while (wait.size() > keep || (!wait.empty() && wait.front().period != wait.back().period)) {
            const auto q = wait.front();
            wait.erase(wait.begin());
            Decoded o;
            o.width = std::min(d->crop_w, q.picture->mb_width * 16); o.height = std::min(d->crop_h, q.picture->mb_height * 16);
            const auto first = std::min_element(times.begin(), times.end());
            if (first != times.end()) { o.time = *first; times.erase(first); }
            for (int k = 0; k < 3; ++k) { o.plane[k] = q.picture->plane[k].data(); o.stride[k] = q.picture->stride(k); }
            o.keep = q.picture;
            out.push_back(std::move(o));
        }
    }
    std::string Decode(const std::vector<u8>& b, u64 time, std::vector<Decoded>& out) override {
        std::string e = d->Decode(b);
        for (auto& p : d->pictures) {
            times.push_back(time);
            wait.insert(std::upper_bound(wait.begin(), wait.end(), p, [](const auto& a, const auto& c) { return a.period != c.period ? a.period < c.period : a.poc < c.poc; }), p);
        }
        d->pictures.clear();
        Give(d->Depth(), out);
        return e;
    }
    void End(std::vector<Decoded>& out) override { Give(0, out); }
    void Reset() override { d = std::make_unique<H264Stream>(); wait.clear(); times.clear(); }
};

namespace {
bool Has(const std::string& s, const char* what) { return s.find(what) != std::string::npos; }

// One plane's rows into bytes.
template <class P> void Row(const u8* from, u32 n, int down, u8* to) {
    const P* const s = reinterpret_cast<const P*>(from);
    if constexpr (sizeof(P) == 1) std::memcpy(to, s, n);
    else { const int half = 1 << down >> 1; for (u32 x = 0; x < n; ++x) to[x] = static_cast<u8>(std::min(255, (s[x] + half) >> down)); }
}
template <class P> void Pairs(const u8* u, const u8* v, u32 n, int step, int down, u8* to) {
    const P* const a = reinterpret_cast<const P*>(u);
    const P* const b = reinterpret_cast<const P*>(v);
    if (sizeof(P) == 1 && step == 1) { for (u32 x = 0; x < n; ++x) { to[2 * x] = static_cast<u8>(a[x]); to[2 * x + 1] = static_cast<u8>(b[x]); } return; }
    const int half = 1 << down >> 1;
    for (u32 x = 0; x < n; ++x) { to[2 * x] = static_cast<u8>(std::min(255, (a[x * static_cast<u32>(step)] + half) >> down)); to[2 * x + 1] = static_cast<u8>(std::min(255, (b[x * static_cast<u32>(step)] + half) >> down)); }
}
} // namespace

bool Movie::Knows(const std::string& c) { return Has(c, "av1") || Has(c, "av01") || Has(c, "vp9") || Has(c, "avc") || Has(c, "264"); }

Movie::Movie(const std::string& c) {
    if (Has(c, "av1") || Has(c, "av01")) codec_ = std::make_unique<Av1>();
    else if (Has(c, "vp9")) codec_ = std::make_unique<Vp9>();
    else codec_ = std::make_unique<H264>();
    told_.kind = c;
    thread_ = std::thread([this] { Work(); });
}
Movie::~Movie() {
    { std::lock_guard<std::mutex> g(m_); stop_ = true; }
    cv_.notify_all();
    thread_.join();
}
void Movie::SetShape(const Shape& s) {
    { std::lock_guard<std::mutex> g(m_); if (shape_ == s) return; shape_ = s; }
    cv_.notify_all();
}
void Movie::Submit(std::vector<u8> data, u64 time, bool last) {
    { std::lock_guard<std::mutex> g(m_); in_.push_back({std::move(data), time, last}); }
    cv_.notify_all();
}
size_t Movie::Waiting() const { std::lock_guard<std::mutex> g(m_); return in_.size(); }
const Movie::Shot* Movie::Next() const { std::lock_guard<std::mutex> g(m_); return out_.empty() ? nullptr : &out_.front(); } // (a deque's front stays where it is)
void Movie::Pop() {
    { std::lock_guard<std::mutex> g(m_); if (!out_.empty()) out_.pop_front(); }
    cv_.notify_all();
}
void Movie::Flush() {
    { std::lock_guard<std::mutex> g(m_); in_.clear(); out_.clear(); ++turn_; }
    cv_.notify_all();
}
Movie::Told Movie::Tell() {
    std::lock_guard<std::mutex> g(m_);
    Told t = told_;
    t.average_ms = told_.pictures ? total_ms_ / static_cast<double>(told_.pictures) : 0;
    told_.error.clear();
    return t;
}

Movie::Shot Movie::Shape_(const Decoded& d, const Shape& s) const {
    Shot o;
    o.time = d.time;
    o.shape = s;
    o.width = std::min(d.width, s.width);
    o.height = std::min(d.height, s.height);
    const int down = static_cast<int>(d.bits) - 8;
    const bool wide = d.bits > 8;
    auto luma = std::make_shared<std::vector<u8>>(s.pitch * o.height);
    if (s.format == Format::Nv12) {
        for (u32 y = 0; y < o.height; ++y) {
            u8* const to = luma->data() + s.pitch * y;
            const u8* const from = d.plane[0] + d.stride[0] * y;
            if (wide) Row<u16>(from, o.width, down, to); else Row<u8>(from, o.width, 0, to);
        }
        const u32 cw = (o.width + 1) / 2, ch = (o.height + 1) / 2;
        auto chroma = std::make_shared<std::vector<u8>>(s.pitch * ch, u8{128});
        if (!d.mono)
            for (u32 y = 0; y < ch; ++y) {
                const size_t row = std::min<size_t>(size_t{y} << (d.sub_y ? 0 : 1), (d.height - 1) >> d.sub_y);
                const u32 n = std::min(cw, static_cast<u32>(s.pitch / 2));
                const int step = d.sub_x ? 1 : 2;
                if (wide) Pairs<u16>(d.plane[1] + d.stride[1] * row, d.plane[2] + d.stride[2] * row, n, step, down, chroma->data() + s.pitch * y);
                else Pairs<u8>(d.plane[1] + d.stride[1] * row, d.plane[2] + d.stride[2] * row, n, step, 0, chroma->data() + s.pitch * y);
            }
        o.chroma = std::move(chroma);
    } else {
        // to red, green and blue, by the film's matrix
        const bool hd = d.matrix == 1 || (d.matrix == 2 && d.height >= 720), uhd = d.matrix == 9;
        const double kr = uhd ? 0.2627 : hd ? 0.2126 : 0.299, kb = uhd ? 0.0593 : hd ? 0.0722 : 0.114, kg = 1 - kr - kb, ys = d.full ? 1 : 255.0 / 219, cs = d.full ? 1 : 255.0 / 224;
        const auto f = [](double v) { return static_cast<int>(v * 65536 + (v < 0 ? -0.5 : 0.5)); };
        const int cy = f(ys), rv = f(2 * (1 - kr) * cs), bu = f(2 * (1 - kb) * cs), gu = f(-2 * (1 - kb) * kb / kg * cs), gv = f(-2 * (1 - kr) * kr / kg * cs), low = d.full ? 0 : 16;
        const auto at = [&](int p, u32 x, u32 y) { const u8* const r = d.plane[p] + d.stride[p] * y; return wide ? (reinterpret_cast<const u16*>(r)[x] + (1 << down >> 1)) >> down : int{r[x]}; };
        for (u32 y = 0; y < o.height; ++y) {
            u8* const to = luma->data() + s.pitch * y;
            for (u32 x = 0; x < o.width; ++x) {
                const int l = (at(0, x, y) - low) * cy + 32768, u = d.mono ? 0 : at(1, x >> d.sub_x, y >> d.sub_y) - 128, v = d.mono ? 0 : at(2, x >> d.sub_x, y >> d.sub_y) - 128;
                const auto c = [](int q) { return static_cast<u8>(std::clamp(q >> 16, 0, 255)); };
                const u8 r = c(l + rv * v), g = c(l + gu * u + gv * v), b = c(l + bu * u);
                to[4 * x] = s.format == Format::Bgra ? b : r;
                to[4 * x + 1] = g;
                to[4 * x + 2] = s.format == Format::Bgra ? r : b;
                to[4 * x + 3] = 255;
            }
        }
    }
    o.luma = std::move(luma);
    return o;
}

void Movie::Work() {
    constexpr size_t kAhead = 6; // finished pictures that wait to be shown
    std::unique_lock<std::mutex> g(m_);
    u64 turn = 0;
    for (;;) {
        cv_.wait(g, [&] { return stop_ || turn != turn_ || (!in_.empty() && out_.size() < kAhead && shape_.width); });
        if (stop_) return;
        if (turn != turn_) { turn = turn_; g.unlock(); codec_->Reset(); g.lock(); continue; }
        const Piece p = std::move(in_.front());
        in_.pop_front();
        const Shape shape = shape_;
        const bool more = !in_.empty();
        g.unlock();
        const auto start = std::chrono::steady_clock::now();
        std::vector<Decoded> pictures;
        std::string error;
        if (!p.data.empty()) { const Work::Timer timer(Work::Films, p.data.size()); error = codec_->Decode(p.data, p.time, pictures); }
        if (p.last) codec_->End(pictures); else if (!more) codec_->Idle(pictures);
        std::vector<Shot> shots;
        for (const Decoded& d : pictures) if (d.width && d.height && d.plane[0]) shots.push_back(Shape_(d, shape));
        pictures.clear();
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        g.lock();
        if (stop_) return;
        if (turn != turn_) continue;
        if (!error.empty() && told_.error.empty()) told_.error = error;
        if (!p.data.empty()) { total_ms_ += ms; told_.longest_ms = std::max(told_.longest_ms, ms); }
        told_.pictures += shots.size();
        if (!error.empty() && shots.empty()) { // the picture before stays: the program counts on one for each frame
            Shot s = before_;
            s.time = p.time;
            s.shape = shape;
            if (!s.luma || !(before_.shape == shape)) { s.width = shape.width; s.height = shape.height; s.luma.reset(); s.chroma.reset(); } // (none: black)
            shots.push_back(std::move(s));
        }
        if (p.last && shots.empty()) {
            if (!out_.empty()) { out_.back().last = true; continue; }
            Shot s = before_;
            s.time = std::max(p.time, before_.time);
            s.shape = shape;
            if (!s.luma || !(before_.shape == shape)) { s.width = shape.width; s.height = shape.height; s.luma.reset(); s.chroma.reset(); }
            shots.push_back(std::move(s));
        }
        if (p.last && !shots.empty()) shots.back().last = true;
        for (Shot& s : shots) { before_ = s; before_.last = false; out_.push_back(std::move(s)); }
    }
}

} // namespace nexus::video
