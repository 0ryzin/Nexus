// SPDX-License-Identifier: GPL-3.0-or-later
// The console's video hardware as its driver shows it to programs: buffers in a 40-bit I/O address space, lists of
// host1x commands, and two engines that take their methods from them: NVDEC (decodes a picture) and VIC (scales,
// converts and combines pictures). Original NEXUS code. The methods, the picture parameters and the structures are
// NVIDIA's published ones (open-gpu-doc, classes/video, MIT); host1x's commands are Linux's (include/linux/host1x.h);
// VIC's structure for this chip, and how a program that runs on the console fills all of them in, were read in averne's
// FFmpeg port (GPL-2.0-or-later); no code was taken from it. docs/stage2/VIDEO.md.
#pragma once

#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "gpu/gpu.h"
#include "video/h264.h"
#include "video/vp9.h"

namespace nexus::video {

// The addresses the video engines use: nvmap buffers mapped by MAP_BUFFER.
class IoSpace {
public:
    // The address of a buffer (the same one while it stays mapped); 0: no room.
    u32 Map(u32 handle, const gpu::NvMapObject& o);
    bool Unmap(u32 handle); // one of the times it was mapped
    bool Read(u64 addr, void* dst, size_t n) const { return Access(addr, n, [&](GuestMemory& m, u64 at, size_t from, size_t k) { return m.Read(at, static_cast<u8*>(dst) + from, k); }); }
    bool Write(u64 addr, const void* src, size_t n) const { return Access(addr, n, [&](GuestMemory& m, u64 at, size_t from, size_t k) { return m.Write(at, static_cast<const u8*>(src) + from, k); }); }

private:
    struct Range { u32 handle = 0, times = 0; u64 size = 0, addr = 0; std::shared_ptr<GuestMemory> memory; };
    template <typename F> bool Access(u64 addr, size_t n, F&& f) const {
        std::lock_guard<std::mutex> g(lock_);
        size_t done = 0;
        while (done < n) { // (a surface may go on in the next buffer only if that is mapped right after it)
            auto it = ranges_.upper_bound(addr + done);
            if (it == ranges_.begin()) return false;
            --it;
            const u64 in = addr + done - it->first;
            if (in >= it->second.size) return false;
            const size_t k = std::min<size_t>(n - done, it->second.size - in);
            if (f(*it->second.memory, it->second.addr + in, done, k) != MemFault::None) return false;
            done += k;
        }
        return true;
    }
    mutable std::mutex lock_;
    std::map<u64, Range> ranges_;
};

// A picture surface as both engines describe it.
struct PlaneLayout {
    bool block_linear = true;
    u32 block_height_log2 = 1;
    u32 pitch = 0; // bytes
};
bool ReadPlane(const IoSpace& io, u64 addr, const PlaneLayout& l, u32 bytes, u32 rows, u8* out);        // rows of `bytes`
bool WritePlane(const IoSpace& io, u64 addr, const PlaneLayout& l, u32 bytes, u32 rows, const u8* in);

class Engine {
public:
    virtual ~Engine() = default;
    void Method(u32 offset, u32 value) { // `offset` in bytes
        if (offset / 4 < 0x400) regs_[offset / 4] = value;
        if (offset == 0x300) Execute();
    }
    std::function<void(const std::string&)> report; // what it could not do
protected:
    explicit Engine(IoSpace& io) : io_(io) {}
    virtual void Execute() = 0;
    u32 Reg(u32 offset) const { return regs_[offset / 4]; }
    u64 Address(u32 offset) const { return u64{Reg(offset)} << 8; }
    template <typename T> T Load(u64 addr) const { T v{}; io_.Read(addr, &v, sizeof v); return v; }
    void Report(const std::string& what) { if (report) report(what); }
    IoSpace& io_;
private:
    u32 regs_[0x400] = {};
};

class Nvdec final : public Engine {
public:
    explicit Nvdec(IoSpace& io) : Engine(io) {}
private:
    void Execute() override;
    std::string H264();
    std::string Vp9();
    void Status(u32 blocks, bool failed);
    struct Kept { std::shared_ptr<H264Picture> h264; std::shared_ptr<Vp9Picture> vp9; u64 used = 0; };
    Kept& Keep(u64 luma);                 // the picture that was decoded to this address
    std::map<u64, Kept> pictures_;
    std::map<u64, std::shared_ptr<const Vp9Picture>> motion_, segments_; // by the address of the buffer they stand for
    u64 clock_ = 0;
};

class Vic final : public Engine {
public:
    explicit Vic(IoSpace& io) : Engine(io) {}
private:
    void Execute() override;
};

// Both engines behind their channels, each with a thread of its own when the GPU has one.
class Host1x {
public:
    explicit Host1x(std::shared_ptr<gpu::Gpu> gpu);
    ~Host1x() { Stop(); }
    IoSpace io;
    void Start(std::function<void(bool)> busy); // from now on work runs on the threads; `busy`: there is some, or none left
    void Stop();
    struct Increment { u32 id, count; };
    // Runs the commands (gathers in order) in the class the channel belongs to.
    void Submit(u32 channel_class, std::vector<std::vector<u32>> gathers, std::vector<Increment> increments);
    // Waits until the syncpoint is there or there is no more work. True: it is there.
    bool WaitFor(u32 id, u32 threshold);
    std::function<void(const std::string&)> report;

private:
    struct Job { u32 cls = 0; std::vector<std::vector<u32>> gathers; std::vector<Increment> increments; };
    struct Worker { std::thread thread; std::deque<Job> jobs; bool running = false; };
    void Run(const Job& job);
    void Work(Worker& w);
    void WaitSyncpoint(u32 id, u32 threshold);
    bool Any() const { return workers_[0].running || workers_[1].running || !workers_[0].jobs.empty() || !workers_[1].jobs.empty(); }
    std::shared_ptr<gpu::Gpu> gpu_;
    Nvdec nvdec_;
    Vic vic_;
    Worker workers_[2]; // NVDEC, VIC
    std::mutex lock_;
    std::condition_variable wake_, done_;
    bool threaded_ = false, stop_ = false;
    std::function<void(bool)> busy_;
};

} // namespace nexus::video
