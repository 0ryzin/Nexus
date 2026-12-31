// SPDX-License-Identifier: GPL-3.0-or-later
// The Switch 2's video decoder service (nn::codec::video behind nx2:gsv 902, 905, 906, 1002). This text is part of nx2.cpp.
// Commands and layouts are facts from Lichii's source (nx2_gsv.h) and its log of a game that plays a movie. Original NEXUS code.
//
// The programs hand over compressed frames (109) and get images back by a syncpoint of the service: one step for each picture
// that is in its image. AV1, VP9 and H.264 are decoded (video/movie.h). Of the others (VP8, H.265) every compressed frame gives a
// black picture with its time and size, and the report says so: a game that waits for the end of its movie goes on.

constexpr kernel::Result kDecoderBusy{111, 3603}, kNoPicture{111, 3604};

// An image a decoder writes: 16 words of a description; [1] the format (1, 4: NV12; 2, 5: BGRA; else RGBA), [2] width - 1 and height - 1.
// Rows one after the other; the size is that of blocks of 128 rows.
struct DecoderLayout {
    u32 width, height, format; // 0 NV12, 1 BGRA, 2 RGBA
    u64 pitch, chroma, size;
    explicit DecoderLayout(const std::array<u32, 16>& w) : width((w[2] & 0xFFFF) + 1), height((w[2] >> 16) + 1), format(w[1] == 1 || w[1] == 4 ? 0 : w[1] == 2 || w[1] == 5 ? 1 : 2) {
        const auto rows = [](u64 n) { return (n + 127) & ~u64{127}; };
        pitch = (u64{width} * (format ? 4 : 1) + 63) & ~u64{63};
        chroma = pitch * rows(height);
        size = chroma + (format ? 0 : pitch * rows((height + 1) / 2));
    }
    bool Sane(u32 count) const { return width <= 8192 && height <= 8192 && count <= 64 && size * count <= (u64{2} << 30); }
};

