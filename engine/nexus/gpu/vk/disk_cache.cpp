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
constexpr char kListMagic[8] = {'N', 'X', 'D', 'R', 'A', 'W', '0', '1'}; // likewise

// Writes a file and puts it in the place of the old one in one step.
std::string Replace(const std::string& path, const char (&magic)[8], const std::vector<u8>& data) {
    const auto sum = Sha256::Hash(data);
    const std::string tmp = path + ".tmp";
    {
        std::ofstream f(PathOf(tmp), std::ios::binary);
        f.write(magic, sizeof magic);
        f.write(reinterpret_cast<const char*>(sum.data()), 32);
        f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        if (!f.flush()) return "cannot write " + tmp;
    }
    std::error_code ec;
    std::filesystem::rename(PathOf(tmp), PathOf(path), ec);
    return ec ? "cannot write " + path + ": " + ec.message() : "";
}
}

shader::CacheConfig ShaderConfig(const Device& dev) {
    shader::CacheConfig c;
    const Capabilities& caps = dev.caps();
    c.denorm = caps.denorm_mode;
    c.gather_nudge = caps.gather_nudge;
    c.wide_lanes = caps.wide_lanes;
    c.direct_images = caps.direct_images;
    c.texture_pool = caps.texture_pool;
    c.device = caps.device_name + " | " + caps.driver_name + (caps.direct_images ? " | images in place" : ""); // (files made for the other way are no use)
    return c;
}

DiskCache::DiskCache(Device& dev) : dev_(dev), shaders_(std::make_shared<shader::ShaderCache>(ShaderConfig(dev))) {}

std::string DiskCache::Load(const std::string& dir, const std::string& name, const std::function<void(u32, u32)>& progress) {
    std::error_code ec;
    std::filesystem::create_directories(PathOf(dir), ec);
    shader_file_ = dir + "/" + name + ".shaders";
    pipeline_file_ = dir + "/" + name + ".pipelines";
    list_file_ = dir + "/" + name + ".draws";
    std::string why, out;
    if (!shaders_->Load(shader_file_, &why, progress) && std::filesystem::exists(PathOf(shader_file_), ec)) { // none of it could be used: kept beside the new one
        std::filesystem::rename(PathOf(shader_file_), PathOf(shader_file_ + ".unread"), ec);
        why += " (NONE of the shaders of earlier runs could be used)";
    }
    saved_shaders_ = shaders_->carried().empty() ? shaders_->size() : 0; // (compiled again: to be written)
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
    out += "; " + LoadList();
    Measure();
    return out;
}
void DiskCache::Measure() {
    u64 all = 0;
    for (const std::string* p : {&shader_file_, &pipeline_file_, &list_file_}) {
        std::error_code ec;
        if (const auto n = std::filesystem::file_size(PathOf(*p), ec); !ec) all += n;
    }
    bytes_ = all;
}

// The list of pipelines: magic, SHA-256 of the rest, then for each its counts, its programs' keys and its state's words.
std::string DiskCache::LoadList() {
    std::ifstream f(PathOf(list_file_), std::ios::binary);
    std::vector<u8> d{std::istreambuf_iterator<char>(f), {}};
    if (d.empty()) return "no list of pipelines";
    if (d.size() < sizeof kListMagic + 32 || std::memcmp(d.data(), kListMagic, sizeof kListMagic) != 0) return "not a NEXUS list of pipelines";
    const std::vector<u8> data(d.begin() + sizeof kListMagic + 32, d.end());
    if (const auto sum = Sha256::Hash(data); std::memcmp(sum.data(), d.data() + sizeof kListMagic, 32) != 0) return "the list of pipelines is damaged";
    size_t at = 0, gone = 0;
    while (at + 8 <= data.size()) {
        u32 n[2];
        std::memcpy(n, &data[at], 8);
        at += 8;
        if (!n[0] || n[0] > 5 || n[1] > 4096 || data.size() - at < size_t{n[0]} * 8 + size_t{n[1]} * 4) return "the list of pipelines is damaged";
        PipelineRecord r;
        r.shaders.resize(n[0]);
        r.state.resize(n[1]);
        std::memcpy(r.shaders.data(), &data[at], size_t{n[0]} * 8);
        at += size_t{n[0]} * 8;
        if (n[1]) std::memcpy(r.state.data(), &data[at], size_t{n[1]} * 4);
        at += size_t{n[1]} * 4;
        for (u64& k : r.shaders) if (const auto it = shaders_->carried().find(k); it != shaders_->carried().end()) k = it->second; // (its programs were compiled again)
        // (its programs can be missing: a damaged file, another version. It stays, as they can come back, but it is not told as one that is ready)
        if (shaders_->size() && std::any_of(r.shaders.begin(), r.shaders.end(), [this](u64 k) { return !shaders_->Find(k); })) ++gone;
        pipelines_->Add(std::move(r));
    }
    saved_list_ = shaders_->carried().empty() ? pipelines_->size() : 0;
    without_programs_ = gone;
    return std::to_string(pipelines_->size()) + " pipelines used before" + (gone ? " (" + std::to_string(gone) + " of them of programs that are not there)" : "");
}
std::string DiskCache::SaveList() {
    const std::vector<PipelineRecord> all = pipelines_->All();
    if (all.size() == saved_list_) return {};
    std::vector<u8> data;
    const auto put = [&](const void* p, size_t n) { const auto* b = static_cast<const u8*>(p); data.insert(data.end(), b, b + n); };
    for (const PipelineRecord& r : all) {
        const u32 n[2] = {static_cast<u32>(r.shaders.size()), static_cast<u32>(r.state.size())};
        put(n, 8);
        put(r.shaders.data(), r.shaders.size() * 8);
        put(r.state.data(), r.state.size() * 4);
    }
    if (std::string e = Replace(list_file_, kListMagic, data); !e.empty()) return e;
    saved_list_ = all.size();
    return {};
}

std::string DiskCache::Save() {
    if (shader_file_.empty()) return {};
    std::lock_guard<std::mutex> g(saving_);
    std::string error;
    if (const size_t n = shaders_->size(); n != saved_shaders_) {
        if (!shaders_->Save(shader_file_, &error)) return error;
        saved_shaders_ = n;
    }
    if (error = SaveList(); !error.empty()) return error;
    const std::vector<u8> data = dev_.PipelineCacheData();
    Measure();
    if (data.size() < 32 || data.size() == saved_pipelines_) return {}; // (a driver without a cache of its own gives the header alone)
    if (std::string e = Replace(pipeline_file_, kMagic, data); !e.empty()) return e;
    saved_pipelines_ = data.size();
    Measure();
    return {};
}

} // namespace nexus::gpu::vk
