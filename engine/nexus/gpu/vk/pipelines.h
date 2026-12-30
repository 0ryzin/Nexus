// SPDX-License-Identifier: GPL-3.0-or-later
// Vulkan pipelines, made from what is written here alone: the programs and a description of the fixed state. The
// descriptions are kept on disk (gpu/vk/disk_cache.h), so that the pipelines a game used before are made before it
// starts instead of at their first draw. Original NEXUS code.
#pragma once
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "common/work.h"
#include "common/patience.h"
#include "gpu/shader/cache.h"
#include "gpu/vk/device.h"

namespace nexus::gpu::vk {

using ShaderPtr = std::shared_ptr<const shader::CompiledShader>;

// Everything a graphics pipeline has besides its programs. (Viewports, scissors, blend constants, line width, the
// stencil's masks and reference, depth bias and bounds, and the window rectangles are set per draw.)
struct GraphicsState {
    u32 topology = 0, patch_points = 0, restart = 0, viewports = 1, windows = 0, windows_exclusive = 0; // patch_points 0: no tessellation
    u32 depth_clamp = 0, discard = 0, polygon_mode = 0, depth_bias = 0, cull_mode = 0, front_face = 0;
    u32 smooth_lines = 0, provoking_last = 0, conservative = 0, negative_one_to_one = 0;
    u32 samples = 1, min_shading = 0 /* a float's bits */, sample_mask = ~0u, alpha_to_coverage = 0, alpha_to_one = 0, custom_positions = 0;
    u32 positions[4] = {}; // a byte per sample: x 3:0, y 7:4
    u32 depth_test = 0, depth_write = 0, depth_op = 0, stencil_test = 0, depth_bounds = 0;
    u32 stencil[2][4] = {}; // front, back: failOp, passOp, depthFailOp, compareOp
    u32 logic = 0, logic_op = 0;
    std::vector<u32> targets;   // the render pass: a format for each location (0: none), the depth format, the samples
    std::vector<VkPipelineColorBlendAttachmentState> blend; // for each location
    std::vector<VkVertexInputBindingDescription> bindings;
    std::vector<VkVertexInputAttributeDescription> attributes;

    void Write(std::vector<u32>& words) const;
    // False if the words are not a description (they come from a file).
    bool Read(const std::vector<u32>& words);
};

// A pipeline as it is kept: its programs by their keys in the shader cache, and the state's words (none: compute).
struct PipelineRecord {
    std::vector<u64> shaders;
    std::vector<u32> state;
    auto operator<=>(const PipelineRecord&) const = default;
};
class PipelineList { // (used by the renderer and by the thread that writes the cache)
public:
    void Add(PipelineRecord r) { std::lock_guard<std::mutex> l(m_); if (seen_.insert(r).second) all_.push_back(std::move(r)); }
    std::vector<PipelineRecord> All() const { std::lock_guard<std::mutex> l(m_); return all_; }
    size_t size() const { std::lock_guard<std::mutex> l(m_); return all_.size(); }

private:
    mutable std::mutex m_;
    std::set<PipelineRecord> seen_;
    std::vector<PipelineRecord> all_; // in the order of their first use
};

struct Pipeline {
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkRenderPass render_pass = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
};

class Pipelines {
public:
    explicit Pipelines(Device& dev) : dev_(dev) {}
    ~Pipelines();
    Pipelines(const Pipelines&) = delete;
    Pipelines& operator=(const Pipelines&) = delete;

    // The pipeline, from before or made now; null and why.
    // With `later`, one that is not there may be made by other threads: then *later is set and nothing is returned
    // (it is asked for again with the next such draw).
    const Pipeline* Graphics(const GraphicsState& s, const std::vector<ShaderPtr>& shaders, std::string& why, bool* later = nullptr, bool wait_a_little = false);
    Patience patience; // with `wait_a_little`: how long it may take before it is left for later
    const Pipeline* Compute(const ShaderPtr& shader, std::string& why);
    // `targets` as in GraphicsState.
    VkRenderPass RenderPass(const std::vector<u32>& targets, std::string& why);