class VideoDecoder final : public TableService {
public:
    explicit VideoDecoder(StatePtr s) : TableService("nx2:vdecsvc"), s_(std::move(s)) {
        for (u32 cmd : {200u, 201u, 202u, 210u}) On(cmd, Ack()); // begun, with memory to work in
        On(3, [this](CmifContext& c) { // the event that says a compressed frame may be sent; its client clears it
            if (!ticking_) {
                ticking_ = true;
                c.kernel.AddHostTimer(19'200 * 4, [w = weak_from_this(), this, k = &c.kernel] { if (const auto alive = w.lock(); alive && running_) { Fill(*k); if (!ended_ && Waiting() < kRoom) k->SignalEvent(*ready_); } });
            }
            c.kernel.SignalEvent(*ready_);
            c.out_copy.push_back(ready_);
            return kReplied;
        });
        On(6, [this](CmifContext& c) { running_ = true; ended_ = stopped_ = clocked_ = false; c.kernel.SignalEvent(*ready_); return kReplied; });
        On(101, [this](CmifContext& c) { // {.., u32 width, height, rate}: the codec's name in a buffer
            std::vector<u8> name;
            c.ReadAutoBuffer(0, name);
            const std::string codec(name.begin(), std::find(name.begin(), name.end(), u8{0}));
            c.In(0, width_); c.In(4, height_);
            End(c.kernel);
            if (movie_) { movie_->Flush(); movie_.reset(); } // (its images come back)
            if (video::Movie::Knows(codec)) { movie_ = std::make_unique<video::Movie>(codec); movie_->Into([this](video::Movie::Shot& s) { return Place(s); }, [this](const std::vector<u32>& i) { TakeBack(i); }); if (s_->told.insert("video " + codec).second) c.kernel.Notice("a movie begins: " + codec + ", " + std::to_string(width_) + "x" + std::to_string(height_)); }
            else if (s_->told.insert("video " + codec).second)
                c.kernel.Notice("a movie (" + codec + ", " + std::to_string(width_) + "x" + std::to_string(height_) + ") is shown black: NEXUS does not decode this kind yet");
            return kReplied;
        });
        On(109, [this](CmifContext& c) { return Submit(c); });
        On(400, [this](CmifContext& c) { return Submit(c); }); // (with a second buffer about the frame)
        On(311, [this](CmifContext& c) { // an image for the next picture -> when the picture is in it
            u32 image = 0;
            if (!c.In(0, image) || !Decodes(image)) return Refuse(c, kInvalidHandle);
            return HandOut(c, image);
        });
        On(314, [this](CmifContext& c) { // {image, u32, the program's own fence}: the picture was used. (What waits for it was sent before.)
            u32 image = 0;
            if (!c.In(0, image)) return Refuse(c, kInvalidHandle);
            return HandOut(c, image);
        });
        On(212, [this](CmifContext& c) { u32 image = 0; c.In(0, image); if (movie_) movie_->Without(image); const std::lock_guard<std::mutex> g(images_lock_); std::erase_if(free_, [image](const Image& i) { return i.number == image; }); return kReplied; });
        On(213, [this](CmifContext& c) { // the next finished picture
            if (done_.empty()) return Refuse(c, kNoPicture);
            const Picture p = done_.front();
            done_.pop_front();
            const std::array<u32, 16> w = {p.image, p.width, p.height, p.width, p.height, 0, static_cast<u32>(p.time * 1000), static_cast<u32>(p.time * 1000 >> 32), p.last ? 1u : 0u};
            c.Out(w);
            return kReplied;
        });
        On(8, [this](CmifContext&) { Forget(); ended_ = clocked_ = false; return kReplied; });
        On(207, [this](CmifContext& c) { End(c.kernel); Forget(); running_ = ended_ = false; stopped_ = true; Release(); return kReplied; });
        On(115, [this](CmifContext&) { running_ = false; stopped_ = true; Release(); const std::lock_guard<std::mutex> g(images_lock_); free_.clear(); return kReplied; });
    }
    ~VideoDecoder() override { movie_.reset(); if (syncpoint_) { Release(); s_->gpu->syncpoints.Free(syncpoint_); } }

private:
    struct Picture { u32 image = 0, width = 0, height = 0; u64 time = 0; bool last = false; };
    struct Image { u32 number = 0; bool there = false; u64 at = 0; video::Movie::Shape shape; std::shared_ptr<mem::AddressSpace> memory; u64 bytes = 0; };
    static constexpr size_t kRoom = 24; // compressed frames that wait
    bool Decodes(u32 id) const { const auto i = s_->images.find(id); return i != s_->images.end() && i->second.decoder; }
    HandlerStatus Submit(CmifContext& c) { // {u64 time in us, u8 the last}: a compressed frame
        u64 time = 0;
        u8 last = 0;
        if (!c.In(0, time)) return c.Gap("a compressed frame without its time");
        c.In(8, last);
        if (Waiting() >= kRoom && !last) return Refuse(c, kDecoderBusy);
        std::vector<u8> data;
        c.ReadAutoBuffer(0, data);
        if (movie_) {
            memory_ = c.client.memory;
            for (const auto& [id, im] : s_->images) if (im.decoder) { movie_->SetShape(ShapeOf(DecoderLayout(im.preference))); break; }
            movie_->Submit(std::move(data), time, last != 0);
        } else if (data.empty() && last && !waiting_.empty()) waiting_.back().last = true;
        else waiting_.push_back({0, width_, height_, time, last != 0});
        ended_ = last != 0;
        Fill(c.kernel);
        c.Out<u64>(++submitted_);
        return kReplied;
    }
    HandlerStatus HandOut(CmifContext& c, u32 image) {
        if (!syncpoint_) {
            syncpoint_ = s_->gpu->syncpoints.Allocate();
            if (!syncpoint_) return c.Gap("no free syncpoint for a video decoder");
            handed_ = written_ = s_->gpu->syncpoints.Value(syncpoint_);
        }
        memory_ = c.client.memory;
        {
            Image i{image, false, 0, {}, memory_};
            if (const auto n = s_->images.find(image); n != s_->images.end() && n->second.decoder) {
                const DecoderLayout l(n->second.preference);
                i.shape = ShapeOf(l);
                i.bytes = l.size;
                if (const auto m = s_->memories.find(n->second.memory); m != s_->memories.end() && m->second.address) { i.there = true; i.at = m->second.address + n->second.offset; }
            }
            const std::lock_guard<std::mutex> g(images_lock_);
            std::erase_if(free_, [image](const Image& o) { return o.number == image; });
            free_.push_back(std::move(i));
        }
        if (movie_) movie_->Images();
        const u32 value = ++handed_;
        // After its end images still come back: no picture will fill them, and what waits for them goes on. Before its start
        // they wait for the first pictures (Ocarina of Time hands them over first; taken away, its title film never began).
        if (stopped_) Release(); else if (running_) Fill(c.kernel);
        c.Out<u32>(~syncpoint_);
        c.Out<u32>(0);
        c.Out<u64>(value);
        return kReplied;
    }
    static video::Movie::Shape ShapeOf(const DecoderLayout& l) {
        using F = video::Movie::Format;
        return {l.format == 0 ? F::Nv12 : l.format == 1 ? F::Bgra : F::Rgba, l.width, l.height, l.pitch, l.chroma};
    }
    size_t Waiting() const { return movie_ ? movie_->Waiting() : waiting_.size(); }
    void Forget() { waiting_.clear(); if (movie_) movie_->Flush(); }
    void End(kernel::Kernel& k) { // the report of a film
        if (!movie_) return;
        const auto t = movie_->Tell();
        if (t.pictures) k.Notice("a movie (" + t.kind + "): " + std::to_string(t.pictures) + " pictures decoded, " + Tenths(t.average_ms) + " ms each, the longest " + Tenths(t.longest_ms) + " ms; " + std::to_string(t.left_out) + " left out to keep up, " + std::to_string(late_) + " came late; a frame has " + Tenths(t.kib) + " KiB, and " + Tenths(t.waiting) + " were there already when one came");
        late_ = 0;
    }
    static std::string Tenths(double v) { const int n = static_cast<int>(v * 10 + 0.5); return std::to_string(n / 10) + "." + std::to_string(n % 10); }
    // The next pictures, each when its time in the film has come: a player shows them as it gets them.
    void Fill(kernel::Kernel& k) {
        if (movie_)
            if (std::string e = movie_->Tell().error; !e.empty() && s_->told.insert("movie " + e).second) k.Notice("a movie's frame could not be decoded: " + e);
        for (;;) {
            const video::Movie::Shot* const shot = movie_ ? movie_->Next() : nullptr; // (its picture is in its image)
            if (!shot && (movie_ || waiting_.empty() || free_.empty())) return;
            const u64 time = shot ? shot->time : waiting_.front().time;
            const i64 now = static_cast<i64>(k.Ticks() * 10 / 192), due = static_cast<i64>(time) + clock_;
            if (!clocked_ || time < last_time_ || now - due > 3'000'000 || due - now > 3'000'000) { clocked_ = true; clock_ = now - static_cast<i64>(time); }
            else if (due > now) return;
            else if (now - due > 20'000) ++late_;
            last_time_ = time;
            if (movie_) movie_->Clock(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() - now + clock_);
            Picture p;
            if (shot) { p.image = shot->image; p.width = shot->width; p.height = shot->height; p.time = time; p.last = shot->last; movie_->Pop(); }
            else {
                p = waiting_.front();
                waiting_.pop_front();
                Image i;
                { const std::lock_guard<std::mutex> g(images_lock_); i = std::move(free_.front()); free_.pop_front(); }
                p.image = i.number;
                if (i.shape.width) { p.width = std::min(p.width, i.shape.width); p.height = std::min(p.height, i.shape.height); }
                Black(i);
            }
            done_.push_back(p);
            Step();
        }
    }
    // On the film's own thread: a picture into the next image, before its time. (With the kernel's lock held, three megabytes for each
    // picture made every core wait.)
    bool Place(video::Movie::Shot& s) {
        Image i;
        {
            const std::lock_guard<std::mutex> g(images_lock_);
            if (free_.empty()) return false;
            i = std::move(free_.front());
            free_.pop_front();
        }
        s.image = i.number;
        if (i.shape.width) { s.width = std::min(s.width, i.shape.width); s.height = std::min(s.height, i.shape.height); }
        if (i.there && s.luma && s.shape == i.shape) {
            i.memory->Write(i.at, s.luma->data(), s.luma->size());
            if (s.chroma) i.memory->Write(i.at + i.shape.chroma, s.chroma->data(), s.chroma->size());
        } else Black(i);
        const std::lock_guard<std::mutex> g(images_lock_);
        placed_[i.number] = std::move(i);
        return true;
    }
    void TakeBack(const std::vector<u32>& images) { // of pictures that nobody will see, for the next ones
        const std::lock_guard<std::mutex> g(images_lock_);
        for (auto n = images.rbegin(); n != images.rend(); ++n)
            if (const auto i = placed_.find(*n); i != placed_.end() && std::none_of(free_.begin(), free_.end(), [&](const Image& o) { return o.number == *n; })) free_.push_front(i->second);
    }
    void Black(const Image& i) {
        if (!i.there || !i.memory) return;
        if (i.shape.format != video::Movie::Format::Nv12) Paint(*i.memory, i.at, i.bytes, 0xFF000000u);
        else { Paint(*i.memory, i.at, i.shape.chroma, 0x10101010u); Paint(*i.memory, i.at + i.shape.chroma, i.bytes - i.shape.chroma, 0x80808080u); }
    }
    void Paint(mem::AddressSpace& memory, u64 at, u64 bytes, u32 word) {
        const std::vector<u32> row(0x4000, word);
        for (u64 n = 0; n < bytes; n += row.size() * 4) memory.Write(at + n, row.data(), std::min<u64>(row.size() * 4, bytes - n));
    }
    void Step() { if (static_cast<i32>(handed_ - written_) > 0) { ++written_; s_->gpu->syncpoints.Increment(syncpoint_); } }
    void Release() { while (syncpoint_ && static_cast<i32>(handed_ - written_) > 0) Step(); }

    StatePtr s_;
    std::unique_ptr<video::Movie> movie_; // none: of a kind that is not decoded
    std::shared_ptr<mem::AddressSpace> memory_;
    u32 late_ = 0;
    EventPtr ready_ = std::make_shared<kernel::ReadableEvent>();
    std::deque<Picture> waiting_, done_;
    std::mutex images_lock_;           // of these two: the film's thread takes from them
    std::deque<Image> free_;
    std::map<u32, Image> placed_;      // as they were when a picture went into them
    u32 width_ = 0, height_ = 0, syncpoint_ = 0, handed_ = 0, written_ = 0;
    u64 submitted_ = 0;
    i64 clock_ = 0;      // from a picture's time to the time of day, us
    u64 last_time_ = 0;
    bool ticking_ = false, running_ = false, ended_ = false, stopped_ = false, clocked_ = false;
};

void AddVideo(TableService& t, StatePtr s) {
    const auto session = [s] { // 1: a decoder
        auto v = std::make_shared<TableService>("nx2:vdec");
        v->On(1, OpensSession([s] { return std::make_shared<VideoDecoder>(s); }));
        return v;
    };
    for (u32 cmd : {901u, 903u, 1001u, 1003u}) t.On(cmd, Ack());
    for (u32 cmd : {902u, 905u, 906u, 1002u}) t.On(cmd, OpensSession(session));
    t.On(991, [](CmifContext& c) { // {16 words of a description, u32 count} -> the memory they need, its alignment
        std::array<u32, 16> w;
        u32 count = 0;
        if (!c.In(0, w) || !c.In(64, count)) return c.Gap("a decoder's images without their description");
        count = std::max(count, 1u);
        const DecoderLayout l(w);
        if (!l.Sane(count)) return Refuse(c, kernel::result::OutOfMemory);
        c.Out<u64>(l.size * count);
        c.Out<u64>(64 * 128);
        return kReplied;
    });
    t.On(911, [s](CmifContext& c) { // the same and the memory's number -> the number of the first image
        NativeImage im;
        if (!c.In(0, im.preference) || !c.In(64, im.count) || !c.In(68, im.memory)) return c.Gap("a decoder's images without their description");
        im.count = std::max(im.count, 1u);
        const DecoderLayout l(im.preference);
        const auto m = s->memories.find(im.memory);
        if (m == s->memories.end()) return Refuse(c, kInvalidHandle);
        if (!l.Sane(im.count) || l.size * im.count > m->second.size) return Refuse(c, kernel::result::InvalidSize);
        const u32 first = s->next_image, n = im.count;
        im.decoder = true;
        im.count = 1;
        for (u32 k = 0; k < n; ++k) { im.offset = l.size * k; s->images[s->next_image++] = im; }
        c.Out(first);
        return kReplied;
    });
    t.On(912, [s](CmifContext& c) { u32 id = 0; c.In(0, id); s->images.erase(id); return kReplied; });
    t.On(961, [s](CmifContext& c) { // how the processor reads an image: kind 10 NV12, 9 BGRA, 8 RGBA in rows; places in the memory, bytes a row
        u32 id = 0;
        c.In(0, id);
        std::array<u32, 32> w{};
        if (const auto i = s->images.find(id); i != s->images.end() && i->second.decoder) {
            const DecoderLayout l(i->second.preference);
            w[0] = l.format == 0 ? 10 : l.format == 1 ? 9 : 8;
            w[2] = static_cast<u32>(i->second.offset);
            w[4] = static_cast<u32>(l.pitch);
            if (!l.format) { w[6] = static_cast<u32>(i->second.offset + l.chroma); w[8] = static_cast<u32>(l.pitch); }
        } else return Refuse(c, kInvalidHandle);
        c.Out(w);
        return kReplied;
    });
}
