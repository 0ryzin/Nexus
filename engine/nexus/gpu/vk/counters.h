// SPDX-License-Identifier: GPL-3.0-or-later
// The 3D engine's counters (samples passed, invocations, primitives) and the reports that write them to
// guest memory. Each draw is counted with Vulkan queries; a report takes its place in the order of the
// recorded work and is written when that work has run, so asking for one waits for nothing.
//
// Counting costs time on a real GPU, and deko3d leaves the hardware's counters on for everything, so a
// kind of counter starts when the guest first clears or reports it. Programs use differences between
// reports (or a report after a clear), which this does not change. Original NEXUS code.
#pragma once

#include <functional>

#include <map>
#include <string>

#include "gpu/renderer.h"
#include "gpu/vk/device.h"

namespace nexus::gpu::vk {

class Counters {
public:
    explicit Counters(Device& dev) : dev_(dev) {}
    ~Counters();
    Counters(const Counters&) = delete;
    Counters& operator=(const Counters&) = delete;

    // SET_REPORT_SEMAPHORE_D REPORT numbers. Empty, or why this counter cannot be given.
    std::string Report(const ReportCall& r, AddressSpace& as);
    std::string Release(const ReportCall& r, AddressSpace& as); // a value that is no counter, now
    std::string Clear(u32 report);

    struct Queries {
        int samples = -1, statistics = -1; // query indices, or not counted
        bool tess = false, geometry = false;
        bool exact_input = false;          // the vertices and primitives below replace the queries' (converted topologies)
        u64 vertices = 0, primitives = 0;
    };
    // Queries for one draw, before it is recorded (this may submit the batch, and the batch's first query
    // records the resetting of all of them). `samples`: SET_ZPASS_PIXEL_COUNT.
    std::string Prepare(bool samples, Queries& q);
    std::string MakeRoom(); // before what an operation takes that must not outlive its batch: Prepare sends none off after this
    void Begin(VkCommandBuffer cmd, const Queries& q) const;
    void End(VkCommandBuffer cmd, const Queries& q) const;
    // After the draw has been recorded: its results are added when the batch has run.
    void Recorded(const Queries& q);

    // Transform feedback of one draw: primitives captured, and primitives there would have been.
    void AddFeedback(u64 written, u64 needed);
    // The bytes in buffer 0 (STREAMING_BYTE_COUNT).
    void SetFeedbackBytes(u64 bytes);
    // Reports not yet written that touch [lo, hi).
    std::function<void()> on_waiting; // one more place that is still to be written
    bool Pending(const AddressSpace& as, u64 lo, u64 hi) const;
    u64 samples() const; // counted by draws that have completed
    bool any_pending() const { return !waiting_.empty(); }
    // `f` writes `bytes` there (none: something else) once everything submitted has completed; until then it is pending.
    void Later(AddressSpace& as, u64 address, u32 bytes, std::function<void()> f, const u64* value = nullptr);
    bool ToCome(const AddressSpace& as, u64 address, u32 bytes, u64& value) const; // Renderer::ToCome
    // What is still to be written over `out`, the memory's bytes there now: each value and its time (`now` where it has none yet). Counts of
    // samples are not known: with `before` what is there stays (those of an earlier picture), else each is another number than the one before
    // it, so that what hangs on them is drawn. False: something else is to come.
    bool Overlay(const AddressSpace& as, u64 address, u32 bytes, u8* out, u64 now, bool before, bool& samples) const;
    const char* What(const AddressSpace& as, u64 lo, u64 hi) const; // for the log
    bool OnlySamples(const AddressSpace& as, u64 lo, u64 hi) const; // there is something to come there, and all of it is numbers of samples
    void Forget(const AddressSpace& as);

private:
    static constexpr u32 kQueries = 2048;
    std::string Want(u32 report);
    Device& dev_;
    VkQueryPool samples_ = VK_NULL_HANDLE, statistics_ = VK_NULL_HANDLE;
    u32 next_ = 0;
    bool samples_ready_ = false, statistics_ready_ = false; // reset in this batch
    VkQueryPipelineStatisticFlags bits_ = 0;
    bool count_samples_ = false, count_statistics_ = false;
    u64 value_[32] = {};
    struct Waiting { AddressSpace* as; u64 address; u32 bytes; bool known = false; u64 value = 0; bool samples = false; u64 time = 0; const char* what = "a signal"; };
    std::map<u64, Waiting> waiting_;
    u64 next_id_ = 0;

public:
    u64 ever() const { return next_id_; } // places so far
};

} // namespace nexus::gpu::vk
