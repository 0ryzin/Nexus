// SPDX-License-Identifier: GPL-3.0-or-later
#include "common/memory_use.h"
#include "memory/address_space.h"
#include "fs/storage.h"
#include "common/named_thread.h"
#include "abi/perf_log.h"

#include <algorithm>
#include <filesystem>
#include <numeric>

namespace nexus::abi {
namespace {
constexpr double kLine = 10; // seconds of play
constexpr double kMiB = 1024.0 * 1024.0;
double Ms(u64 ns) { return static_cast<double>(ns) / 1e6; }
} // namespace

double PerfLog::Low1(std::vector<float> ms) {
    if (ms.empty()) return 0;
    const size_t n = std::max<size_t>(ms.size() / 100, 1);
    std::nth_element(ms.begin(), ms.begin() + static_cast<std::ptrdiff_t>(n - 1), ms.end(), std::greater<float>());
    const double t = std::accumulate(ms.begin(), ms.begin() + static_cast<std::ptrdiff_t>(n), 0.0) / static_cast<double>(n);
    return t > 0 ? 1000 / t : 0;
}

std::string PerfLog::Open(const std::string& path, const std::string& head) {
    const std::filesystem::path p(std::u8string(path.begin(), path.end()));
    std::filesystem::path old = p;
    old += ".old";
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    std::filesystem::rename(p, old, ec);
#ifdef _WIN32
    file_ = _wfopen(p.c_str(), L"w");
#else
    file_ = std::fopen(p.c_str(), "w");
#endif
    if (!file_) return "the performance log cannot be written";
    std::fprintf(file_, "%s\n   play s  frames     fps  1%%low  worst ms  >50ms   cpu %%  gpu ms/f  gpu wait %%  waits/frame  draws/frame  programs  pipelines  shaders ms   RAM MiB  PC free  VRAM MiB  game (of)     driver  buffers  code  %% of a processor, by thread\n", head.c_str());
    std::fflush(file_);
    begin_ = line_ = last_ = clock::now();
    host_before_ = HostStats::Now();
    first_memory_ = host_before_.memory;
    work_before_ = work_first_ = Work::Now();
    for (const char* t : {"graphics", "core 0", "core 1", "core 2"}) samplers_.push_back(std::make_unique<ThreadSampler>(t));
    return "";
}
void PerfLog::Frame(double ms, u64 draws) {
    ThreadSampler::heavy_now = draws >= kHeavy; // (the next one is like this one)
    ThreadSampler::picture_at = std::chrono::duration_cast<std::chrono::milliseconds>(clock::now().time_since_epoch()).count();
    std::lock_guard<std::mutex> l(m_);
    frames_.push_back(static_cast<float>(ms));
    Slow s{std::chrono::duration<double>(clock::now() - begin_).count(), ms, Work::Now()};
    const Work::All now = s.work;
    for (unsigned k = 0; k < Work::kKinds; ++k) { s.work[k].times -= work_before_[k].times; s.work[k].ns -= work_before_[k].ns; s.work[k].bytes -= work_before_[k].bytes; }
    work_before_ = now;
    if (draws >= kHeavy) {
        ++heavy_frames_;
        heavy_draws_ += draws;
        heavy_ms_ += ms;
        for (unsigned k = 0; k < Work::kKinds; ++k) { work_heavy_[k].times += s.work[k].times; work_heavy_[k].ns += s.work[k].ns; work_heavy_[k].bytes += s.work[k].bytes; }
    }
    constexpr size_t kKept = 24;
    if (ms > 60 && (slowest_.size() < kKept || ms > slowest_.back().ms)) {
        slowest_.insert(std::upper_bound(slowest_.begin(), slowest_.end(), ms, [](double x, const Slow& o) { return x > o.ms; }), s);
        if (slowest_.size() > kKept) slowest_.pop_back();
    }
}
std::string PerfLog::Made(const Work::All& of, double frames) {
    std::string s;
    for (unsigned k = 0; k < Work::kKinds; ++k) {
        if (!of[k].times) continue;
        char b[120];
        int n = std::snprintf(b, sizeof b, "%s%s %.3g", s.empty() ? "" : "; ", Work::Name(k), static_cast<double>(of[k].times) / frames);
        if (of[k].ns) n += std::snprintf(b + n, sizeof b - static_cast<size_t>(n), ", %.2f ms", Ms(of[k].ns) / frames);
        if (of[k].bytes) std::snprintf(b + n, sizeof b - static_cast<size_t>(n), ", %.2f MiB", static_cast<double>(of[k].bytes) / kMiB / frames);
        s += b;
    }
    return s;
}
void PerfLog::Paused() { last_ = clock::now(); }
void PerfLog::Tick(const Counters& now, bool running) {
    if (!file_) return;
    const auto t = clock::now();
    const double passed = std::chrono::duration<double>(t - last_).count();
    last_ = t;
    latest_ = now;
    if (running) { played_ += passed; line_played_ += passed; }
    if (line_played_ >= kLine) Write(now, line_played_);
}
void PerfLog::Write(const Counters& now, double seconds) {
    std::vector<float> f;
    { std::lock_guard<std::mutex> l(m_); f.swap(frames_); }
    const HostStats host = HostStats::Now();
    const mem::GuestRam guest = mem::MeasureGuestRam();
    const MemoryUse& use = MemoryUse::Of();
    const double wall = std::chrono::duration<double>(clock::now() - line_).count();
    const u64 slow = static_cast<u64>(std::count_if(f.begin(), f.end(), [](float x) { return x > 50; }));
    std::string threads;
    const auto times = NamedThread::Times();
    for (const auto& [name, t] : times) {
        double before = 0;
        for (const auto& [n, b] : threads_before_) if (n == name && b <= t) before = b;
        char one[48];
        std::snprintf(one, sizeof one, "%s%s %.0f", threads.empty() ? "" : ", ", name.c_str(), wall > 0 ? (t - before) / wall * 100 : 0);
        threads += one;
    }
    threads_before_ = times;
    const double draws = f.empty() ? 0 : static_cast<double>(now.draws - before_.draws) / static_cast<double>(f.size());
    std::fprintf(file_, "%9.0f %7zu %7.1f %6.1f %9.1f %6llu %7.0f %9.2f %11.1f %12.1f %12.0f %9llu %10llu %11.1f %9.0f %8.0f %9.0f %5.0f %5.0f %10.0f %8.0f %5.0f  %s\n", played_, f.size(), seconds > 0 ? static_cast<double>(f.size()) / seconds : 0, Low1(f),
                 f.empty() ? 0.0 : static_cast<double>(*std::max_element(f.begin(), f.end())), static_cast<unsigned long long>(slow), wall > 0 ? (host.cpu - host_before_.cpu) / wall * 100 : 0,
                 f.empty() ? 0 : Ms(now.gpu_busy_ns - before_.gpu_busy_ns) / static_cast<double>(f.size()),
                 wall > 0 ? Ms(now.gpu_wait_ns - before_.gpu_wait_ns) / wall / 10 : 0, f.empty() ? 0 : static_cast<double>(now.gpu_waits - before_.gpu_waits) / static_cast<double>(f.size()), draws, static_cast<unsigned long long>(now.programs - before_.programs),
                 static_cast<unsigned long long>(now.pipelines - before_.pipelines), Ms(now.program_ns - before_.program_ns + now.pipeline_ns - before_.pipeline_ns), static_cast<double>(host.memory) / kMiB, static_cast<double>(HostStats::Free()) / kMiB,
                 static_cast<double>(now.video_memory) / kMiB, static_cast<double>(guest.resident) / kMiB, static_cast<double>(guest.size) / kMiB, static_cast<double>(use.taken_in) / kMiB,
                 static_cast<double>(use.device_buffers) / kMiB, static_cast<double>(use.code) / kMiB, threads.c_str());
    std::fflush(file_);
    most_memory_ = std::max(most_memory_, host.memory);
    most_video_ = std::max(most_video_, now.video_memory);
    all_.insert(all_.end(), f.begin(), f.end());
    before_ = now;
    host_before_ = host;
    line_ = clock::now();
    line_played_ = 0;
}
void PerfLog::Close() {
    if (!file_) return;
    if (line_played_ > 1) Write(latest_, line_played_);
    const double total = std::accumulate(all_.begin(), all_.end(), 0.0);
    std::vector<float> sorted = all_;
    std::sort(sorted.begin(), sorted.end());
    std::fprintf(file_, "\nplayed %.0f s, %zu frames, %.1f fps, 1%% low %.1f fps; a frame: median %.1f ms, slowest %.1f ms, over 50 ms %lld times\n", played_, all_.size(), total > 0 ? static_cast<double>(all_.size()) * 1000 / total : 0,
                 Low1(all_), sorted.empty() ? 0.0 : static_cast<double>(sorted[sorted.size() / 2]), sorted.empty() ? 0.0 : static_cast<double>(sorted.back()),
                 static_cast<long long>(sorted.end() - std::upper_bound(sorted.begin(), sorted.end(), 50.0f)));
    std::fprintf(file_, "made while playing: %llu programs in %.0f ms, %llu pipelines in %.0f ms (the slowest %.0f ms), %llu draws left out meanwhile\nread: %.0f MiB of the game's data, for which its threads waited %.0f ms (the longest %.0f ms)\nRAM: %.0f MiB at the start, %.0f MiB at most; VRAM: %.0f MiB at most\n",
                 static_cast<unsigned long long>(latest_.programs), Ms(latest_.program_ns), static_cast<unsigned long long>(latest_.pipelines), Ms(latest_.pipeline_ns), Ms(latest_.pipeline_worst_ns), static_cast<unsigned long long>(latest_.left_out), static_cast<double>(latest_.read_bytes) / kMiB, Ms(latest_.read_ns), Ms(latest_.read_worst_ns),
                 static_cast<double>(first_memory_) / kMiB, static_cast<double>(most_memory_) / kMiB, static_cast<double>(most_video_) / kMiB);
    std::fprintf(file_, "the game asked for each of its frames to stay: %llu one refresh, %llu two, %llu three, %llu more\n", held[0], held[1], held[2], held[3]);
    if (const auto& d = fs::FileStorage::stats; d.reads)
        std::fprintf(file_, "the disk, since the program began: %llu reads, %.0f MiB, %.2f ms each (the longest %.0f ms); %llu pieces of 1 MiB were read ahead, %llu of them for nothing; %.0f MiB that earlier runs needed were read at the start\n", static_cast<unsigned long long>(d.reads),
                     static_cast<double>(d.bytes) / kMiB, Ms(d.ns) / static_cast<double>(d.reads), Ms(d.worst_ns), static_cast<unsigned long long>(d.ahead), static_cast<unsigned long long>(d.unused), static_cast<double>(d.early) / kMiB);
    if (!waits.empty()) std::fprintf(file_, "%s\n", waits.c_str());
    if (!all_.empty()) {
        Work::All w = Work::Now();
        for (unsigned k = 0; k < Work::kKinds; ++k) { w[k].times -= work_first_[k].times; w[k].ns -= work_first_[k].ns; w[k].bytes -= work_first_[k].bytes; }
        std::fprintf(file_, "\nin a frame, on average: %s\n", Made(w, static_cast<double>(all_.size())).c_str());
    }
    if (heavy_frames_) {
        const double n = static_cast<double>(heavy_frames_);
        std::fprintf(file_, "in the %llu pictures with %llu draws and launches or more (%.0f on average, %.1f ms each): %s\n", static_cast<unsigned long long>(heavy_frames_), static_cast<unsigned long long>(kHeavy),
                     static_cast<double>(heavy_draws_) / n, heavy_ms_ / n, Made(work_heavy_, n).c_str());
    }
    if (!slowest_.empty()) std::fprintf(file_, "the slowest frames, and what was done in each (some of it at the same time, by other threads):\n");
    for (const Slow& s : slowest_) std::fprintf(file_, "    %7.1f s: %7.1f ms: %s\n", s.at, s.ms, Made(s.work, 1).c_str());
    for (size_t k = 0; k < samplers_.size(); ++k) if (const std::string l = samplers_[k]->List(k ? 20 : 60); !l.empty()) std::fprintf(file_, "%s\n", l.c_str());
    if (!samplers_.empty()) if (const std::string l = samplers_[0]->List(90, ThreadSampler::Of::Heavy); !l.empty()) std::fprintf(file_, "%s\n", l.c_str());
    for (const auto& w : samplers_) if (const std::string l = w->List(24, ThreadSampler::Of::Slow); !l.empty()) std::fprintf(file_, "%s\n", l.c_str());
    samplers_.clear();
    ThreadSampler::picture_at = 0;
    std::fclose(file_);
    file_ = nullptr;
}
} // namespace nexus::abi
