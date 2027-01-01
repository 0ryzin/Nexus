// SPDX-License-Identifier: GPL-3.0-or-later
// vi:u / vi:s / vi:m (display services) and IHOSBinderDriver (dispdrv): displays, layers, the vsync
// event, and each layer's buffer queue (Android's IGraphicBufferProducer, as the console uses it).
// Original NEXUS code written from switchbrew's "VI services" and "Nvnflinger services" pages and
// checked against libnx's client (services/vi.c, display/binder.c, parcel.c, buffer_producer.c;
// ISC) by tests/test_vi.c.
//
// IApplicationDisplayService: 100 GetRelayService, 101 GetSystemDisplayService, 102
// GetManagerDisplayService, 103 GetIndirectDisplayTransactionService, 1010 OpenDisplay(name),
// 1011 OpenDefaultDisplay, 1020 CloseDisplay, 1102 GetDisplayResolution, 2020 OpenLayer, 2021
// CloseLayer, 2030 CreateStrayLayer, 2031 DestroyStrayLayer, 2101 SetLayerScalingMode, 5202
// GetDisplayVsyncEvent. vi:u sessions only have GetRelayService; 101-103 there return 0xA72
// (switchbrew). Other commands are NEXUS gaps.
//
// Presentation model (NEXUS): the display refreshes at 60 Hz (a kernel host timer; it signals the
// vsync event). At each refresh the oldest queued buffer of a layer is shown and the buffer shown
// before it is released, which signals the layer's buffer-release event (the GetNativeHandle
// event libnx waits on before an asynchronous dequeue). A shown buffer is handed to the front end
// (HostConfig::present) with its pixels as they are in guest memory; the GPU must have finished
// writing them (the queued fence is checked against the syncpoints).
//
// NEXUS choices where switchbrew gives no value: display ids start at 1 ("Default" is 1), layer
// ids and binder ids start at 1; a layer is 1920x1080 (switchbrew: the "Default" display reports
// 1080p even in handheld mode); a synchronous DequeueBuffer that would block, a QueueBuffer whose
// fence is not yet reached, and Android calls not listed below are gaps.
#include <atomic>
#include <algorithm>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <vector>

#include "gpu/gpu.h"
#include "horizon/services.h"
#include "kernel/kernel.h"

namespace nexus::horizon {

namespace {

using kernel::CmifContext;
using kernel::HandlerStatus;
constexpr HandlerStatus kReplied = HandlerStatus::Replied;

constexpr kernel::Result kViNotAvailable{114, 5}; // 0xA72: // a get-session command the root service does not offer (switchbrew)
constexpr u32 kWidth = 1920, kHeight = 1080;
constexpr u64 kRefreshTicks = 19'200'000 / 60; // 60 Hz in 19.2 MHz system ticks

// Android status_t values (negated errno)
constexpr i32 kNoError = 0, kBadValue = -22, kNoInit = -19, kWouldBlock = -11;

// GraphicBuffer as flattened by the producer (libnx buffer_producer.c, magic "GBFR"): ten u32s
// then num_ints words holding NvGraphicBuffer after its 12-byte native-handle header. Offsets
// below are into those words (tests/test_vi.c checks them against libnx's NvGraphicBuffer).
struct GraphicBuffer {
    bool present = false;
    u32 width = 0, height = 0, stride = 0, format = 0, usage = 0;
    std::vector<u8> ints;
    template <typename T> T At(size_t off) const { T v{}; if (off + sizeof(T) <= ints.size()) std::memcpy(&v, ints.data() + off, sizeof v); return v; }
    u32 nvmap_id() const { return At<u32>(0x04); }
    // The pixel format as the memory's own description has it: libnx gives none (0) outside of it once a window
    // has been used before, and deko3d's programs that open one after another do that.
    u32 pixel_format() const { const u32 f = At<u32>(0x1C); return f ? f : format; }
    u32 total_size() const { return At<u32>(0x28); }
    // plane 0 (NvSurface at word offset 0x34)
    u32 plane_width() const { return At<u32>(0x34 + 0x00); }
    u32 plane_height() const { return At<u32>(0x34 + 0x04); }
    u64 color_format() const { return At<u64>(0x34 + 0x08); }
    u32 layout() const { return At<u32>(0x34 + 0x10); }
    u32 pitch() const { return At<u32>(0x34 + 0x14); }
    u32 offset() const { return At<u32>(0x34 + 0x1C); }
    u32 kind() const { return At<u32>(0x34 + 0x20); }
    u32 block_height_log2() const { return At<u32>(0x34 + 0x24); }
    u64 size() const { return At<u64>(0x34 + 0x38); }
};

struct QueueInput { // BqBufferInput
    i64 timestamp = 0;
    i32 crop[4] = {};
    i32 scaling_mode = 0;
    u32 transform = 0, sticky_transform = 0, swap_interval = 0; // refreshes that the picture stays at least
    bool async = false; // a newer picture may take its place in the queue
    u32 fence_count = 0;
    gpu::Fence fences[4] = {};
};

struct Slot {
    enum State { Free, Dequeued, Queued, Shown } state = Free;
    GraphicBuffer buffer;
    QueueInput input;
    u64 released_at = 0; // order of release, to hand out the least recently used free slot
};

constexpr int kSlots = 64; // Android BufferQueue::NUM_BUFFER_SLOTS

struct Layer {
    u64 id = 0;
    u32 binder = 0;
    u64 display = 0;
    bool stray = false;
    bool open = false;
    i32 api = 0; // connected producer API (0 none)
    Slot slots[kSlots];
    std::deque<int> queued;
    int shown = -1;
    u64 hold_until = 0; // the refresh from which the next picture may be shown
    u32 sticky_transform = 0;
    u64 release_seq = 0;
    i32 weak = 0, strong = 0;
    std::shared_ptr<kernel::ReadableEvent> released = std::make_shared<kernel::ReadableEvent>();
    u32 scaling_mode = 0;
    int PendingCount() const { return static_cast<int>(queued.size()); }
};

struct ViState {
    std::shared_ptr<HostConfig> cfg;
    std::shared_ptr<gpu::Gpu> gpu;
    kernel::Kernel* kernel = nullptr;
    std::map<u64, std::string> displays; // id -> name
    std::map<u64, Layer> layers;          // id -> layer
    u64 next_layer = 1;
    u32 next_binder = 1;
    std::shared_ptr<kernel::ReadableEvent> vsync = std::make_shared<kernel::ReadableEvent>();
    bool refresh_started = false;
    u64 frames = 0;
    std::shared_ptr<std::atomic<bool>> showing = std::make_shared<std::atomic<bool>>(false); // a frame waits for the GPU's thread
    std::string pending_gap; // a gap met in the refresh timer, reported at the next request

