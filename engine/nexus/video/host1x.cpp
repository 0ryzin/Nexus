// SPDX-License-Identifier: GPL-3.0-or-later
// host1x command lists and the video engines' memory. Original NEXUS code; see host1x.h.
#include "video/host1x.h"

#include <chrono>

#include "gpu/surface_copy.h"

namespace nexus::video {

u32 IoSpace::Map(u32 handle, const gpu::NvMapObject& o) {
    std::lock_guard<std::mutex> g(lock_);
    for (auto& [at, r] : ranges_) if (r.handle == handle) { ++r.times; return static_cast<u32>(at); }
    constexpr u64 kFirst = 0x1000'0000, kEnd = 0xFFFF'0000, kAlign = 0x1'0000;
    const u64 size = (u64{o.size} + 0xFFF) & ~u64{0xFFF};
    u64 at = kFirst; // the first gap that is large enough, and one page free after each buffer
    for (const auto& [b, r] : ranges_) {
        if (at + size + 0x1000 <= b) break;
        at = (b + r.size + 0x1000 + kAlign - 1) & ~(kAlign - 1);
    }
    if (at + size > kEnd) return 0;
    ranges_[at] = {handle, 1, size, o.addr, o.memory};
    return static_cast<u32>(at);
}
bool IoSpace::Unmap(u32 handle) {
    std::lock_guard<std::mutex> g(lock_);
    for (auto it = ranges_.begin(); it != ranges_.end(); ++it)
        if (it->second.handle == handle) { if (!--it->second.times) ranges_.erase(it); return true; }
    return false;
}

namespace {
gpu::BlockLinear Layout(const PlaneLayout& l, u32 rows) {
    gpu::BlockLinear bl;
    bl.width_bytes = l.pitch;
    bl.height = rows;
    bl.block_height_log2 = l.block_height_log2;
    return bl;
}
} // namespace

bool ReadPlane(const IoSpace& io, u64 addr, const PlaneLayout& l, u32 bytes, u32 rows, u8* out) {
    if (l.block_linear) return gpu::ReadRect(io, addr, Layout(l, rows), {0, 0, 0, bytes, rows}, out);
    if (l.pitch == bytes) return io.Read(addr, out, size_t{bytes} * rows);
    for (u32 y = 0; y < rows; ++y) if (!io.Read(addr + u64{y} * l.pitch, out + size_t{y} * bytes, bytes)) return false;
    return true;
}
bool WritePlane(const IoSpace& io, u64 addr, const PlaneLayout& l, u32 bytes, u32 rows, const u8* in) {
    if (l.block_linear) return gpu::WriteRect(io, addr, Layout(l, rows), {0, 0, 0, bytes, rows}, in);
    if (l.pitch == bytes) return io.Write(addr, in, size_t{bytes} * rows);
    for (u32 y = 0; y < rows; ++y) if (!io.Write(addr + u64{y} * l.pitch, in + size_t{y} * bytes, bytes)) return false;
    return true;
}

Host1x::Host1x(std::shared_ptr<gpu::Gpu> gpu) : gpu_(std::move(gpu)), nvdec_(io), vic_(io) {
    const auto tell = [this](const std::string& s) { if (report) report(s); };
    nvdec_.report = tell;
    vic_.report = tell;
}

void Host1x::Start(std::function<void(bool)> busy) {
    if (threaded_) return;
    busy_ = [this, busy = std::move(busy)](bool on) { gpu_->other_work += on ? 1 : -1; if (busy) busy(on); };
    stop_ = false;
    threaded_ = true;
    for (Worker& w : workers_) w.thread = std::thread([this, &w] { Work(w); });
}
void Host1x::Stop() {
    if (!threaded_) return;
    { std::lock_guard<std::mutex> g(lock_); stop_ = true; }
    wake_.notify_all();
    const bool any = [&] { std::lock_guard<std::mutex> g(lock_); return Any(); }();
    for (Worker& w : workers_) w.thread.join();
    if (any && busy_) busy_(false);
    for (Worker& w : workers_) { w.jobs.clear(); w.running = false; }
    threaded_ = false;
}

void Host1x::Submit(u32 cls, std::vector<std::vector<u32>> gathers, std::vector<Increment> increments) {
    Job job{cls, std::move(gathers), std::move(increments)};
    if (!threaded_) { Run(job); return; }
    std::lock_guard<std::mutex> g(lock_);
    if (!Any() && busy_) busy_(true);
    workers_[cls == 0x5D].jobs.push_back(std::move(job));
    wake_.notify_all();
}

bool Host1x::WaitFor(u32 id, u32 threshold) {
    if (threaded_) {
        std::unique_lock<std::mutex> l(lock_);
        while (!gpu_->syncpoints.Reached(id, threshold) && Any()) done_.wait_for(l, std::chrono::milliseconds(1));
    }
    return gpu_->syncpoints.Reached(id, threshold);
}

void Host1x::Work(Worker& w) {
    std::unique_lock<std::mutex> l(lock_);
    for (;;) {
        wake_.wait(l, [&] { return stop_ || !w.jobs.empty(); });
        if (stop_) return;
        const Job job = std::move(w.jobs.front());
        w.jobs.pop_front();
        w.running = true;
        l.unlock();
        Run(job);
        l.lock();
        if (stop_) return; // (Stop tells that there is no more)
        w.running = false;
        done_.notify_all();
        if (!Any() && busy_) busy_(false);
    }
}

void Host1x::WaitSyncpoint(u32 id, u32 threshold) {
    if (!gpu::Syncpoints::Valid(id)) return;
    if (!threaded_) {
        bool reached = false;
        std::string gap;
        gpu_->WaitFor(id, threshold, reached, gap);
        if (!reached && report) report("a wait for syncpoint " + std::to_string(id) + " that nothing before it reaches");
        return;
    }
    for (u32 ms = 0; !gpu_->syncpoints.Reached(id, threshold); ++ms) { // (the GPU gets it there on its own thread)
        { std::lock_guard<std::mutex> g(lock_); if (stop_) return; }
        if (ms == 2000) { if (report) report("a wait for syncpoint " + std::to_string(id) + " that lasted two seconds and was given up"); return; }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

// One job: opcodes in bits 31-28: 0 SETCL (class 15-6, offset 27-16, mask 5-0), 1 INCR (offset, count), 2 NONINCR, 3 MASK
// (offset, mask of registers), 4 IMM (offset, 16 bits of data).
void Host1x::Run(const Job& job) {
    // (a job uses the engine of its channel only: the other one's thread may be at work)
    constexpr u32 kHost = 0x01, kVic = 0x5D, kNvdec = 0xF0, kNvjpg = 0xC0;
    u32 cls = job.cls, method = 0, payload = 0;
    std::map<u32, u32> seen; // increments that the commands themselves made
    const auto increment = [&](u32 id) {
        if (!gpu::Syncpoints::Valid(id)) return;
        ++seen[id];
        gpu_->syncpoints.Increment(id);
    };
    const auto write = [&](u32 reg, u32 v) { // a word register of the current class
        if (cls == kHost) {
            if (reg == 0x138 / 4) return void(payload = v);              // LOAD_SYNCPT_PAYLOAD
            if (reg == 0x140 / 4) return WaitSyncpoint(v & 0xFF, payload); // WAIT_SYNCPT
            if (reg == 0) return increment(v & 0xFF);
            if (reg == 8) return WaitSyncpoint(v >> 24, v & 0xFFFFFF);    // WAIT_SYNCPT of the older kind: 24 bits of the value
        } else if (cls == job.cls && (cls == kVic || cls == kNvdec)) {
            if (reg == 0) return increment(v & 0xFF);                    // INCR_SYNCPT: (at once, or when the work is done: it is)
            if (reg == 0x40 / 4) return void(method = v & 0xFFF);        // METHOD0
            if (reg == 0x44 / 4) {                                       // METHOD1
                Engine& e = cls == kVic ? static_cast<Engine&>(vic_) : nvdec_;
                return e.Method(method * 4, v);
            }
            if (reg == 0x20 / 4 || reg == 0x0C / 4 || reg == 0x28 / 4 || reg == 0x7C / 4) return; // context switches, interrupts
        } else if (cls == job.cls && cls == kNvjpg) { // fences are kept, nothing is decoded
            if (reg == 0) return increment(v & 0xFF);
            if (report) report("the JPEG unit (/dev/nvhost-nvjpg): the pictures it was given are not decoded");
            return;
        }
        if (report) report("host1x class " + std::to_string(cls) + " register " + std::to_string(reg));
    };
    for (const auto& g : job.gathers)
        for (size_t i = 0; i < g.size();) {
            const u32 w = g[i++], op = w >> 28, reg = w >> 16 & 0xFFF, low = w & 0xFFFF;
            switch (op) {
            case 0:
                cls = w >> 6 & 0x3FF;
                for (u32 b = 0; b < 6; ++b) if ((w >> b & 1) && i < g.size()) write(reg + b, g[i++]);
                break;
            case 1: for (u32 k = 0; k < low && i < g.size(); ++k) write(reg + k, g[i++]); break;
            case 2: for (u32 k = 0; k < low && i < g.size(); ++k) write(reg, g[i++]); break;
            case 3: for (u32 b = 0; b < 16; ++b) if ((low >> b & 1) && i < g.size()) write(reg + b, g[i++]); break;
            case 4: write(reg, low); break;
            default:
                if (report) report("host1x command " + std::to_string(op));
                i = g.size();
            }
        }
    // what the submission promised and its commands did not do (so that nobody waits for ever)
    for (const Increment& n : job.increments)
        for (u32 k = seen[n.id]; k < n.count; ++k) gpu_->syncpoints.Increment(n.id);
    std::string gap;
    gpu_->Run(gap); // a channel of the GPU may wait for this
    if (!gap.empty() && report) report(gap);
}

} // namespace nexus::video
