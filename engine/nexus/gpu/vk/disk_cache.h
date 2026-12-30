// SPDX-License-Identifier: GPL-3.0-or-later
// What a game's shaders and pipelines cost once is kept on disk for the next start: NEXUS's compiled
// shaders (gpu/shader/cache.h) and the driver's own pipeline cache, one pair of files for each game. Both
// belong to one version of the compiler, device and driver; anything else, and damaged files, are not
// used and are replaced. Original NEXUS code.
#pragma once
#include <algorithm>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include "gpu/shader/cache.h"
#include "gpu/vk/device.h"
#include "gpu/vk/pipelines.h"

namespace nexus::gpu::vk {

// What NEXUS's programs must be compiled for to run on the device.
shader::CacheConfig ShaderConfig(const Device& dev);

class DiskCache {
public:
    // The shader cache for this device; empty until Load.
    explicit DiskCache(Device& dev);
    const std::shared_ptr<shader::ShaderCache>& shaders() const { return shaders_; }

    // The pipelines used so far, for the renderer to add to (Pipelines::list) and to make before a game starts
    // (Pipelines::Prebuild): those of earlier runs after Load.
    const std::shared_ptr<PipelineList>& pipelines() const { return pipelines_; }

    // Reads the files of `name` (a title id) in `dir`. `progress` hears of the shaders done and in all.
    // Returns what was found, for the log; a missing or refused file is not an error.
    std::string Load(const std::string& dir, const std::string& name, const std::function<void(u32 done, u32 total)>& progress = {});
    // Writes them if anything was added since; "" or an error. Another thread may call it while the game runs.
    std::string Save();
    size_t ready() const { const size_t all = pipelines_->size(), gone = without_programs_.load(); return all - std::min(all, gone); } // pipelines kept whose programs are there too
    u64 bytes() const { return bytes_.load(); } // of the files, as last read or written

private:
    Device& dev_;
    std::shared_ptr<shader::ShaderCache> shaders_;
    std::shared_ptr<PipelineList> pipelines_ = std::make_shared<PipelineList>();
    std::string LoadList();
    std::string SaveList();
    std::string shader_file_, pipeline_file_, list_file_;
    std::mutex saving_;
    size_t saved_shaders_ = 0, saved_list_ = 0;
    u64 saved_pipelines_ = 0;
    std::atomic<u64> bytes_{0};
    std::atomic<size_t> without_programs_{0};
    void Measure();
};

} // namespace nexus::gpu::vk
