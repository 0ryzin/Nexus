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
    virtual size_t Held() const { return 0; }      // pictures that threads still work on, or that wait for a later call
    virtual void Finished(std::vector<Decoded>&) {} // those of them that are done
    virtual void Reset() = 0;
    virtual void Hurry(bool) {}   // pictures that no other needs may be left out, from the next frame on
    virtual u64 LeftOut() const { return 0; }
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
    size_t Held() const override { return d.Held(); }
    void Finished(std::vector<Decoded>& out) override { std::vector<Av1Picture> p; d.TakeFinished(p); Take(p, out); }
    void Reset() override { d.Reset(); }
    void Hurry(bool on) override { d.Hurry(on); }
    u64 LeftOut() const override { return d.LeftOut(); }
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
    hand_ = std::thread([this] { Hand(); });
}
Movie::~Movie() {
    { std::lock_guard<std::mutex> g(m_); stop_ = true; }
    cv_.notify_all();
    thread_.join();
    hand_.join();
}
void Movie::SetShape(const Shape& s) {
    { std::lock_guard<std::mutex> g(m_); if (shape_ == s) return; shape_ = s; }
    cv_.notify_all();
}
void Movie::Submit(std::vector<u8> data, u64 time, bool last) {
    {
        std::lock_guard<std::mutex> g(m_);
        ++submits_;
        waited_ += in_.size() + made_.size() + out_.size();
        bytes_ += data.size();
        in_.push_back({std::move(data), time, last});
    }
    cv_.notify_all();
}
size_t Movie::Waiting() const { std::lock_guard<std::mutex> g(m_); return in_.size(); }
const Movie::Shot* Movie::Next() const { std::lock_guard<std::mutex> g(m_); return out_.empty() ? nullptr : &out_.front(); } // (a deque's front stays where it is)
void Movie::Pop() {
    { std::lock_guard<std::mutex> g(m_); if (!out_.empty()) out_.pop_front(); }
    cv_.notify_all();
}
void Movie::Clock(i64 at) { std::lock_guard<std::mutex> g(m_); clock_ = at; }
void Movie::Flush() {
    std::vector<u32> images;
    {
        std::lock_guard<std::mutex> g(m_);
        for (const Shot& s : out_) images.push_back(s.image);
        in_.clear();
        made_.clear();
        out_.clear();
        clock_ = 0;
        ++turn_;
    }
    if (back_ && !images.empty()) back_(images);
    cv_.notify_all();
}
void Movie::Into(std::function<bool(Shot&)> place, std::function<void(const std::vector<u32>&)> back) {
    std::lock_guard<std::mutex> g(m_);
    place_ = std::move(place);
    back_ = std::move(back);
}
void Movie::Images() { { std::lock_guard<std::mutex> g(m_); ++images_; } cv_.notify_all(); }
void Movie::Without(u32 image) {
    std::lock_guard<std::mutex> g(m_);
    if (place_) std::erase_if(out_, [image](const Shot& s) { return s.image == image; });
}
Movie::Told Movie::Tell() {
    std::lock_guard<std::mutex> g(m_);
    Told t = told_;
    t.average_ms = told_.pictures ? total_ms_ / static_cast<double>(told_.pictures) : 0;
    if (submits_) { t.waiting = static_cast<double>(waited_) / static_cast<double>(submits_); t.kib = static_cast<double>(bytes_) / 1024 / static_cast<double>(submits_); }
    told_.error.clear();
    return t;
}

