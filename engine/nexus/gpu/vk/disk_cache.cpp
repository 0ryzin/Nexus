// SPDX-License-Identifier: GPL-3.0-or-later
// The shader and pipeline files of a game (gpu/vk/disk_cache.h). Original NEXUS code; the driver's data
// starts with the header the Vulkan specification gives it (10.7.3, "Pipeline Cache Header").
#include "gpu/vk/disk_cache.h"

#include <cstring>
#include <fstream>
#include <iterator>

#include "common/paths.h"
#include "common/sha256.h"

namespace nexus::gpu::vk {
namespace {
constexpr char kMagic[8] = {'N', 'X', 'P', 'I', 'P', 'E', '0', '1'}; // then the SHA-256 of the data, and the data
}

DiskCache::DiskCache(Device& dev) : dev_(dev) {
    shader::CacheConfig c;
    const Capabilities& caps = dev.caps();
    c.denorm = caps.denorm_mode;
    c.gather_nudge = caps.gather_nudge;
    c.wide_lanes = caps.wide_lanes;
    c.device = caps.device_name + " | " + caps.driver_name;
    shaders_ = std::make_shared<shader::ShaderCache>(c);
}

std::string DiskCache::Load(const std::string& dir, const std::string& name, const std::function<void(u32, u32)>& progress) {
    std::error_code ec;
    std::filesystem::create_directories(PathOf(dir), ec);
    shader_file_ = dir + "/" + name + ".shaders";
    pipeline_file_ = dir + "/" + name + ".pipelines";
    std::string why, out;
    shaders_->Load(shader_file_, &why, progress);
    saved_shaders_ = shaders_->size();
    out = "shaders: " + why;

    std::ifstream f(PathOf(pipeline_file_), std::ios::binary);
    std::vector<u8> d{std::istreambuf_iterator<char>(f), {}};
    if (d.size() > sizeof kMagic + 32 && std::memcmp(d.data(), kMagic, sizeof kMagic) == 0) {
        const std::vector<u8> data(d.begin() + sizeof kMagic + 32, d.end());
        const auto sum = Sha256::Hash(data);
        // drivers trust the data they are given, so a damaged file must not reach them
        if (std::memcmp(sum.data(), d.data() + sizeof kMagic, 32) != 0) out += "; pipelines: the file is damaged";
        else if (!dev_.UsePipelineCache(data, why)) out += "; pipelines: " + why;
        else { out += "; pipelines: " + std::to_string(data.size() / 1024) + " KiB from the driver"; saved_pipelines_ = data.size(); }
    } else out += d.empty() ? "; pipelines: no file" : "; pipelines: not a NEXUS pipeline file";
    return out;
}

std::string DiskCache::Save() {
    if (shader_file_.empty()) return {};
    std::lock_guard<std::mutex> g(saving_);
    std::string error;
    if (const size_t n = shaders_->size(); n != saved_shaders_) {
        if (!shaders_->Save(shader_file_, &error)) return error;
        saved_shaders_ = n;
    }
    const std::vector<u8> data = dev_.PipelineCacheData();
    if (data.size() < 32 || data.size() == saved_pipelines_) return {}; // (a driver without a cache of its own gives the header alone)
    const auto sum = Sha256::Hash(data);
    const std::string tmp = pipeline_file_ + ".tmp";
    {
        std::ofstream f(PathOf(tmp), std::ios::binary);
        f.write(kMagic, sizeof kMagic);
        f.write(reinterpret_cast<const char*>(sum.data()), 32);
        f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        if (!f.flush()) return "cannot write " + tmp;
    }
    std::error_code ec;
    std::filesystem::rename(PathOf(tmp), PathOf(pipeline_file_), ec); // replaced in one step
    if (ec) return "cannot write " + pipeline_file_ + ": " + ec.message();
    saved_pipelines_ = data.size();
    return {};
}

} // namespace nexus::gpu::vk