    // Where new ones are noted (none: nowhere).
    std::shared_ptr<PipelineList> list;
    // Makes the pipelines of `records` whose programs are in `cache`, with several threads. `progress` hears how many
    // are done; when it returns false, the rest is left. How many were made.
    size_t Prebuild(const std::vector<PipelineRecord>& records, const shader::ShaderCache& cache, const std::function<bool(u32 done, u32 total)>& progress = {});

    size_t size() const { return graphics_.size() + compute_.size(); }
    // The setting "compile shaders in the background while playing": what may wait for its pipeline is up to the caller.
    bool background = false;
    bool lose_minus_one = false; // (tests: a driver that takes no depths below 0)
    unsigned helpers = 0; // threads for it (0: by the processor)
    size_t waiting() const { return pending_.size(); }
    int moment_ms = 4;                             // what is there sooner needs nothing quick
    size_t replaced() const { return replaced_.size(); }
    size_t quick() const { return quick_; }        // made without optimisation first
    u64 quick_ns() const { return quick_ns_; }
    u64 made_ns() const { return made_ns_; }       // how long making those took
    u64 worst_ns() const { return worst_ns_; }     // the slowest of them
    size_t made_in_draws() const { return made_; } // those that were not there when a draw or dispatch asked

private:
    // One that other threads make. Only the renderer's thread touches the maps; helpers take jobs and mark them done.
    struct Job { bool compute = false; GraphicsState state; std::vector<ShaderPtr> shaders; VkRenderPass pass = VK_NULL_HANDLE; Pipeline made; std::string why; bool done = false, quick = false; };
    void Help(bool urgent);
    // The good one that is being made, or one without optimisation, whichever is there first (the renderer's thread waits): null when
    // it is the good one, or neither can be made. It has a thread of its own: the others can be busy for seconds.
    std::shared_ptr<Job> Quick(const std::shared_ptr<Job>& good);
    std::deque<std::shared_ptr<Job>> urgent_;    // under m_
    std::vector<std::shared_ptr<Job>> not_used_; // those that came too late
    void StartHelpers();
    // What cannot be left out and is not there within a moment is made without optimisation by the renderer's thread, while a helper
    // makes the good one, which then takes its place.
    struct Better { Pipeline* place; std::shared_ptr<Job> job; };
    std::vector<Better> better_;
    std::vector<Pipeline> replaced_; // (work on its way may use them: kept to the end)
    u32 looked_ = 0;
    void TakeBetter();
    const Pipeline* Take(std::map<std::vector<u32>, std::shared_ptr<Job>>::iterator at, std::string& why);
    std::map<std::vector<u32>, std::shared_ptr<Job>> pending_;
    std::deque<std::shared_ptr<Job>> jobs_; // under m_, as Job::done
    std::mutex m_;
    std::condition_variable work_, finished_;
    bool stop_ = false;
    std::vector<std::thread> threads_;
    static std::vector<u32> KeyOf(const GraphicsState& s, const std::vector<ShaderPtr>& shaders);
    std::string Make(const GraphicsState* s, const std::vector<ShaderPtr>& shaders, VkRenderPass pass, Pipeline& out, bool quick = false) const; // (by any thread; quick: not optimised, for the time until the good one is there)
    void Destroy(Pipeline& p) const;
    void Note(const GraphicsState* s, const std::vector<ShaderPtr>& shaders);
    Device& dev_;
    std::map<std::vector<u32>, Pipeline> graphics_;
    std::map<const shader::CompiledShader*, Pipeline> compute_;
    std::map<std::vector<u32>, VkRenderPass> passes_;
    std::vector<ShaderPtr> keep_; // the programs, whose addresses are in the keys
    std::vector<u32> last_key_;
    size_t quick_ = 0;
    u64 quick_ns_ = 0;
    const Pipeline* last_ = nullptr;
    using clock = std::chrono::steady_clock;
    // (the time is what the renderer waited)
    void Made(clock::time_point from, bool count = true) {
        const u64 ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - from).count());
        made_ += count;
        made_ns_ += ns;
        Work::Did(Work::Pipelines, ns);
        worst_ns_ = std::max(worst_ns_.load(), ns);
    }
    std::atomic<size_t> made_{0}; // (read by the session's thread)
    std::atomic<u64> made_ns_{0}, worst_ns_{0};
};

} // namespace nexus::gpu::vk