    Layer* ByBinder(u32 b) {
        for (auto& [id, l] : layers) if (l.binder == b) return &l;
        return nullptr;
    }
    u64 CreateLayer(bool stray, u64 display) {
        Layer& l = layers[next_layer];
        l.id = next_layer++;
        l.binder = next_binder++;
        l.stray = stray;
        l.display = display;
        return l.id;
    }
    void StartRefresh(kernel::Kernel& k) {
        kernel = &k;
        if (refresh_started) return;
        refresh_started = true;
        k.AddHostTimer(kRefreshTicks * 100 / std::clamp(cfg ? cfg->speed_percent : 100u, 10u, 1000u), [this] { Refresh(); });
        if (gpu->threaded()) k.AddHostTimer(19'200, [this] { ShowLate(); }); // each ms
    }
    // A picture that comes after the refresh it was meant for is shown as soon as it is done, and not at the next refresh: a game that
    // needs 35 ms for a picture meant to stay for 33 would have 20 a second instead of 28. One that is early waits for its refresh.
    void ShowLate() {
        for (const auto& [id, l] : layers) if (!l.queued.empty() && frames >= l.hold_until) { ShowDue(false); return; }
    }
    void Release(Layer& l, int slot) {
        Slot& s = l.slots[slot];
        s.state = Slot::Free;
        s.released_at = ++l.release_seq;
        kernel->SignalEvent(*l.released);
    }
    // The event says that a buffer can be had: libnx waits for it without resetting it, so it is reset here
    // with the last one gone.
    void NoneFree(Layer& l) {
        for (const Slot& s : l.slots) if (s.state == Slot::Free && s.buffer.present) return;
        l.released->signaled = false;
    }
    // Takes a slot away from the queue and the display, which keeps its last picture.
    static void Forget(Layer& l, int slot) {
        std::erase(l.queued, slot);
        if (l.shown == slot) l.shown = -1;
        l.slots[slot] = Slot{};
    }
    void Refresh() {
        ++frames;
        const bool idle = !gpu->threaded() || gpu->Idle(); // (asked first: without work, the fences below will not change)
        if (pending_gap.empty()) { // GPU work that was waiting may be able to finish now
            std::string gap;
            if (!gpu->Run(gap)) pending_gap = gap;
        }
        ShowDue(idle);
        kernel->SignalEvent(*vsync);
    }
    // The next picture of each layer, where the one before has stayed long enough and the work for it is done.
    void ShowDue(bool idle) {
        for (auto& [id, l] : layers) {
            if (l.queued.empty() || frames < l.hold_until) continue;
            const int next = l.queued.front();
            Slot& s = l.slots[next];
            for (u32 i = 0; i < s.input.fence_count && i < 4; ++i) // the GPU work must be done first
                if (!gpu->syncpoints.FenceReached(s.input.fences[i])) {
                    if (!idle) goto next_layer; // not drawn yet: at a later refresh
                    if (pending_gap.empty())
                        pending_gap = "presenting a buffer whose fence (syncpoint " + std::to_string(s.input.fences[i].id) + " value " +
                                      std::to_string(s.input.fences[i].value) + ") that no queued GPU work can reach";
                    goto next_layer;
                }
            if (*showing) continue; // the frame before is still on its way to the window
            l.queued.pop_front();
            if (l.shown >= 0) Release(l, l.shown);
            s.state = Slot::Shown;
            l.shown = next;
            l.hold_until = frames + std::clamp(s.input.swap_interval, 1u, 60u);
            Present(l, s);
        next_layer:;
        }
    }
    void Present(const Layer& l, const Slot& s) {
        if (!cfg || !cfg->present) return;
        PresentedFrame f;
        f.frame = frames;
        f.layer = l.id;
        f.width = s.buffer.plane_width();
        f.height = s.buffer.plane_height();
        f.stride = s.buffer.stride;
        f.pitch = s.buffer.pitch();
        f.format = s.buffer.pixel_format();
        f.color_format = s.buffer.color_format();
        f.layout = s.buffer.layout();
        f.block_height_log2 = s.buffer.block_height_log2();
        std::memcpy(f.crop, s.input.crop, sizeof f.crop);
        f.transform = s.input.transform;
        f.swap_interval = s.input.swap_interval;
        if (const gpu::NvMapObject* o = gpu->nvmap.Find(s.buffer.nvmap_id()); o && o->allocated && o->memory) {
            const u64 size = std::min<u64>(s.buffer.size(), o->size > s.buffer.offset() ? o->size - s.buffer.offset() : 0);
            f.memory = o->memory;
            f.address = o->addr + s.buffer.offset();
            f.size = size;
        }
        if (!gpu->threaded()) { cfg->present(f); return; }
        *showing = true;
        gpu->Do([cfg = cfg, f, done = showing] { cfg->present(f); *done = false; });
    }
};

// ---------------- parcels ----------------
class ParcelReader {
public:
    explicit ParcelReader(const std::vector<u8>& raw) {
        if (raw.size() < 16) return;
        u32 h[4];
        std::memcpy(h, raw.data(), 16);
        if (h[1] > raw.size() || h[0] > raw.size() - h[1]) return;
        data_.assign(raw.begin() + h[1], raw.begin() + h[1] + h[0]);
        ok_ = true;
    }
    bool ok() const { return ok_; }
    bool Read(void* out, size_t n) {
        const size_t padded = (n + 3) & ~size_t{3};
        if (!ok_ || pos_ + padded > data_.size()) { ok_ = false; return false; }
        std::memcpy(out, data_.data() + pos_, n);
        pos_ += padded;
        return true;
    }
    i32 I32() { i32 v = 0; Read(&v, 4); return v; }
    // Interface token: strict-mode policy then a String16.
    std::string Token() {
        I32();
        const i32 len = I32();
        if (!ok_ || len < 0 || len > 0x100) { ok_ = false; return {}; }
        std::vector<u16> w(static_cast<size_t>(len) + 1);
        if (!Read(w.data(), w.size() * 2)) return {};
        std::string s;
        for (int i = 0; i < len; ++i) s += static_cast<char>(w[i]);
        return s;
    }
    // Flattened object: length, fd count (must be 0), data.
    bool Flattened(std::vector<u8>& out) {
        const i32 len = I32(), fds = I32();
        if (!ok_ || len < 0 || fds != 0 || static_cast<size_t>(len) > data_.size()) { ok_ = false; return false; }
        out.resize(static_cast<size_t>(len));
        return Read(out.data(), out.size());
    }

private:
    std::vector<u8> data_;
    size_t pos_ = 0;
    bool ok_ = false;
};

class ParcelWriter {
public:
    void Write(const void* p, size_t n) {
        const size_t o = data_.size();
        data_.resize(o + ((n + 3) & ~size_t{3}), 0);
        std::memcpy(data_.data() + o, p, n);
    }
    void I32(i32 v) { Write(&v, 4); }
    void U32(u32 v) { Write(&v, 4); }
    void Flattened(const void* p, size_t n) { I32(static_cast<i32>(n)); I32(0); Write(p, n); }
    std::vector<u8> Serialize(const std::vector<u8>& objects = {}) const {
        std::vector<u8> out(16 + data_.size() + objects.size());
        const u32 h[4] = {static_cast<u32>(data_.size()), 16, static_cast<u32>(objects.size()), static_cast<u32>(16 + data_.size())};
        std::memcpy(out.data(), h, 16);
        if (!data_.empty()) std::memcpy(out.data() + 16, data_.data(), data_.size());
        if (!objects.empty()) std::memcpy(out.data() + 16 + data_.size(), objects.data(), objects.size());
        return out;
    }

private:
    std::vector<u8> data_;
};

// The NativeWindow parcel OpenLayer/CreateStrayLayer return (switchbrew): data {2, pid, binder id,
// 12 zero bytes, "dispdrv", 8 zero bytes}, objects {0}.
std::vector<u8> NativeWindow(u32 binder, u64 pid) {
    ParcelWriter w;
    w.U32(2);
    w.U32(static_cast<u32>(pid));
    w.U32(binder);
    const u8 zero[12] = {};
    w.Write(zero, 12);
    w.Write("dispdrv", 8);
    w.Write(zero, 8);
    const u32 obj = 0;
    std::vector<u8> objects(4);
    std::memcpy(objects.data(), &obj, 4);
    return w.Serialize(objects);
}

// ---------------- IGraphicBufferProducer ----------------
const char kProducer[] = "android.gui.IGraphicBufferProducer";

struct BufferOutput { u32 width, height, transform_hint, pending; };

// Runs one transaction. Returns false with `gap` for what NEXUS does not implement.
bool Transact(ViState& vi, Layer& l, u32 code, const std::vector<u8>& in, std::vector<u8>& reply, std::string& gap) {
    ParcelReader r(in);
    ParcelWriter w;
    auto fail = [&](std::string what) { gap = "IGraphicBufferProducer " + what; return false; };
    if (r.Token() != kProducer || !r.ok()) return fail("transaction " + std::to_string(code) + " without the producer interface token");
    auto valid_slot = [](i32 s) { return s >= 0 && s < kSlots; };
    switch (code) {
    case 1: { // REQUEST_BUFFER(slot) -> non-null, GraphicBuffer, status
        const i32 slot = r.I32();
        if (!r.ok()) return fail("REQUEST_BUFFER arguments");
        if (!valid_slot(slot) || l.slots[slot].state != Slot::Dequeued) { w.I32(0); w.I32(kBadValue); break; }
        const GraphicBuffer& b = l.slots[slot].buffer;
        w.I32(b.present ? 1 : 0);
        if (b.present) {
            std::vector<u8> flat(40 + b.ints.size());
            const u32 head[10] = {0x47424652, b.width, b.height, b.stride, b.format, b.usage, 42, 0, 0, static_cast<u32>(b.ints.size() / 4)};
            std::memcpy(flat.data(), head, 40);
            std::memcpy(flat.data() + 40, b.ints.data(), b.ints.size());
            w.Flattened(flat.data(), flat.size());
        }
        w.I32(kNoError);
        break;
    }
    case 2: { // SET_BUFFER_COUNT(count) -> status
        const i32 n = r.I32();
        if (!r.ok()) return fail("SET_BUFFER_COUNT arguments");
        w.I32(n >= 0 && n <= kSlots ? kNoError : kBadValue);
        break;
    }
    case 3: { // DEQUEUE_BUFFER(async, width, height, format, usage) -> slot, has fence, fence, status
        r.I32(); // asynchronous: the service blocks nobody either way; the producer waits for the release event
        const u32 width = static_cast<u32>(r.I32()), height = static_cast<u32>(r.I32());
        r.I32(); r.I32(); // format, usage: the preallocated buffers already have theirs
        if (!r.ok()) return fail("DEQUEUE_BUFFER arguments");
        if (!l.api) { w.I32(-1); w.I32(0); w.I32(kNoInit); break; }
        int best = -1;
        for (int i = 0; i < kSlots; ++i)
            if (l.slots[i].state == Slot::Free && l.slots[i].buffer.present && (best < 0 || l.slots[i].released_at < l.slots[best].released_at)) best = i;
        if (best < 0) {
            vi.NoneFree(l);
            w.I32(-1); w.I32(0); w.I32(kWouldBlock);
            break;
        }
        const GraphicBuffer& b = l.slots[best].buffer;
        if ((width && width != b.width) || (height && height != b.height))
            return fail("DEQUEUE_BUFFER of a different size than the preallocated buffer (reallocation)");
        l.slots[best].state = Slot::Dequeued;
        vi.NoneFree(l);
        w.I32(best);
        w.I32(1);
        u8 fence[0x24] = {}; // the display does not write buffers, so a released buffer needs no wait
        w.Flattened(fence, sizeof fence);
        w.I32(kNoError);
        break;
    }
    case 4: { // DETACH_BUFFER(slot) -> status
        const i32 slot = r.I32();
        if (!r.ok()) return fail("DETACH_BUFFER arguments");
        if (!valid_slot(slot) || l.slots[slot].state != Slot::Dequeued) { w.I32(kBadValue); break; }
        ViState::Forget(l, slot);
        w.I32(kNoError);
        break;
    }
    case 7: { // QUEUE_BUFFER(slot, BqBufferInput) -> BqBufferOutput, status
        const i32 slot = r.I32();
        std::vector<u8> f;
        if (!r.Flattened(f) || f.size() < 0x54) return fail("QUEUE_BUFFER arguments");
        if (!valid_slot(slot) || l.slots[slot].state != Slot::Dequeued) {
            const BufferOutput o{kWidth, kHeight, 0, static_cast<u32>(l.PendingCount())};
            w.Write(&o, sizeof o);
            w.I32(kBadValue);
            break;
        }
        QueueInput& q = l.slots[slot].input;
        std::memcpy(&q.timestamp, f.data(), 8);
        std::memcpy(q.crop, f.data() + 0xC, 16);
        std::memcpy(&q.scaling_mode, f.data() + 0x1C, 4);
        std::memcpy(&q.transform, f.data() + 0x20, 4);
        std::memcpy(&q.sticky_transform, f.data() + 0x24, 4);
        u32 async = 0;
        std::memcpy(&async, f.data() + 0x28, 4);
        q.async = async != 0;
        std::memcpy(&q.swap_interval, f.data() + 0x2C, 4);
        std::memcpy(&q.fence_count, f.data() + 0x30, 4);
        if (q.fence_count > 4) return fail("QUEUE_BUFFER with more than four fences");
        std::memcpy(q.fences, f.data() + 0x34, 0x20);
        l.sticky_transform = q.sticky_transform;
        l.slots[slot].state = Slot::Queued;
        if (!l.queued.empty() && l.slots[l.queued.front()].input.async) { // not shown yet, and not to be waited for
            const int old = l.queued.front();
            l.queued.pop_front();
            vi.Release(l, old);
        }
        l.queued.push_back(slot);
        const BufferOutput o{kWidth, kHeight, 0, static_cast<u32>(l.PendingCount())};
        w.Write(&o, sizeof o);
        w.I32(kNoError);
        break;
    }
    case 8: { // CANCEL_BUFFER(slot, fence): no reply data
        const i32 slot = r.I32();
        std::vector<u8> f;
        if (!r.Flattened(f)) return fail("CANCEL_BUFFER arguments");
        if (valid_slot(slot) && l.slots[slot].state == Slot::Dequeued) vi.Release(l, slot);
        break;
    }
    case 9: { // QUERY(what) -> value, status
        const i32 what = r.I32();
        if (!r.ok()) return fail("QUERY arguments");
        if (what == 0) w.I32(kWidth);
        else if (what == 1) w.I32(kHeight);
        else if (what == 2) w.I32(1); // PIXEL_FORMAT_RGBA_8888 (NEXUS's layer format)
        else if (what == 3) w.I32(0); // MIN_UNDEQUEUED_BUFFERS
        else if (what == 9) w.I32(l.queued.size() > 1); // CONSUMER_RUNNING_BEHIND
        else if (what == 10) w.I32(0); // CONSUMER_USAGE_BITS
        else if (what == 11) w.I32(static_cast<i32>(l.sticky_transform));
        else return fail("QUERY " + std::to_string(what));
        w.I32(kNoError);
        break;
    }
    case 10: { // CONNECT(listener?, api, producer controlled by app) -> BqBufferOutput, status
        const i32 has_listener = r.I32(), api = r.I32();
        r.I32();
        if (!r.ok()) return fail("CONNECT arguments");
        if (has_listener) return fail("CONNECT with a producer listener (binder object)");
        const BufferOutput o{kWidth, kHeight, 0, static_cast<u32>(l.PendingCount())};
        w.Write(&o, sizeof o);
        if (l.api || api <= 0 || api > 4) { w.I32(kBadValue); break; } // NATIVE_WINDOW_API_EGL..CAMERA
        l.api = api;
        w.I32(kNoError);
        break;
    }
    case 11: { // DISCONNECT(api) -> status
        const i32 api = r.I32();
        if (!r.ok()) return fail("DISCONNECT arguments");
        if (!l.api || api != l.api) { w.I32(kBadValue); break; }
        l.api = 0;
        for (int s = 0; s < kSlots; ++s) ViState::Forget(l, s); // the buffers are the producer's again
        vi.kernel->SignalEvent(*l.released);
        w.I32(kNoError);
        break;
    }
    case 14: { // SET_PREALLOCATED_BUFFER(slot, has buffer, GraphicBuffer): no reply data
        const i32 slot = r.I32(), has = r.I32();
        if (!r.ok() || !valid_slot(slot)) return fail("SET_PREALLOCATED_BUFFER arguments");
        GraphicBuffer b;
        if (has) {
            std::vector<u8> f;
            if (!r.Flattened(f) || f.size() < 40) return fail("SET_PREALLOCATED_BUFFER buffer");
            u32 head[10];
            std::memcpy(head, f.data(), 40);
            if (head[0] != 0x47424652 || head[8] != 0 || f.size() < 40 + size_t{head[9]} * 4) return fail("SET_PREALLOCATED_BUFFER: not a GBFR buffer without fds");
            b.present = true;
            b.width = head[1]; b.height = head[2]; b.stride = head[3]; b.format = head[4]; b.usage = head[5];
            b.ints.assign(f.begin() + 40, f.begin() + 40 + head[9] * 4);
            if (b.ints.size() < 0x34 + 0x40) return fail("SET_PREALLOCATED_BUFFER: buffer description shorter than one plane");
            if (b.At<u32>(0x0C) != 0xDAFFCAFF) return fail("SET_PREALLOCATED_BUFFER: NvGraphicBuffer magic missing");
        }
        Slot& s = l.slots[slot];
        ViState::Forget(l, slot); // also while it is queued or shown, as when a game makes its window anew
        vi.kernel->SignalEvent(*l.released);
        s.buffer = std::move(b);
        break;
    }
    case 17: { // GET_BUFFER_HISTORY(how many at most) -> status, how many, {frame, queued at, shown at, state} each. None are kept (Lichii answers so too, unless told otherwise).
        r.I32();
        w.I32(kNoError);
        w.I32(0);
        break;
    }
    default: return fail("transaction " + std::to_string(code));
    }
    reply = w.Serialize();
    return true;
}

// ---------------- IHOSBinderDriver ----------------
class BinderDriver final : public kernel::ServiceObject {
public:
    explicit BinderDriver(std::shared_ptr<ViState> s) : s_(std::move(s)) {}
    const char* Name() const override { return "vi:IHOSBinderDriver"; }
    HandlerStatus Dispatch(CmifContext& c) override {
        if (!s_->pending_gap.empty()) return c.Gap(s_->pending_gap);
        switch (c.command) {
        case 0:   // TransactParcel(id, code, flags) A in / B out
        case 3: { // TransactParcelAuto: auto-select buffers
            i32 id = 0;
            u32 code = 0, flags = 0;
            if (!c.In(0, id) || !c.In(4, code) || !c.In(8, flags)) return c.Gap("TransactParcel arguments");
            Layer* l = s_->ByBinder(static_cast<u32>(id));
            if (!l) return c.Gap("TransactParcel on binder " + std::to_string(id) + ", which NEXUS did not hand out");
            std::vector<u8> in, reply;
            if (!(c.command == 3 ? c.ReadAutoBuffer(0, in) : c.ReadInBuffer(0, in, true))) return c.Gap("TransactParcel input not readable");
            std::string gap;
            if (!Transact(*s_, *l, code, in, reply, gap)) return c.Gap(gap);
            size_t n = 0;
            const bool ok = c.command == 3 ? c.WriteAutoBuffer(0, reply.data(), reply.size(), &n) : c.WriteOutBuffer(0, reply.data(), reply.size(), &n);
            if (!ok || n != reply.size()) return c.Gap("TransactParcel reply does not fit the client's buffer");
            return kReplied;
        }
        case 1: { // AdjustRefcount(id, addval, type: 0 weak, 1 strong)
            i32 id = 0, add = 0, type = 0;
            if (!c.In(0, id) || !c.In(4, add) || !c.In(8, type)) return c.Gap("AdjustRefcount arguments");
            Layer* l = s_->ByBinder(static_cast<u32>(id));
            if (!l || (type != 0 && type != 1)) return c.Gap("AdjustRefcount on an unknown binder or type");
            (type ? l->strong : l->weak) += add;
            return kReplied;
        }
        case 2: { // GetNativeHandle(id, u32) -> the buffer-release event
            i32 id = 0;
            u32 which = 0;
            if (!c.In(0, id) || !c.In(4, which)) return c.Gap("GetNativeHandle arguments");
            Layer* l = s_->ByBinder(static_cast<u32>(id));
            // libnx asks for 0x0F and waits on it before asynchronous dequeues; switchbrew does not
            // name the others.
            if (!l || which != 0x0F) return c.Gap("GetNativeHandle(" + std::to_string(which) + ")");
            c.out_copy.push_back(l->released);
            return kReplied;
        }
        default: return HandlerStatus::NotImplemented;
        }
    }

private:
    std::shared_ptr<ViState> s_;
};

HandlerStatus WriteWindow(CmifContext& c, Layer& l, bool stray) {
    const auto w = NativeWindow(l.binder, c.client_pid);
    size_t n = 0;
    if (!c.WriteOutBuffer(0, w.data(), w.size(), &n) || n != w.size()) return c.Gap("the native window does not fit the client's buffer");
    l.open = true;
    if (stray) c.Out<u64>(l.id);
    c.Out<u64>(w.size());
    return kReplied;
}
HandlerStatus CreateStrayLayer(CmifContext& c, ViState& s) { // (flags, display id) + B buffer -> layer id, native window size
    u32 flags = 0;
    u64 display = 0;
    if (!c.In(0, flags) || !c.In(8, display) || !s.displays.count(display)) return c.Gap("CreateStrayLayer arguments");
    return WriteWindow(c, s.layers[s.CreateLayer(true, display)], true);
}

// ---------------- ISystemDisplayService, IManagerDisplayService ----------------
// Offered to programs that ask for vi:s or vi:m, as homebrew does. NEXUS shows one layer over the whole
// display, so a layer's place, size and order are taken and told when they would change the picture.
class SystemDisplay final : public kernel::ServiceObject {
public:
    explicit SystemDisplay(std::shared_ptr<ViState> s) : s_(std::move(s)) {}
    const char* Name() const override { return "vi:ISystemDisplayService"; }
    HandlerStatus Dispatch(CmifContext& c) override {
        if (!s_->pending_gap.empty()) return c.Gap(s_->pending_gap);
        u64 id = 0;
        switch (c.command) {
        case 1200: c.Out<i64>(0); return kReplied;   // GetZOrderCountMin(display)
        case 1202: c.Out<i64>(255); return kReplied; // GetZOrderCountMax
        case 1203: c.Out<i32>(1280); c.Out<i32>(720); return kReplied; // GetDisplayLogicalResolution
        case 1204: { // SetDisplayMagnification(x, y, width, height, display)
            i32 r[4] = {};
            for (u32 k = 0; k < 4; ++k) c.In(4 * k, r[k]);
            if (r[0] || r[1] || r[2] != 1280 || r[3] != 720) c.kernel.Notice("a magnified part of the display: the whole is shown");
            return kReplied;
        }
        case 2201: { // SetLayerPosition(f32 x, f32 y, layer)
            float x = 0, y = 0;
            if (!c.In(0, x) || !c.In(4, y) || !c.In(8, id) || !s_->layers.count(id)) return c.Gap("SetLayerPosition arguments");
            if (x != 0 || y != 0) c.kernel.Notice("a layer beside the display's corner: it is shown over the whole display");
            return kReplied;
        }
        case 2203: { // SetLayerSize(layer, s64 width, s64 height)
            i64 w = 0, h = 0;
            if (!c.In(0, id) || !c.In(8, w) || !c.In(16, h) || !s_->layers.count(id)) return c.Gap("SetLayerSize arguments");
            if (w * 9 != h * 16 || w < 1280) c.kernel.Notice("a layer smaller than the display: it is shown over the whole display");
            return kReplied;
        }
        case 2204: c.Out<i64>(0); return kReplied; // GetLayerZ
        case 2205: return kReplied; // SetLayerZ: there is one
        case 2207: { // SetLayerVisibility(bool, layer)
            u8 on = 1;
            c.In(0, on);
            if (!on) c.kernel.Notice("a hidden layer: it stays visible");
            return kReplied;
        }
        case 2010: { // CreateManagedLayer(flags, display id, aruid) -> layer id
            u64 display = 0;
            if (!c.In(8, display) || !s_->displays.count(display)) return c.Gap("CreateManagedLayer arguments");
            c.Out<u64>(s_->CreateLayer(false, display));
            return kReplied;
        }
        case 2011: // DestroyManagedLayer(layer id)
            if (!c.In(0, id) || !s_->layers.count(id) || s_->layers[id].stray) return c.Gap("DestroyManagedLayer of a layer that is not one");
            s_->layers.erase(id);
            return kReplied;
        case 2012: case 2312: return CreateStrayLayer(c, *s_);
        case 4201: { // SetDisplayAlpha(f32, display)
            float a = 1;
            c.In(0, a);
            if (a != 1) c.kernel.Notice("a display alpha: the picture stays opaque");
            return kReplied;
        }
        case 4205: { // SetContentVisibility(bool)
            u8 on = 1;
            c.In(0, on);
            if (!on) c.kernel.Notice("the display's content hidden: it stays visible");
            return kReplied;
        }
        case 6000: return kReplied; // AddToLayerStack(stack, layer): screenshots, recordings and the display show the same
        default: return HandlerStatus::NotImplemented;
        }
    }

private:
    std::shared_ptr<ViState> s_;
};

// ---------------- IApplicationDisplayService ----------------
class DisplayService final : public kernel::ServiceObject {
public:
    DisplayService(std::shared_ptr<ViState> s, int privilege) : s_(std::move(s)), privilege_(privilege) {}
    const char* Name() const override { return "vi:IApplicationDisplayService"; }
    HandlerStatus Dispatch(CmifContext& c) override {
        if (!s_->pending_gap.empty()) return c.Gap(s_->pending_gap);
        switch (c.command) {
        case 100: c.out_objects.push_back(std::make_shared<BinderDriver>(s_)); return kReplied;
        case 101: case 102: case 103: // the system's and the manager's display services, the relay for indirect layers
            if (privilege_ < (c.command == 102 ? 2 : 1)) { c.result = kViNotAvailable; return kReplied; }
            if (c.command == 103) c.out_objects.push_back(std::make_shared<BinderDriver>(s_));
            else c.out_objects.push_back(std::make_shared<SystemDisplay>(s_));
            return kReplied;
        case 1010: case 1011: { // OpenDisplay(DisplayName[0x40]) / OpenDefaultDisplay -> display id
            std::string name = "Default";
            if (c.command == 1010) {
                char n[0x41] = {};
                if (c.in.size() < 0x40) return c.Gap("OpenDisplay without a display name");
                std::memcpy(n, c.in.data(), 0x40);
                name = n;
            }
            // The console's names (switchbrew); all of them show what the one display of NEXUS shows
            static constexpr const char* kNames[] = {"Default", "External", "Edid", "Internal", "Null"};
            const auto at = std::find(std::begin(kNames), std::end(kNames), name);
            if (at == std::end(kNames)) { c.result = kernel::Result{114, 7}; return kReplied; } // NotFound
            const u64 id = static_cast<u64>(at - std::begin(kNames)) + 1;
            s_->displays[id] = name;
            s_->StartRefresh(c.kernel);
            c.Out<u64>(id);
            return kReplied;
        }
        case 1020: { // CloseDisplay(id)
            u64 id = 0;
            if (!c.In(0, id) || !s_->displays.erase(id)) return c.Gap("CloseDisplay of a display that is not open");
            return kReplied;
        }
        case 1102: { // GetDisplayResolution(id) -> s64 width, s64 height
            u64 id = 0;
            if (!c.In(0, id) || !s_->displays.count(id)) return c.Gap("GetDisplayResolution of a display that is not open");
            c.Out<i64>(kWidth);
            c.Out<i64>(kHeight);
            return kReplied;
        }
        case 2020: { // OpenLayer(DisplayName, layer id, aruid) + PID, B buffer -> native window size
            u64 layer = 0, aruid = 0;
            if (!c.In(0x40, layer) || !c.In(0x48, aruid) || !c.request.send_pid) return c.Gap("OpenLayer arguments");
            auto it = s_->layers.find(layer);
            if (it == s_->layers.end() || it->second.stray) return c.Gap("OpenLayer of a layer am did not create");
            if (it->second.open) return c.Gap("OpenLayer of a layer that is already open");
            return WriteWindow(c, it->second, false);
        }
        case 2021: { // CloseLayer(layer id)
            u64 layer = 0;
            auto it = c.In(0, layer) ? s_->layers.find(layer) : s_->layers.end();
            if (it == s_->layers.end() || !it->second.open || it->second.stray) return c.Gap("CloseLayer of a layer that is not open");
            it->second.open = false;
            return kReplied;
        }
        case 2030: return CreateStrayLayer(c, *s_);
        case 2031: { // DestroyStrayLayer(layer id)
            u64 layer = 0;
            auto it = c.In(0, layer) ? s_->layers.find(layer) : s_->layers.end();
            if (it == s_->layers.end() || !it->second.stray) return c.Gap("DestroyStrayLayer of a layer CreateStrayLayer did not make");
            s_->layers.erase(it);
            return kReplied;
        }
        case 1000: { // ListDisplays + B buffer of DisplayInfo (0x60 bytes) -> s64 count: the one display
            struct { char name[0x40]; u8 limited, pad[7]; i64 layers, width, height; } d{};
            std::strcpy(d.name, "Default");
            d.limited = 1;
            d.layers = 1;
            d.width = 1920;
            d.height = 1080;
            if (!c.WriteOutBuffer(0, &d, sizeof d, nullptr)) return c.Gap("ListDisplays: buffer");
            c.Out<i64>(1);
            return kReplied;
        }
        case 1101: return kReplied; // SetDisplayEnabled: it is on
        case 2102: { // ConvertScalingMode(u32 NintendoScaleMode) -> u64: none, freeze, window, crop, keep the aspect ratio
            u32 mode = 0;
            c.In(0, mode);
            static const u64 kTo[5] = {3, 0, 1, 2, 4};
            if (mode > 4) return c.Gap("ConvertScalingMode: mode " + std::to_string(mode));
            c.Out<u64>(kTo[mode]);
            return kReplied;
        }
        case 2101: { // SetLayerScalingMode(u64 scaling mode, u64 layer id)
            u64 mode = 0, layer = 0;
            if (!c.In(0, mode) || !c.In(8, layer) || !s_->layers.count(layer)) return c.Gap("SetLayerScalingMode arguments");
            s_->layers[layer].scaling_mode = static_cast<u32>(mode);
            return kReplied;
        }
        case 2450: c.result = kernel::Result{114, 11}; return kReplied; // GetIndirectLayerImageMap: a system applet's picture for the game to draw; NEXUS shows its own instead
        case 2460: { // GetIndirectLayerImageRequiredMemoryInfo(s64 width, s64 height) -> size, alignment
            i64 w = 0, h = 0;
            if (!c.In(0, w) || !c.In(8, h) || w <= 0 || h <= 0 || w > 8192 || h > 8192) return c.Gap("GetIndirectLayerImageRequiredMemoryInfo: input");
            c.Out<i64>((w * h * 4 + 0x1FFFF) & ~i64{0x1FFFF});
            c.Out<i64>(0x1000);
            return kReplied;
        }
        case 5202: { // GetDisplayVsyncEvent(display id) -> event
            u64 id = 0;
            if (!c.In(0, id) || !s_->displays.count(id)) return c.Gap("GetDisplayVsyncEvent of a display that is not open");
            s_->StartRefresh(c.kernel);
            c.out_copy.push_back(s_->vsync);
            return kReplied;
        }
        default: return HandlerStatus::NotImplemented;
        }
    }

private:
    std::shared_ptr<ViState> s_;
    int privilege_; // 0 an application's, 1 the system's, 2 the manager's
};

// vi:u (command 0), vi:s (1), vi:m (2): GetDisplayService(u32 privilege).
class RootService final : public kernel::ServiceObject {
public:
    RootService(std::string name, int command, std::shared_ptr<ViState> s) : name_(std::move(name)), command_(command), s_(std::move(s)) {}
    const char* Name() const override { return name_.c_str(); }
    HandlerStatus Dispatch(CmifContext& c) override {
        if (static_cast<int>(c.command) != command_) return HandlerStatus::NotImplemented;
        u32 privilege = 0;
        if (!c.In(0, privilege)) return c.Gap("GetDisplayService argument");
        // switchbrew: 1 with vi:u fails with the same error as an unavailable command
        if (privilege && command_ == 0) { c.result = kViNotAvailable; return kReplied; }
        c.out_objects.push_back(std::make_shared<DisplayService>(s_, privilege ? command_ : 0));
        return kReplied;
    }

private:
    std::string name_;
    int command_;
    std::shared_ptr<ViState> s_;
};

} // namespace

std::shared_ptr<void> MakeViState(std::shared_ptr<HostConfig> cfg, std::shared_ptr<gpu::Gpu> gpu) {
    auto s = std::make_shared<ViState>();
    s->cfg = std::move(cfg);
    s->gpu = std::move(gpu);
    return s;
}
u64 ViCreateManagedLayer(const std::shared_ptr<void>& state) {
    auto s = std::static_pointer_cast<ViState>(state);
    return s->CreateLayer(false, 1);
}
std::shared_ptr<kernel::ServiceObject> MakeVi(const std::string& name, std::shared_ptr<void> state) {
    const int cmd = name == "vi:u" ? 0 : name == "vi:s" ? 1 : 2;
    return std::make_shared<RootService>(name, cmd, std::static_pointer_cast<ViState>(state));
}

} // namespace nexus::horizon
