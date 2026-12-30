// SPDX-License-Identifier: GPL-3.0-or-later
// The performance of a session, measured while it runs: a line for every ten seconds of play and a summary at the end, in
// log/independent_performance_<title id>.txt of the engine's data folder (the one before it is kept as .old). For comparing builds and
// computers: docs/PERFORMANCE.md says what each column is. No keys, no file names. Original NEXUS code.
#pragma once
#include <chrono>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "common/host_stats.h"
#include "common/thread_sampler.h"
#include "common/types.h"
#include "common/work.h"

namespace nexus::abi {

class PerfLog {
public:
    // What has been counted since the session began.
    struct Counters {
        u64 gpu_waits = 0;                // how often
        u64 gpu_wait_ns = 0;              // the renderer waited for the graphics device
        u64 gpu_busy_ns = 0;              // the graphics device worked (0: not known)
        u64 batches = 0, draws = 0;
        u64 programs = 0, program_ns = 0; // shader programs translated while playing
        u64 pipelines = 0, pipeline_ns = 0, pipeline_worst_ns = 0, left_out = 0; // (draws left out while theirs was made); pipelines made while playing
        u64 read_bytes = 0, read_ns = 0, read_worst_ns = 0; // the game's data; the time is what its threads waited
        u64 video_memory = 0;             // bytes of video memory this process has (now)
    };
    unsigned long long held[4] = {}; // frames that the game wants to stay 1, 2, 3 and more refreshes
    std::string waits; // why the renderer waited, for the summary
    struct Line { double seconds = 0, fps = 0, low1 = 0, worst_ms = 0, cpu = 0, wait = 0; u64 frames = 0, slow = 0, programs = 0, pipelines = 0, memory = 0, video = 0; double shader_ms = 0; };

    ~PerfLog() { Close(); }
    std::string Open(const std::string& path, const std::string& head); // "" or why not
    void Frame(double ms, u64 draws = 0); // `draws`: draws and launches in it
    static constexpr u64 kHeavy = 600; // so many are much to draw
    // (by the thread that shows frames)
    void Paused();                                         // what follows is not one long frame
    void Tick(const Counters& now, bool running);          // by the session's thread; writes a line when it is time
    void NewCounters() { before_ = {}; }                   // they start at nothing again (another program)
    void Close();                                          // the summary
    static double Low1(std::vector<float> ms);             // the frame rate of the slowest hundredth of the frames

private:
    using clock = std::chrono::steady_clock;
    void Write(const Counters& now, double seconds);
    static std::string Made(const Work::All& of, double frames); // what was done, for each of so many frames
    struct Slow { double at = 0, ms = 0; Work::All work{}; };
    std::vector<Slow> slowest_;          // of the frames, with what was done in each
    Work::All work_before_{}, work_first_{}, work_heavy_{};
    u64 heavy_frames_ = 0, heavy_draws_ = 0;
    double heavy_ms_ = 0;
    std::vector<std::unique_ptr<ThreadSampler>> samplers_; // of the graphics thread and the busiest cores
    std::vector<std::pair<std::string, double>> threads_before_;
    std::mutex m_;
    std::vector<float> frames_, all_;
    std::FILE* file_ = nullptr;
    clock::time_point begin_{}, line_{}, last_{};
    double played_ = 0, line_played_ = 0;
    Counters before_, latest_;
    HostStats host_before_;
    u64 most_memory_ = 0, most_video_ = 0, first_memory_ = 0;
};

} // namespace nexus::abi