std::shared_ptr<std::vector<u8>> Movie::Room(size_t bytes) { // (new memory for each picture cost as much as the picture)
    for (auto& r : rooms_) if (r.use_count() == 1) { r->resize(bytes); return r; }
    rooms_.push_back(std::make_shared<std::vector<u8>>(bytes));
    return rooms_.back();
}
struct Movie::Item {
    Decoded picture;
    bool there = false; // else the picture before once more
    bool end = false;   // nothing: the one before was the last
    u64 time = 0;
    bool last = false;
    Shape shape;
};
Movie::Shot Movie::Shape_(const Decoded& d, const Shape& s) {
    Shot o;
    o.time = d.time;
    o.shape = s;
    o.width = std::min(d.width, s.width);
    o.height = std::min(d.height, s.height);
    const int down = static_cast<int>(d.bits) - 8;
    const bool wide = d.bits > 8;
    auto luma = Room(s.pitch * o.height);
    if (s.format == Format::Nv12) {
        for (u32 y = 0; y < o.height; ++y) {
            u8* const to = luma->data() + s.pitch * y;
            const u8* const from = d.plane[0] + d.stride[0] * y;
            if (wide) Row<u16>(from, o.width, down, to); else Row<u8>(from, o.width, 0, to);
        }
        const u32 cw = (o.width + 1) / 2, ch = (o.height + 1) / 2;
        auto chroma = Room(s.pitch * ch);
        if (d.mono) std::fill(chroma->begin(), chroma->end(), u8{128});
        else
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
        // The next frame is begun as soon as it is there, while threads still work on those before it, and each picture is given out as
        // soon as it is done. (To wait for all of them when nothing else was there yet made it one picture at a time for a program
        // that hands over a frame for each picture it shows.)
        const auto something = [&] { return stop_ || turn != turn_ || (!in_.empty() && out_.size() + made_.size() < kAhead && shape_.width); };
        std::vector<Decoded> pictures;
        while (!something()) {
            if (!codec_->Held()) { cv_.wait(g); continue; }
            cv_.wait_for(g, std::chrono::microseconds(500));
            if (something()) break;
            codec_->Finished(pictures);
            if (!pictures.empty()) break;
        }
        if (stop_) return;
        if (turn != turn_) { turn = turn_; g.unlock(); pictures.clear(); codec_->Reset(); g.lock(); continue; }
        Piece p;
        const bool fresh = pictures.empty();
        if (fresh) { p = std::move(in_.front()); in_.pop_front(); }
        const Shape shape = shape_;
        const i64 due = clock_;
        g.unlock();
        // A frame whose time has come before it is even begun: the film has fallen behind (Ocarina of Time's title film came at 35 of 60
        // pictures a second, ever later than its sound).
        codec_->Hurry(due && fresh && std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() > due + static_cast<i64>(p.time));
        const auto start = std::chrono::steady_clock::now();
        std::string error;
        if (!p.data.empty()) { const Work::Timer timer(Work::Films, p.data.size()); error = codec_->Decode(p.data, p.time, pictures); }
        if (p.last) codec_->End(pictures); else if (fresh) codec_->Finished(pictures);
        std::vector<Item> items;
        for (Decoded& d : pictures) if (d.width && d.height && d.plane[0]) { Item n; n.time = d.time; n.picture = std::move(d); n.there = true; n.shape = shape; items.push_back(std::move(n)); }
        pictures.clear();
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        g.lock();
        if (stop_) return;
        if (turn != turn_) continue;
        if (!error.empty() && told_.error.empty()) told_.error = error;
        if (!p.data.empty()) { total_ms_ += ms; told_.longest_ms = std::max(told_.longest_ms, ms); }
        told_.pictures += items.size();
        told_.left_out = codec_->LeftOut();
        if (!error.empty() && items.empty()) { Item n; n.time = p.time; n.shape = shape; items.push_back(std::move(n)); } // the picture before stays: the program counts on one for each frame
        if (p.last && items.empty()) { Item n; n.end = true; n.time = p.time; n.shape = shape; items.push_back(std::move(n)); }
        if (p.last) items.back().last = true;
        for (Item& n : items) made_.push_back(std::make_unique<Item>(std::move(n)));
        cv_.notify_all();
    }
}

void Movie::Hand() {
    std::unique_lock<std::mutex> g(m_);
    Shot before; // shown again when a frame cannot be decoded
    for (;;) {
        cv_.wait(g, [&] { return stop_ || !made_.empty(); });
        if (stop_) return;
        const u64 turn = turn_;
        Item n = std::move(*made_.front());
        made_.pop_front();
        if (n.end && !out_.empty()) { out_.back().last = true; continue; }
        g.unlock();
        Shot s;
        if (n.there) s = Shape_(n.picture, n.shape);
        else {
            s = before;
            s.time = n.end ? std::max(n.time, before.time) : n.time;
            s.shape = n.shape;
            s.image = 0;
            if (!s.luma || !(before.shape == n.shape)) { s.width = n.shape.width; s.height = n.shape.height; s.luma.reset(); s.chroma.reset(); } // (none: black)
        }
        n.picture = {};
        s.last = n.last;
        before = s;
        g.lock();
        bool placed = !place_;
        while (!placed && !stop_ && turn == turn_) { // (an image that comes between the question and the wait: Images takes the lock)
            const u64 asked = images_;
            g.unlock();
            placed = place_(s);
            g.lock();
            if (!placed) cv_.wait(g, [&] { return stop_ || turn != turn_ || images_ != asked; });
        }
        if (stop_) return;
        if (turn != turn_) {
            before = {};
            if (placed && back_) { g.unlock(); back_({s.image}); g.lock(); }
            continue;
        }
        if (place_) { s.luma.reset(); s.chroma.reset(); }
        out_.push_back(std::move(s));
        cv_.notify_all();
    }
}

} // namespace nexus::video
