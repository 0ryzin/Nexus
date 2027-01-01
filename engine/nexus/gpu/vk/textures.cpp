// SPDX-License-Identifier: GPL-3.0-or-later
// Textures and samplers of one draw or launch. Original NEXUS code; see textures.h. (Moved out of
// renderer.cpp so that draws and compute launches share it.)
#include "gpu/vk/textures.h"
#include "gpu/vk/recoder.h"
#include "gpu/vk/tiler.h"
#include "common/quick_hash.h"

#include <algorithm>
#include <optional>
#include <cstdio>
#include <cstring>

#include "gpu/gpu.h"
#include "gpu/surface_copy.h"
#include "gpu/texture.h"

namespace nexus::gpu::vk {

namespace {
u64 LevelBytes(const TextureLevel& lv) { return (u64{lv.width_el} * lv.height_el * lv.depth * lv.element_bytes + 15) & ~u64{15}; }
// What one level takes in the staging buffer: the guest's elements, or 32-bit floats for depth.
u64 UploadBytes(const TexturePlan& p, const TextureLevel& lv) {
    if (p.packed) return LevelBytes(lv); // (the blocks as they are: the graphics card does the rest)
    if (p.unpacked) return (u64{lv.width} * lv.height * lv.depth * p.unpacked + 15) & ~u64{15};
    if (p.depth || p.stencil) return (u64{lv.width_el} * lv.height_el * lv.depth * (p.stencil ? 1 : 4) + 15) & ~u64{15};
    return LevelBytes(lv);
}
// Every aspect of the image (barriers): a depth texture made from a render target can have a stencil too.
VkImageAspectFlags WholeAspect(const TexturePlan& p) {
    const bool stencil = p.format == VK_FORMAT_D24_UNORM_S8_UINT || p.format == VK_FORMAT_D32_SFLOAT_S8_UINT;
    if (!p.depth && !(p.stencil && stencil)) return VK_IMAGE_ASPECT_COLOR_BIT;
    return VK_IMAGE_ASPECT_DEPTH_BIT | (stencil ? VkImageAspectFlags(VK_IMAGE_ASPECT_STENCIL_BIT) : 0);
}
VkImageAspectFlags Aspect(const TexturePlan& p) { return p.stencil && p.format != VK_FORMAT_R8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT : p.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT; }
constexpr u64 kInPlaceBuffer = 4096; // (smaller ones are copied: nothing waits for them)
// How the card makes floats of a depth texture's texels (none: it is left to the processor; texture_plan.cpp, DepthTexel).
std::optional<Tiler::Part::What> DepthPart(u32 components, const Device& dev) {
    switch (components) {
    case 0x3a: return Tiler::Part::Low16;                     // Z16
    case 0x2a: case 0x2b: return Tiler::Part::Low24;          // X8Z24, S8Z24
    case 0x29: return Tiler::Part::High24;                    // Z24S8
    case 0x2f: if (dev.caps().depth_range_unrestricted) return Tiler::Part::Plain; break; // ZF32
    case 0x30: if (dev.caps().depth_range_unrestricted) return Tiler::Part::FloatWide; break; // ZF32_X24S8
    default: break;
    }
    return std::nullopt;
}
// Texels that are the same bytes in the image and in guest memory, in rows of whole words (gpu/vk/tiler.h).
bool Tileable(const TexturePlan& p, const Device& dev) {
    if (p.stencil || p.unpacked || p.cell.samples() > 1) return false;
    if (p.depth && (p.format != VK_FORMAT_D32_SFLOAT || !DepthPart(p.header.components, dev))) return false;
    for (const TextureLevel& lv : p.layout.level)
        if (!Tiler::Fits(lv.width_el * lv.element_bytes, lv.block_linear ? 0 : lv.pitch) || (!lv.block_linear && lv.depth > 1)) return false;
    return true;
}
void DestroyMs(Device& dev, const MsTexture& m) {
    const Functions& f = dev.fn();
    const VkDevice device = dev.device();
    for (const auto* list : {&m.ms, &m.flats})
        for (const SampleCopier::Side& s : *list)
            for (VkImageView v : {s.attachment, s.sampled}) if (v) f.vkDestroyImageView(device, v, nullptr);
    if (m.flat) f.vkDestroyImage(device, m.flat, nullptr);
    dev.FreeImage(m.memory);
}
} // namespace

namespace { const char* const kUnmapped = "a part of a texture is in unmapped GPU memory and reads as zeros"; }

std::string TextureSet::Plan(const u32 tic[8], const u32 tsc[8], const shader::ir::TexBinding& as_read, shader::AttrType kind, bool rect, KnownTexture& t) {
    if (std::string e = PlanTexture(tic, as_read, kind, dev_, t.plan); !e.empty()) return "texture " + e;
    if (!t.plan.left_out.empty()) t.notices.push_back(t.plan.left_out);
    if (t.plan.buffer) return {}; // no sampler: only fetched
    if (surfaces_ && surfaces_->recoder && surfaces_->recoder->Ready()) t.plan.Pack(dev_);
    if (std::string e = PlanSampler(tsc, t.plan, dev_.caps(), t.sampling, t.notices); !e.empty()) return "sampler " + e;
    if (rect != (!t.plan.header.normalized_coords || DecodeTsc(tsc).force_unnormalized)) return "a texture whose coordinates (normalised or not) differ from what the shader was compiled for";
    if (t.sampling.info.minFilter == VK_FILTER_LINEAR || t.sampling.info.magFilter == VK_FILTER_LINEAR || t.sampling.info.mipmapMode == VK_SAMPLER_MIPMAP_MODE_LINEAR) {
        const VkFormatProperties fp = dev_.FormatProperties(t.plan.format);
        if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)) {
            t.notices.push_back(std::string("textures of format ") + t.plan.storage.name + " are not filtered (the Vulkan device cannot)");
            t.sampling.info.magFilter = t.sampling.info.minFilter = VK_FILTER_NEAREST;
            t.sampling.info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            t.sampling.info.anisotropyEnable = VK_FALSE;
            t.sampling.reduction = VK_SAMPLER_REDUCTION_MODE_WEIGHTED_AVERAGE;
        }
    }
    if (t.sampling.reduction != VK_SAMPLER_REDUCTION_MODE_WEIGHTED_AVERAGE) {
        const VkFormatProperties fp = dev_.FormatProperties(t.plan.format);
        if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_MINMAX_BIT))
            t.sampling.reduction = VK_SAMPLER_REDUCTION_MODE_WEIGHTED_AVERAGE, t.notices.push_back(std::string("textures of format ") + t.plan.storage.name + " are averaged instead of taking the minimum or maximum (the Vulkan device cannot)");
    }
    t.sampler_key.assign(tsc, tsc + 8);
    t.sampler_key.push_back(t.plan.image_type | u32{t.plan.shadow} << 4 | u32{t.plan.integer || t.plan.stencil} << 5 | u32{t.plan.cube} << 6 | u32{t.sampling.info.minFilter == VK_FILTER_LINEAR} << 7 | u32{t.sampling.reduction != VK_SAMPLER_REDUCTION_MODE_WEIGHTED_AVERAGE} << 8);
    t.sampler_key.push_back(t.plan.header.min_lod_clamp | t.plan.header.mip_lod_bias << 16);
    return {};
}

// What a texture's descriptors come to, when it is read so.
std::string TextureSet::Find(std::shared_ptr<const KnownTexture>& known, const TextureDescriptors& d, const shader::ir::TexBinding& as_read, shader::AttrType kind, bool rect) {
    TextureCache::KnownKey key{};
    if (cache_) { // the same descriptors, read in the same way, were planned before
        std::copy(d.tic, d.tic + 8, key.begin());
        std::copy(d.tsc, d.tsc + 8, key.begin() + 8);
        key[16] = static_cast<u32>(as_read.dim) | u32{as_read.array} << 4 | u32{as_read.shadow} << 5 | u32{as_read.ms} << 6 | u32{rect} << 7 | static_cast<u32>(kind) << 8;
        key[17] = static_cast<u32>(as_id_);
        known = cache_->Known(key);
    }
    if (!known) {
        auto made = std::make_shared<KnownTexture>();
        if (std::string e = Plan(d.tic, d.tsc, as_read, kind, rect, *made); !e.empty())
            return e;
        known = made;
        if (cache_) cache_->Know(key, std::move(made));
    }
    return {};
}
std::string TextureSet::AddPooled(const TextureDescriptors& d, const shader::ir::TexBinding& use, u32 number) {
    std::shared_ptr<const KnownTexture> t;
    if (std::string e = Find(t, d, use, shader::AttrType::Float, false); !e.empty()) return e;
    Put(number, VK_SHADER_STAGE_VERTEX_BIT, *t);
    keep_.push_back(std::move(t));
    return {};
}

std::string TextureSet::Add(const shader::CompiledShader& sh, VkShaderStageFlagBits stage, const u32* regs, const ConstantBufferBinding* cbufs,
                            AddressSpace& as, int sampler_via_header, const ReadDescriptors* read) {
    if (read && read->memo && read->memo->planned) { // as for an earlier draw
        if (const auto* const p = static_cast<const Planned*>(read->memo->planned.get()); p->cache == cache_ && p->as_id == as_id_ && p->shader == &sh) {
            items_.insert(items_.end(), p->items.begin(), p->items.end());
            notices.insert(notices.end(), p->notices.begin(), p->notices.end());
            planned_.push_back(read->memo->planned);
            return {};
        }
    }
    const size_t first = items_.size(), first_kept = keep_.size(), first_notice = notices.size();
    items_.reserve(first + sh.textures.size());
    for (u32 r = 0; r < sh.textures.size(); ++r) {
        if (r >= kStageTextures) return "more than " + std::to_string(kStageTextures) + " textures in one stage";
        const auto& [handle, use] = sh.textures[r];
        if (!sh.iface.texture_absent.empty() && sh.iface.texture_absent.count(handle)) continue; // an array's element that holds none
        TextureDescriptors own;
        const TextureDescriptors* desc = read ? read->Find(handle, r) : nullptr; // (read for the compiler already)
        if (!desc) {
            std::string why;
            if (!ReadTextureDescriptors(regs, cbufs, sh.handle_exprs, as, handle, own, why, sampler_via_header)) return why;
            desc = &own;
        }
        const auto kind_it = sh.iface.texture_kind.find(handle);
        const shader::AttrType kind = kind_it == sh.iface.texture_kind.end() ? shader::AttrType::Float : kind_it->second;
        const bool rect = sh.iface.texture_rect.count(handle) != 0;
        shader::ir::TexBinding as_read = use;
        if (sh.iface.texture_compare.count(handle)) as_read.shadow = false; // (the program compares)
        std::shared_ptr<const KnownTexture> t;
        if (std::string e = Find(t, *desc, as_read, kind, rect); !e.empty())
            return e.starts_with("texture ") || e.starts_with("sampler ") ? e.substr(0, 8) + std::to_string(e[0] == 't' ? desc->tic_index : desc->tsc_index) + " (handle " + std::to_string(handle) + "): " + e.substr(8) : e;
        notices.insert(notices.end(), t->notices.begin(), t->notices.end());
        Put(sh.iface.texture_binding_base + r, stage, *t);
        keep_.push_back(std::move(t));
    }
    if (read && read->memo && cache_) {
        auto p = std::make_shared<Planned>();
        p->cache = cache_;
        p->as_id = as_id_;
        p->shader = &sh;
        p->items.assign(items_.begin() + static_cast<std::ptrdiff_t>(first), items_.end());
        p->known.assign(keep_.begin() + static_cast<std::ptrdiff_t>(first_kept), keep_.end());
        p->notices.assign(notices.begin() + static_cast<std::ptrdiff_t>(first_notice), notices.end());
        read->memo->planned = std::move(p);
    }
    return {};
}

// ---- the cache ----

std::vector<u64> TextureCache::Key(u64 as_id, const TexturePlan& p) {
    const TextureHeader& h = p.header;
    const TextureLayout& l = p.layout;
    std::vector<u64> k = {as_id, h.address, static_cast<u64>(p.format) | u64{p.packed} << 32, static_cast<u64>(p.image_type), u64{p.cube}, u64{p.depth}, h.components,
                          h.pitch, h.block_width_log2, h.block_height_log2, h.block_depth_log2, h.tile_width_in_gobs, u64{h.gob3d},
                          l.levels, l.layers, l.layer_stride, l.total_bytes, u64{p.stencil}, p.cell.x_log2, p.cell.y_log2};
    for (u32 i = 0; i < l.levels; ++i) {
        const TextureLevel& lv = l.level[i];
        k.insert(k.end(), {lv.offset, lv.width, lv.height, lv.depth, u64{lv.block_linear}, lv.pitch, lv.element_bytes, lv.Offset(1, 1, lv.depth > 1 ? 1 : 0)});
    }
    return k;
}

TextureCache::Entry* TextureCache::Find(const std::vector<u64>& key) {
    auto it = entries_.find(key);
    return it == entries_.end() ? nullptr : &it->second;
}

TextureCache::Entry* TextureCache::Insert(std::vector<u64> key, u64 tick) {
    if (bytes_ > budget_) { // those that were not used for longest, and not by this operation: several at once, for they are looked for among thousands
        std::vector<std::pair<u64, std::map<std::vector<u64>, Entry>::iterator>> old;
        for (auto it = entries_.begin(); it != entries_.end(); ++it) if (it->second.last_use != tick) old.push_back({it->second.last_use, it});
        std::sort(old.begin(), old.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        const VkDeviceSize keep = budget_ - budget_ / 32;
        for (const auto& [use, it] : old) {
            if (bytes_ <= keep) break;
            Release(it->second);
            entries_.erase(it);
            ++era_;
            ++evictions;
        }
    }
    Entry& e = entries_[key];
    e.key = std::move(key);
    e.last_use = tick;
    return &e;
}

void TextureCache::Release(Entry& e) {
    const Functions& f = dev_.fn();
    const VkDevice device = dev_.device();
    std::vector<VkImageView> views;
    for (auto& [k, v] : e.views) views.push_back(v);
    // after the batches that sample it (gpu/vk/device.h)
    dev_.Defer([&f, &dev = dev_, device, views, image = e.image, memory = e.memory, ms = e.ms] {
        DestroyMs(dev, ms);
        for (VkImageView v : views) f.vkDestroyImageView(device, v, nullptr);
        if (image) f.vkDestroyImage(device, image, nullptr);
        dev.FreeImage(memory);
    });
    bytes_ -= e.bytes;
    e = Entry{};
}

void TextureCache::Erase(const std::vector<u64>& key) {
    auto it = entries_.find(key);
    if (it == entries_.end()) return;
    Release(it->second);
    entries_.erase(it);
    ++era_;
}

void TextureCache::Forget(u64 as_id) {
    ++era_;
    known_.clear();
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (it->first[0] == as_id) { Release(it->second); it = entries_.erase(it); }
        else ++it;
    }
}

void TextureCache::Clear() {
    for (auto& [k, e] : entries_) Release(e);
    entries_.clear();
    known_.clear();
    ++era_;
}

TextureCache::~TextureCache() { Clear(); }

std::shared_ptr<const KnownTexture> TextureCache::Known(const KnownKey& k) const {
    const auto it = known_.find(k);
    return it == known_.end() ? nullptr : it->second;
}
void TextureCache::Know(const KnownKey& k, std::shared_ptr<const KnownTexture> t) {
    if (known_.size() >= 16384) known_.clear();
    known_.emplace(k, std::move(t));
}

// ---- one operation's textures ----

namespace {
std::string OneImage(Device& dev, const TexturePlan& p, bool flat, VkImage& image, ImageMemory& memory, VkDeviceSize& bytes) {
    const Functions& f = dev.fn();
    const VkDevice device = dev.device();
    auto failr = [](const char* what, VkResult r) { return std::string(what) + " failed: " + ResultName(r); };
    const TextureLayout& l = p.layout;
    const bool ms = p.cell.samples() > 1;
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = p.image_type;
    ii.format = p.format;
    if (p.cube) ii.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    ii.extent = {l.level[0].width, l.level[0].height, l.level[0].depth};
    ii.mipLevels = l.levels;
    ii.arrayLayers = l.layers;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (ms) { // the samples are drawn into the image from its flat companion
        const VkImageUsageFlags attach = p.depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        if (CopyFormat(p.format) != p.format) ii.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        if (!flat) {
            ii.extent = {l.level[0].width >> p.cell.x_log2, l.level[0].height >> p.cell.y_log2, 1};
            ii.samples = static_cast<VkSampleCountFlagBits>(p.cell.samples());
            ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | attach;
        }
        VkImageFormatProperties ip{};
        const VkResult r = f.vkGetPhysicalDeviceImageFormatProperties(dev.physical(), ii.format, ii.imageType, ii.tiling, ii.usage, ii.flags, &ip);
        if (r || !(ip.sampleCounts & ii.samples)) return "the Vulkan device has no " + std::to_string(ii.samples) + "-sample textures of format " + p.storage.name;
    }
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (VkResult r = f.vkCreateImage(device, &ii, nullptr, &image); r) return failr("vkCreateImage (texture)", r);
    if (VkResult r = dev.BindImage(image, memory); r) return failr("memory for a texture", r);
    bytes += memory.size;
    return {};
}

std::string MakeImage(Device& dev, SampleCopier& copier, const TexturePlan& p, VkImage& image, ImageMemory& memory, MsTexture& ms, VkDeviceSize& bytes) {
    bytes = 0;
    if (std::string e = OneImage(dev, p, false, image, memory, bytes); !e.empty()) return e;
    if (p.cell.samples() == 1) return {};
    if (std::string e = OneImage(dev, p, true, ms.flat, ms.memory, bytes); !e.empty()) return e;
    ms.ms.resize(p.layout.layers);
    ms.flats.resize(p.layout.layers);
    for (u32 k = 0; k < p.layout.layers; ++k)
        for (bool flat : {false, true}) {
            VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vi.image = flat ? ms.flat : image;
            vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vi.format = CopyFormat(p.format);
            vi.subresourceRange = {Aspect(p), 0, 1, k, 1};
            VkImageView v = VK_NULL_HANDLE;
            if (VkResult r = dev.fn().vkCreateImageView(dev.device(), &vi, nullptr, &v); r) return std::string("vkCreateImageView (texture) failed: ") + ResultName(r);
            (flat ? ms.flats[k].sampled : ms.ms[k].attachment) = v; // samples only go from the flat image to the other
        }
    return copier.Prepare(CopyFormat(p.format), p.sample_kind, p.cell, true);
}

std::vector<u64> ViewKey(const TexturePlan& p) {
    return {static_cast<u64>(p.view_type), static_cast<u64>(p.format), static_cast<u64>(p.swizzle.r), static_cast<u64>(p.swizzle.g), static_cast<u64>(p.swizzle.b), static_cast<u64>(p.swizzle.a), p.base_level, p.level_count, p.view_layers};
}

std::string MakeView(Device& dev, const TexturePlan& p, VkImage image, VkImageView& view) {
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = image;
    vi.viewType = p.view_type;
    vi.format = p.format;
    vi.components = p.swizzle;
    vi.subresourceRange = {Aspect(p), p.base_level, p.level_count, 0, p.view_layers};
    if (VkResult r = dev.fn().vkCreateImageView(dev.device(), &vi, nullptr, &view); r) return std::string("vkCreateImageView (texture) failed: ") + ResultName(r);
    return {};
}
} // namespace

bool TextureSet::Match(Tex& t, const AddressSpace::Place& at, const std::vector<CachedSurface*>& over, std::vector<TextureSource>& out, const char*& why) const {
    const auto no = [&why](const char* w) { why = w; return false; };
    const TexturePlan& p = t.plan();
    const TextureLayout& l = p.layout;
    if (p.unpacked || p.image_type != VK_IMAGE_TYPE_2D) return no("a texture of another kind (compressed, 1D or 3D) over a target");
    if (p.stencil && p.cell.samples() > 1) return no("the stencil of a multisampled target as a texture");
    out.clear();
    for (CachedSurface* s : over) {
        if (!s->place || s->layers.volume) return no("a texture over slices of a volume, or a target in several pieces of memory");
        if (s->is_depth != (p.depth || p.stencil)) return no(s->is_depth ? "a depth target as a texture of colours" : "a colour target as a depth texture");
        if (!(s->cell == p.cell)) return no("a multisampled target as a texture without samples, or the other way round");
        if (s->is_depth) {
            const u32 c = p.header.components; // (gpu/vk/texture_plan.h, DepthTexel)
            const DepthLayout want = c == 0x3a ? DepthLayout::Z16 : c == 0x2a ? DepthLayout::X8Z24 : c == 0x2b ? DepthLayout::S8Z24 : c == 0x29 ? DepthLayout::Z24S8 : c == 0x30 ? DepthLayout::ZF32X24S8 : DepthLayout::ZF32;
            const bool same = s->depth.layout == want || (s->depth.layout == DepthLayout::S8Z24 && want == DepthLayout::X8Z24) || (s->depth.layout == DepthLayout::X8Z24 && want == DepthLayout::S8Z24);
            if (!same || l.level[0].element_bytes != s->depth.bpp || s->format != over[0]->format) return no("a depth target as a texture of another depth format");
        } else if (l.level[0].element_bytes != s->color.bpp || l.level[0].width_el != l.level[0].width || l.level[0].height_el != l.level[0].height) {
            return no("a target as a texture with elements of another size"); // (compressed textures over a target go through guest memory)
        }
        for (u32 k = 0; k < s->layers.count; ++k) { // which part of the texture starts where this layer does?
            const u64 lo = s->place.lo + k * s->layers.stride;
            if (lo >= at.hi || lo + s->chunk_bytes <= at.lo) continue; // a layer the texture does not have
            if (lo < at.lo) return no("a texture that starts inside a target");
            const u64 off = lo - at.lo;
            const u32 layer = l.layers > 1 ? static_cast<u32>(off / l.layer_stride) : 0;
            if (layer >= l.layers) return no("a target past a texture's layers");
            const u64 in_layer = off - layer * l.layer_stride;
            u32 i = 0;
            while (i < l.levels && l.level[i].offset != in_layer) ++i;
            if (i == l.levels) return no("a target inside of a texture that starts none of its levels");
            const TextureLevel& lv = l.level[i];
            if (lv.depth != 1 || lv.block_linear == (!s->is_depth && s->color.pitch) || lv.width > s->width || lv.height > s->height) return no(lv.width > s->width || lv.height > s->height ? "a texture larger than the target" : "a block-linear target as a linear texture, or the other way round");
            const u64 room = i + 1 < l.levels ? l.level[i + 1].offset - lv.offset : l.layers > 1 ? l.layer_stride - lv.offset : ~u64{0};
            if (s->chunk_bytes > room) return no("a target that reaches past a texture's level");
            if (lv.block_linear) {
                const BlockLinear& b = s->is_depth ? s->depth.bl : s->color.bl;
                if (b.blocks_x() != lv.bl.blocks_x() || b.block_height_log2 != lv.bl.block_height_log2 || b.block_depth_log2 || lv.bl.block_depth_log2) return no("a target as a texture with other blocks");
            } else if (lv.pitch != s->color.pitch_bytes) {
                return no("a target as a texture with another pitch");
            }
            out.push_back({s, s->id, s->writes, i, layer, k});
        }
    }
    if (out.empty()) return no("a target that no part of a texture starts at");
    std::sort(out.begin(), out.end(), [](const TextureSource& a, const TextureSource& b) { return a.layer != b.layer ? a.layer < b.layer : a.level < b.level; });
    for (size_t i = 1; i < out.size(); ++i) if (out[i].SamePart(out[i - 1])) return no("two targets at one part of a texture");
    if (p.stencil) { // the target's own format too: the view is of its stencil
        const VkFormatFeatureFlags want = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        if ((dev_.FormatProperties(over[0]->format).optimalTilingFeatures & want) != want) return no("a stencil that the device cannot sample");
        if (over[0]->depth.layout == DepthLayout::S8 || out.size() != size_t{l.layers} * l.levels) return no("a stencil of which only a part was drawn");
        t.Own().format = over[0]->format;
        return true;
    }
    if (p.depth) { // sampled in the target's own format, so that the depths stay as they are
        VkFormatProperties fp{};
        fp = dev_.FormatProperties(over[0]->format);
        VkFormatFeatureFlags want = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        if (t.known->sampling.info.minFilter == VK_FILTER_LINEAR || t.known->sampling.info.magFilter == VK_FILTER_LINEAR || t.known->sampling.info.mipmapMode == VK_SAMPLER_MIPMAP_MODE_LINEAR) want |= VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        if ((fp.optimalTilingFeatures & want) != want) return no("a depth format that the device cannot sample as the program wants");
        // parts that come from guest memory are converted to 32-bit floats, which only such a target takes
        if (out.size() != size_t{l.layers} * l.levels && over[0]->format != VK_FORMAT_D32_SFLOAT) return no("a depth texture of which only a part was drawn");
        t.Own().format = over[0]->format;
    }
    return true;
}

bool TextureSet::SameSources(const AddressSpace::Place& at, const std::vector<TextureSource>& sources) const {
    u32 found = 0, targets = 0;
    for (size_t i = 0; i < sources.size(); ++i) targets += std::none_of(sources.begin(), sources.begin() + static_cast<std::ptrdiff_t>(i), [&](const TextureSource& s) { return s.surface == sources[i].surface; });
    return surfaces_->EachDirtyOver(at, [&](const CachedSurface* s) {
        ++found; // (what is dirty is there: a pointer that is the same, with the same number, is the same target)
        return std::any_of(sources.begin(), sources.end(), [s](const TextureSource& x) { return x.surface == s && x.id == s->id; });
    }) && found == targets;
}

// The image of a texture that is as it was at the last draw: nothing was drawn or written over it, or the same targets are there, with nothing
// new in them.
bool TextureSet::Quick(Item& t, AddressSpace& as, u64 tick) {
    const KnownTexture& k = *t.known;
    if (!k.entry || !cache_ || !surfaces_ || k.era != cache_->era() || !k.sampler || k.sampler_era != cache_->sampler_era || k.at_generation != as.generation() || !k.memory) return false;
    TextureCache::Entry& e = *k.entry;
    if (!e.initialised) return false;
    if (news_.memory != k.memory) news_ = surfaces_->Now(as, k.memory);
    const TexturePlan& p = k.plan;
    const bool nothing_new = news_ == k.seen;
    if (e.sources.empty() && k.at && !nothing_new && k.seen.memory == k.memory && k.seen.space == news_.space) { // only what is new since then is looked into
        const SurfaceCache::News& o = k.seen;
        const bool blocks = p.layout.level[0].block_linear;
        if (o.dirty != news_.dirty && !surfaces_->EachDirtyOver(k.at, [](const CachedSurface*) { return false; })) return false;
        if (o.in_place != news_.in_place) {
            if (surfaces_->in_place.Over(k.at, e.stamp.in_place, blocks)) return false;
            e.stamp.in_place = news_.in_place;
        }
        if (o.pending != news_.pending && surfaces_->pending && surfaces_->pending(as, p.header.address, p.header.address + p.layout.total_bytes)) return false;
        if ((o.writes != news_.writes || o.maps != news_.maps) && !as.Unchanged(p.header.address, p.layout.total_bytes, e.stamp.cpu)) return false;
        if (!e.stamp.cpu.valid) return false;
        ++cache_->watched;
    } else if (e.sources.empty()) {
        if (!nothing_new && !(k.at ? surfaces_->EachDirtyOver(k.at, [](const CachedSurface*) { return false; }) && surfaces_->Unchanged(as, p.header.address, p.layout.total_bytes, k.at, e.stamp, p.layout.level[0].block_linear)
                                   : surfaces_->Quiet(as, p.header.address, p.layout.total_bytes, k.pieces, e.stamp, p.layout.level[0].block_linear))) return false;
        ++cache_->watched;
    } else {
        if (!k.at || k.matched_at != as.generation() || e.sources.size() != size_t{p.layout.layers} * p.layout.levels || !(nothing_new || SameSources(k.at, e.sources))) return false;
        for (const TextureSource& s : e.sources) if (s.writes != s.surface->writes) return false; // (drawn to since: copied again)
        ++cache_->same_targets;
    }
    k.seen = news_;
    e.last_use = tick;
    ++cache_->hits;
    t.view = k.view;
    t.sampler = k.sampler;
    return true;
}

// The guest's bytes are the texels: read where they are, or copied for this operation.
std::string TextureSet::BindBuffer(Item& t, AddressSpace& as) {
    const TexturePlan& p = t.known->plan;
    const u64 n = p.texels * p.storage.bytes;
    if (n > (u64{256} << 20)) return "a texture buffer of more than 256 MiB";
    std::string why;
    const VkDeviceSize align = dev_.caps().limits.texel_buffer_align;
    const auto bind = [&](VkBuffer b, VkDeviceSize at) { return (t.buffer_view = dev_.TexelView(b, p.format, at, n, why)) ? std::string() : why; };
    if (const CachedSurface* m = surfaces_ ? surfaces_->NewestMirror(as, p.header.address, n) : nullptr; m) { // programs wrote it, into the graphics card's memory
        const VkDeviceSize at = m->mirror.offset + (p.header.address - m->address);
        if (at % align == 0 && at % p.storage.bytes == 0) return bind(m->mirror.buffer, at);
    }
    // in place where the device can: a scene's own data is megabytes, bound for every draw, and often written by programs
    if (n >= kInPlaceBuffer && surfaces_ && surfaces_->tiler) {
        const AddressSpace::Place in = as.Resolve(p.header.address, n);
        VkBuffer there = VK_NULL_HANDLE;
        VkDeviceSize offset = 0;
        if (in && surfaces_->tiler->Buffer(as, p.header.address, n, there, offset) && offset % align == 0 && offset % p.storage.bytes == 0) {
            if (std::string e = surfaces_->FlushPlace(in, &as); !e.empty()) return e;
            read_.push_back(in);
            return bind(there, offset);
        }
    }
    Device::Buffer data;
    if (!dev_.Transient(n, 768, data, why)) return why; // (minTexelBufferOffsetAlignment is at most 256; a multiple of 12-byte texels too)
    if (!as.ReadZeros(p.header.address, data.map, n)) notices.push_back(kUnmapped);
    const std::string e = bind(data.buffer, data.offset);
    if (!data.transient) data_.push_back(data);
    return e;
}

std::string TextureSet::Create(AddressSpace& as, std::map<std::vector<u32>, VkSampler>& samplers) {
    std::optional<SurfaceCache::Because> why_now;
    if (surfaces_) why_now.emplace(*surfaces_, "a texture that is not as it was drawn");
    if (items_.empty()) return {};
    const Functions& f = dev_.fn();
    const VkDevice device = dev_.device();
    const u64 tick = cache_ ? cache_->Tick() : 0;
    news_ = {};
    for (size_t k = 0; k < items_.size(); ++k) {
        Item& t = items_[k];
        if (t.buffer) { if (std::string e = BindBuffer(t, as); !e.empty()) return e; continue; }
        if (!whole && Quick(t, as, tick)) continue;
        Tex& x = texs_.emplace_back();
        x.item = k;
        x.known = t.known;
    }
    if (texs_.empty()) return {};
    // 1: read each texture, and find or make its image
    for (Tex& t : texs_) {
        const TexturePlan& p = t.plan();
        // Most textures are the same as in the last picture: their image is there, and nothing was drawn or written over them.
        if (const KnownTexture& k = *t.known; k.entry && cache_ && surfaces_ && k.era == cache_->era() && !p.buffer) {
            TextureCache::Entry& e = *k.entry;
            if (k.at_generation != as.generation()) {
                k.at = as.Resolve(p.header.address, p.layout.total_bytes);
                k.pieces = k.at ? std::vector<AddressSpace::Place>{} : as.Places(p.header.address, p.layout.total_bytes);
                k.at_generation = as.generation();
                k.memory = k.at ? k.at.memory : k.pieces.empty() ? nullptr : k.pieces[0].memory;
                for (const auto& piece : k.pieces) if (piece.memory != k.memory) k.memory = nullptr;
                k.seen = {};
            }
            const SurfaceCache::News now = k.memory ? surfaces_->Now(as, k.memory) : SurfaceCache::News{};
            const bool nothing_new = k.memory && now == k.seen;
            if (e.initialised && e.sources.empty() && (nothing_new || (k.at ? surfaces_->DirtyOver(k.at).empty() && surfaces_->Unchanged(as, p.header.address, p.layout.total_bytes, k.at, e.stamp, p.layout.level[0].block_linear)
                                                            : surfaces_->Quiet(as, p.header.address, p.layout.total_bytes, k.pieces, e.stamp, p.layout.level[0].block_linear)))) {
                k.seen = now;
                e.last_use = tick;
                t.cached = t.initialised = true;
                t.upload = false;
                t.image = e.image;
                t.ms = e.ms;
                t.view = k.view;
                t.quick = true;
                ++cache_->watched;
                ++cache_->hits;
                continue;
            }
            // All of it is copies of targets that are still drawn to (shadows, the scene's own buffers): the same targets, and only those,
            // are there as before. What was drawn to since is copied again.
            if (e.initialised && k.at && k.matched_at == as.generation() && e.sources.size() == size_t{p.layout.layers} * p.layout.levels && (nothing_new || SameSources(k.at, e.sources))) {
                for (TextureSource& s : e.sources)
                    if (s.writes != s.surface->writes) {
                        s.writes = s.surface->writes;
                        t.copies.push_back(s);
                        surfaces_->CountCopy();
                    }
                k.seen = now;
                e.last_use = tick;
                t.cached = t.initialised = true;
                t.upload = false;
                t.image = e.image;
                t.ms = e.ms;
                t.view = k.view;
                t.quick = t.copies.empty();
                if (!t.quick) {
                    t.key = e.key; // (an operation that fails forgets it)
                    if (k.format != p.format) t.Own().format = k.format;
                } else {
                    ++cache_->hits;
                }
                ++cache_->same_targets;
                continue;
            }
        }
        if (why_now) why_now->Now("a texture that is not as it was drawn");
        const TextureLayout& l = p.layout;
        const AddressSpace::Place at = cache_ && surfaces_ ? as.Resolve(p.header.address, l.total_bytes) : AddressSpace::Place{};
        // memory in several pieces, perhaps with holes (streamed textures): not matched with targets, but remembered
        const std::vector<AddressSpace::Place> pieces = cache_ && surfaces_ && !at ? as.Places(p.header.address, l.total_bytes) : std::vector<AddressSpace::Place>{};
        std::vector<TextureSource> sources;
        if (at) {
            auto over = surfaces_->DirtyOver(at);
            if (std::any_of(over.begin(), over.end(), [](const CachedSurface* s) { return s->raw; })) { // what programs wrote into the graphics card's memory
                if (std::all_of(over.begin(), over.end(), [](const CachedSurface* s) { return s->raw; })) over.clear();
                else if (Tileable(p, dev_)) over.clear(); // (images beside it, a picture and its smaller levels for example: each part from where it is, below)
                else {
                    if (std::string e = surfaces_->FlushPlace(at, &as); !e.empty()) return e; // (images beside it: all of it from guest memory)
                    over.clear();
                }
            }
            const char* why = nullptr;
            if (!over.empty() && !Match(t, at, over, sources, why)) { sources.clear(); if (why_now && why) why_now->Now(why); }
        }
        // (from here on `p` is what the descriptors say; t.plan() may have become another one, in its format)
        t.key = cache_ ? TextureCache::Key(as_id_, t.plan()) : std::vector<u64>{};
        TextureCache::Entry* e = cache_ ? cache_->Find(t.key) : nullptr;
        // what the image holds already, without looking at the bytes
        bool known = e && e->initialised && sources.size() == e->sources.size() &&
                     std::equal(sources.begin(), sources.end(), e->sources.begin(), [](const TextureSource& a, const TextureSource& b) { return a.SamePart(b); });
        const bool all_copied = sources.size() == size_t{l.layers} * l.levels;
        GuestStamp stamp; // of the bytes read below; taken first, so that a write from then on makes the next use look again
        if (known && !all_copied && !pieces.empty()) known = surfaces_->Quiet(as, p.header.address, l.total_bytes, pieces, e->stamp, l.level[0].block_linear);
        else if (known && !all_copied) known = at && (!sources.empty() || surfaces_->OnlyMirrors(at)) && surfaces_->Unchanged(as, p.header.address, l.total_bytes, at, e->stamp, l.level[0].block_linear);
        if (all_copied) {
            // nothing of guest memory
        } else if (known) {
            ++cache_->watched;
        } else if (!sources.empty()) { // the other parts; reading them must not disturb the targets
            surfaces_->Stamp(as, p.header.address, l.total_bytes, stamp);
            t.guest.assign(l.total_bytes, 0);
            size_t next = 0;
            for (u32 k = 0; k < l.layers; ++k)
                for (u32 i = 0; i < l.levels; ++i) {
                    if (next < sources.size() && sources[next].layer == k && sources[next].level == i) { ++next; continue; }
                    const u64 off = u64{k} * l.layer_stride + l.level[i].offset;
                    if (!as.ReadZeros(p.header.address + off, t.guest.data() + off, l.level[i].bytes)) notices.push_back(kUnmapped);
                }
            for (const TextureSource& src : sources)
                if (!src.surface->dirty) { sources.clear(); break; } // it shared a page with what was read, and was written back
            if (sources.empty() && p.depth) { t.Own().format = VK_FORMAT_D32_SFLOAT; t.key = TextureCache::Key(as_id_, t.plan()); e = cache_->Find(t.key); }
        }
        const bool over_pieces = !at && !pieces.empty() && std::any_of(pieces.begin(), pieces.end(), [&](const auto& q) { return !surfaces_->DirtyOver(q).empty(); });
        const bool film = at && e && e->initialised && l.total_bytes >= u64{512} << 10; // a large one that changes again and again (a film's pictures): the card fetches it itself
        // (depths are made into floats: work for the processor, even where nothing has to be waited for)
        if (cache_ && (at ? film || p.depth || surfaces_->in_place.Near(at) || !surfaces_->DirtyOver(at).empty() : over_pieces) && sources.empty() && !known && Tileable(p, dev_)) {
            // a program wrote it, or a target of another shape is over it: from there, on the device
            VkDeviceSize n = 0;
            for (u32 i = 0; i < l.levels; ++i) n += UploadBytes(p, l.level[i]) * l.layers;
            t.parts.clear();
            if (surfaces_->tiler && surfaces_->tiler->Ready() && scratch_bytes_ + n <= Tiler::kMost) {
                for (u32 k = 0; k < l.layers; ++k)
                    for (u32 i = 0; i < l.levels; ++i) {
                        const u64 part = p.header.address + u64{k} * l.layer_stride + l.level[i].offset;
                        CachedSurface* const m = surfaces_->NewestMirror(as, part, l.level[i].bytes);
                        if (m) surfaces_->Uses(m); // (not to be given away before this operation has read it)
                        t.parts.push_back(m ? m->mirror.address + (part - m->address) : 0);
                        if (m) continue;
                        if (!at) { t.parts.clear(); k = l.layers - 1; break; } // (in several pieces: only what a program has just written, from where it is)
                        // from guest memory; what is newer than it goes there first (and then all that follows is there)
                        if (!surfaces_->DirtyOver(as.Resolve(part, l.level[i].bytes)).empty()) {
                            if (std::string err = surfaces_->FlushPlace(as.Resolve(part, l.level[i].bytes), &as); !err.empty()) return err;
                        }
                        if (!(t.parts.back() = surfaces_->tiler->Address(as, part, l.level[i].bytes))) { t.parts.clear(); k = l.layers - 1; break; }
                    }
            }
            if (!t.parts.empty()) {
                t.device_address = t.parts[0];
                t.place = at;
                t.staging_offset = scratch_bytes_;
                scratch_bytes_ += n;
                surfaces_->Stamp(as, p.header.address, l.total_bytes, stamp);
            }
        }
        if (sources.empty() && !known && !t.device_address) {
            if (at || !pieces.empty()) surfaces_->Stamp(as, p.header.address, l.total_bytes, stamp);
            const Work::Timer timer(Work::Textures, l.total_bytes);
            t.guest.resize(l.total_bytes);
            if (!as.ReadZeros(p.header.address, t.guest.data(), t.guest.size())) notices.push_back(kUnmapped);
        }
        if (!cache_) {
            VkDeviceSize b;
            if (std::string e = MakeImage(dev_, copier_, t.plan(), t.image, t.memory, t.ms, b); !e.empty()) return e;
            if (std::string e = MakeView(dev_, t.plan(), t.image, t.view); !e.empty()) return e;
            continue;
        }
        if (!e) {
            e = cache_->Insert(t.key, tick);
            VkDeviceSize b = 0;
            if (std::string err = MakeImage(dev_, copier_, t.plan(), e->image, e->memory, e->ms, b); !err.empty()) { cache_->Erase(e->key); return err; }
            cache_->Account(*e, b);
            ++cache_->creates;
        }
        e->last_use = tick;
        t.cached = true;
        t.image = e->image;
        t.ms = e->ms;
        t.initialised = e->initialised;
        // the cache holds what this operation uploads and copies; an operation that fails before that is
        // recorded forgets it again (Destroy)
        const bool same_parts = e->sources.size() == sources.size() &&
                                std::equal(sources.begin(), sources.end(), e->sources.begin(), [](const TextureSource& a, const TextureSource& b) { return a.SamePart(b); });
        const std::array<u64, 2> now = t.device_address ? std::array<u64, 2>{~u64{0}, ~u64{0}} : all_copied || known ? std::array<u64, 2>{} : QuickHash::Of(t.guest.data(), t.guest.size());
        t.upload = t.device_address || !(all_copied || known || (e->initialised && same_parts && e->seen == now));
        for (size_t i = 0; i < sources.size(); ++i)
            if (t.upload || !e->initialised || !same_parts || !(e->sources[i] == sources[i])) { t.copies.push_back(sources[i]); surfaces_->CountCopy(); }
        if (t.upload) ++cache_->uploads; else if (t.copies.empty()) ++cache_->hits;
        if (all_copied) { e->seen = {}; e->stamp = {}; }
        else if (!known) {
            if (t.upload) e->seen = now;
            e->stamp = stamp;
        }
        e->sources = std::move(sources);
        e->initialised = true;
        auto vk = ViewKey(t.plan());
        auto vit = e->views.find(vk);
        if (vit == e->views.end()) {
            VkImageView v;
            if (std::string err = MakeView(dev_, t.plan(), e->image, v); !err.empty()) return err;
            vit = e->views.emplace(std::move(vk), v).first;
        }
        t.view = vit->second;
        const bool only_format = !t.own || (t.own->depth == t.known->plan.depth && t.own->stencil == t.known->plan.stencil); // (all that is ever changed is the format)
        if (!t.own || (only_format && all_copied)) {
            const KnownTexture& k = *t.known;
            k.entry = e;
            k.view = t.view;
            k.era = cache_->era();
            k.format = t.plan().format;
            k.matched_at = all_copied && at && !p.stencil ? as.generation() : 0;
            k.seen = {};
        }
    }
    // 2: staging for what is uploaded, converted from the guest bytes
    std::string why;
    std::vector<Tex*> group; // of at most `most_at_once` together: a program that can choose from a whole scene's textures brings more
    VkDeviceSize bytes = 0;
    const auto send = [&]() -> std::string { // the group on its way before the operation, so that its staging memory is free again
        struct Aside { Tex* t; bool upload; std::vector<TextureSource> copies; };
        std::vector<Aside> aside;
        for (Tex& t : texs_) aside.push_back({&t, t.upload, std::exchange(t.copies, {})});
        for (Tex& t : texs_) t.upload = false;
        for (Tex* t : group) t->upload = true;
        const VkDeviceSize scratch = std::exchange(scratch_bytes_, 0);
        std::string bad;
        const bool ok = dev_.As("textures filled").Record([&](VkCommandBuffer cmd) { bad = RecordUpload(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT); }, why);
        recorded_ = false;
        scratch_bytes_ = scratch;
        for (Aside& a : aside) { a.t->upload = a.upload; a.t->copies = std::move(a.copies); }
        for (Tex* t : group) { t->upload = false; t->initialised = true; }
        group.clear();
        bytes = 0;
        dev_.DestroyBuffer(staging_);
        staging_ = {};
        if (!ok || !dev_.Flush(why)) return why;
        return bad;
    };
    const auto convert = [&]() -> std::string {
    if (bytes && !dev_.Transient(bytes, 768, staging_, why)) return why; // offsets: multiples of every texel size
    for (Tex* const one : group) {
        Tex& t = *one;
        const TexturePlan& p = t.plan();
        const TextureLayout& l = p.layout;
        u8* out = static_cast<u8*>(staging_.map) + t.staging_offset;
        for (u32 k = 0; k < l.layers; ++k)
            for (u32 i = 0; i < l.levels; ++i) {
                const TextureLevel& lv = l.level[i];
                const u8* in = t.guest.data() + u64{k} * l.layer_stride + lv.offset;
                u8* o = out;
                if (!p.stencil && !p.depth) { // the elements as they are, or compressed blocks unpacked
                    const u32 row = lv.width_el * lv.element_bytes;
                    const bool unpack = p.unpacked && !p.packed;
                    std::vector<u8> blocks(unpack ? u64{row} * lv.height_el : 0);
                    for (u32 z = 0; z < lv.depth; ++z) {
                        u8* to = unpack ? blocks.data() : o;
                        if (lv.block_linear) UnpackSlice(in, lv.bl, z, row, lv.height_el, to);
                        else for (u32 y = 0; y < lv.height_el; ++y) std::memcpy(to + u64{y} * row, in + lv.Offset(0, y, z), row);
                        if (unpack) p.Unpack(to, lv.width, lv.height, o);
                        o += unpack ? u64{lv.width} * lv.height * p.unpacked : u64{row} * lv.height_el;
                    }
                    out += UploadBytes(p, lv);
                    continue;
                }
                for (u32 z = 0; z < lv.depth; ++z)
                    for (u32 y = 0; y < lv.height_el; ++y)
                        for (u32 x = 0; x < lv.width_el; ++x) {
                            if (p.stencil) {
                                *o++ = StencilTexel(p.header.components, in + lv.Offset(x, y, z));
                            } else { // depth, to a 32-bit float (texture_plan.h)
                                float d;
                                if (!DepthTexel(p.header.components, in + lv.Offset(x, y, z), d, dev_.caps().depth_range_unrestricted)) {
                                    d = d > 0.0f ? 1.0f : 0.0f; // (not a number: 0)
                                    notices.push_back("depths outside 0..1 in a texture are limited to it (the Vulkan device has no VK_EXT_depth_range_unrestricted)");
                                }
                                std::memcpy(o, &d, 4);
                                o += 4;
                            }
                        }
                out += UploadBytes(p, lv);
            }
        t.guest = {};
    }
    return {};
    };
    for (Tex& t : texs_) {
        if (!t.upload || t.device_address) { t.guest = {}; continue; }
        const TextureLayout& l = t.plan().layout;
        VkDeviceSize n = 0;
        for (u32 i = 0; i < l.levels; ++i) n += UploadBytes(t.plan(), l.level[i]) * l.layers;
        if (n > (VkDeviceSize{1} << 30)) return "a texture of more than 1 GiB";
        if (cache_ && !group.empty() && bytes + n > most_at_once) {
            if (std::string e = convert(); !e.empty()) return e;
            if (std::string e = send(); !e.empty()) return e;
        }
        t.staging_offset = bytes;
        bytes += n;
        group.push_back(&t);
    }
    if (std::string e = convert(); !e.empty()) return e;
    // 3: samplers
    for (Tex& t : texs_) {
        if (t.known->sampler && cache_ && t.known->sampler_era == cache_->sampler_era) { t.sampler = t.known->sampler; continue; }
        auto sit = samplers.find(t.known->sampler_key);
        if (sit == samplers.end()) {
            VkSampler smp;
            if (VkResult r = t.known->sampling.Create(f, device, smp); r) return std::string("vkCreateSampler failed: ") + ResultName(r);
            sit = samplers.emplace(t.known->sampler_key, smp).first;
        }
        t.sampler = sit->second;
        if (cache_) { t.known->sampler = t.sampler; t.known->sampler_era = cache_->sampler_era; }
    }
    for (const Tex& t : texs_) { items_[t.item].view = t.view; items_[t.item].sampler = t.sampler; }
    return {};
}

std::string TextureSet::RecordUpload(VkCommandBuffer cmd, VkPipelineStageFlags dst_stages) {
    const Functions& f = dev_.fn();
    recorded_ = true;
    if (uploads()) dev_.From(cmd, scratch_bytes_ ? "textures made of memory and targets" : "textures filled");
    VkBuffer scratch = VK_NULL_HANDLE;
    if (scratch_bytes_) {
        std::string why;
        if (!surfaces_->tiler->Scratch(scratch_bytes_, scratch, why)) return why;
        std::vector<Tiler::Part> parts;
        for (const Tex& t : texs_) {
            if (!t.device_address) continue;
            const TextureLayout& l = t.plan().layout;
            VkDeviceSize to = t.staging_offset;
            size_t part = 0;
            for (u32 k = 0; k < l.layers; ++k)
                for (const TextureLevel& lv : l.level) {
                    parts.push_back({t.parts[part++], to, lv.width_el * lv.element_bytes, lv.height_el, lv.depth, 0, lv.bl, lv.block_linear ? 0 : lv.pitch});
                    if (t.plan().depth) parts.back().what = *DepthPart(t.plan().header.components, dev_);
                    to += UploadBytes(t.plan(), lv);
                }
            if (t.place && surfaces_->used_in_place) surfaces_->used_in_place(t.place, false);
        }
        surfaces_->tiler->Record(cmd, parts, false);
    }
    // ASTC that becomes BC7: all of it in one go, before the copies
    bool told = false;
    std::vector<Recoder::Part> recode;
    VkDeviceSize recoded = 0;
    VkBuffer recoded_in = VK_NULL_HANDLE;
    for (Tex& t : texs_) {
        const TexturePlan& p = t.plan();
        if (!t.upload || !p.packed) continue;
        if (!told) dev_.From(cmd, "ASTC textures made BC7");
        told = true;
        t.packed_at = recoded;
        u64 from = staging_.address + t.staging_offset; // (an address of its own bytes)
        for (u32 k = 0; k < p.layout.layers; ++k)
            for (const TextureLevel& lv : p.layout.level) {
                recode.push_back({from, recoded, lv.width, lv.height, p.storage.block_w, p.storage.block_h, p.header.srgb, p.packed - 1});
                recoded += (Recoder::Bytes(recode.back()) + 15) & ~VkDeviceSize{15};
                from += UploadBytes(p, lv);
            }
    }
    if (!recode.empty())
        if (std::string e = surfaces_->recoder->Record(cmd, recode, recoded, recoded_in); !e.empty()) return e;
    for (Tex& t : texs_) {
        if (!t.upload) continue;
        const TextureLayout& l = t.plan().layout;
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        const bool ms = t.plan().cell.samples() > 1; // the upload goes to the flat image, its samples to the texture
        if (ms) t.initialised = false;             // (every texel of both is written: nothing is kept)
        // a cached image may still be read by earlier recorded work: wait for those reads
        b.srcAccessMask = t.initialised ? VK_ACCESS_SHADER_READ_BIT : 0;
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.oldLayout = t.initialised ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = ms ? t.ms.flat : t.image;
        b.subresourceRange = {Aspect(t.plan()), 0, l.levels, 0, l.layers};
        f.vkCmdPipelineBarrier(cmd, t.initialised || ms ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                               nullptr, 0, nullptr, 1, &b);
        std::vector<VkBufferImageCopy> regions;
        const bool packed = t.plan().packed != 0;
        VkDeviceSize off = packed ? t.packed_at : (t.device_address ? 0 : staging_.offset) + t.staging_offset;
        for (u32 k = 0; k < l.layers; ++k)
            for (u32 i = 0; i < l.levels; ++i) {
                const TextureLevel& lv = l.level[i];
                VkBufferImageCopy c{};
                c.bufferOffset = off;
                c.imageSubresource = {Aspect(t.plan()), i, k, 1};
                c.imageExtent = {lv.width, lv.height, lv.depth};
                regions.push_back(c);
                Recoder::Part as;
                as.width = lv.width;
                as.height = lv.height;
                as.what = packed ? t.plan().packed - 1 : 0;
                off += packed ? (Recoder::Bytes(as) + 15) & ~VkDeviceSize{15} : UploadBytes(t.plan(), lv);
            }
        f.vkCmdCopyBufferToImage(cmd, packed ? recoded_in : t.device_address ? scratch : staging_.buffer, b.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, static_cast<u32>(regions.size()), regions.data());
        if (ms) {
            const VkImageLayout read = t.plan().depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            const VkImageLayout at = t.plan().depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            const VkAccessFlags write = t.plan().depth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT : VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b.newLayout = read;
            f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
            b.image = t.image;
            b.srcAccessMask = 0;
            b.dstAccessMask = write | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            b.newLayout = at;
            f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
            for (u32 k = 0; k < l.layers; ++k)
                if (std::string e = copier_.Record(cmd, CopyFormat(t.plan().format), t.plan().sample_kind, t.plan().cell, true, t.ms.flats[k], t.ms.ms[k],
                                                   l.level[0].width >> t.plan().cell.x_log2, l.level[0].height >> t.plan().cell.y_log2); !e.empty()) return e;
            b.srcAccessMask = write;
            b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            b.oldLayout = at;
            b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
            continue;
        }
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        // later recorded work (this batch's next draws) samples it too
        f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, dst_stages | (t.cached ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : 0), 0, 0, nullptr, 0, nullptr, 1, &b);
    }
    for (Tex& t : texs_) { // parts that are render targets' images
        if (t.copies.empty()) continue;
        const VkImageAspectFlags whole = WholeAspect(t.plan());
        const TextureLayout& l = t.plan().layout;
        const bool made = t.initialised || t.upload;
        std::vector<VkImageMemoryBarrier> before, after;
        auto barrier = [](VkImage image, VkImageAspectFlags aspect, u32 levels, u32 layers, VkImageLayout from, VkImageLayout to, VkAccessFlags src, VkAccessFlags dst) {
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcAccessMask = src;
            b.dstAccessMask = dst;
            b.oldLayout = from;
            b.newLayout = to;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = image;
            b.subresourceRange = {aspect, 0, levels, 0, layers};
            return b;
        };
        before.push_back(barrier(t.image, whole, l.levels, l.layers, made ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 made ? VK_ACCESS_SHADER_READ_BIT : 0, VK_ACCESS_TRANSFER_WRITE_BIT));
        after.push_back(barrier(t.image, whole, l.levels, l.layers, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT));
        for (size_t i = 0; i < t.copies.size(); ++i) {
            const CachedSurface* s = t.copies[i].surface;
            if (std::any_of(t.copies.begin(), t.copies.begin() + static_cast<std::ptrdiff_t>(i), [s](const TextureSource& c) { return c.surface == s; })) continue;
            before.push_back(barrier(s->image, s->aspect, 1, s->layers.count, SurfaceLayout(*s), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, SurfaceAccess(*s), VK_ACCESS_TRANSFER_READ_BIT));
            after.push_back(barrier(s->image, s->aspect, 1, s->layers.count, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, SurfaceLayout(*s), VK_ACCESS_TRANSFER_READ_BIT, SurfaceAccess(*s)));
        }
        f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, static_cast<u32>(before.size()), before.data());
        for (const TextureSource& c : t.copies) {
            const TextureLevel& lv = l.level[c.level];
            VkImageCopy r{};
            r.srcSubresource = {Aspect(t.plan()), 0, c.surface_layer, 1};
            r.dstSubresource = {Aspect(t.plan()), c.level, c.layer, 1};
            r.extent = {lv.width >> t.plan().cell.x_log2, lv.height >> t.plan().cell.y_log2, 1};
            f.vkCmdCopyImage(cmd, c.surface->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
        }
        f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, static_cast<u32>(after.size()), after.data());
    }
    return {};
}

void TextureSet::AddLayoutBindings(std::vector<VkDescriptorSetLayoutBinding>& out) const {
    for (const Item& t : items_) out.push_back({t.binding, t.buffer ? VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, static_cast<VkShaderStageFlags>(t.stage), nullptr});
}

std::string TextureTexels(AddressSpace& as, u64 address, const BlockLinear& bl, u32 texel_bytes, u32 depth) {
    std::string s;
    char b[8];
    if (!texel_bytes || texel_bytes > 16) return s;
    const u32 width = bl.width_bytes / texel_bytes;
    // the corners of the first and last slice, and the middle: a table of colours goes from black to white between them
    const u32 at[7][3] = {{0, 0, 0}, {width - 1, 0, 0}, {0, bl.height - 1, 0}, {0, 0, depth - 1}, {width / 2, bl.height / 2, depth / 2},
                          {width * 3 / 4, bl.height * 3 / 4, depth * 3 / 4}, {width - 1, bl.height - 1, depth - 1}};
    for (const auto& p : at) {
        u8 texel[16] = {};
        if (!as.Read(address + bl.Offset(p[0] * texel_bytes, p[1], p[2]), texel, texel_bytes)) { s += " unmapped"; continue; }
        s += ' ';
        for (u32 i = texel_bytes; i--;) { std::snprintf(b, sizeof b, "%02x", texel[i]); s += b; }
    }
    return s;
}

std::string TextureSet::Volumes(AddressSpace& as) const {
    std::string s;
    char b[120];
    for (const Tex& t : texs_) {
        const TextureHeader& h = t.plan().header;
        if (h.type != TicType::D3 || h.version != TicVersion::BlockLinear || h.depth < 2) continue;
        const u32 bytes = t.plan().storage.bytes;
        std::snprintf(b, sizeof b, "\n    volume at 0x%llx, %s %ux%ux%u:", static_cast<unsigned long long>(h.address), t.plan().storage.name, h.width, h.height, h.depth);
        s += b + TextureTexels(as, h.address, BlockLinear{h.width * bytes, h.height, h.depth, h.block_height_log2, h.block_depth_log2}, bytes, h.depth);
    }
    return s;
}

std::string TextureSet::Contents(AddressSpace& as) const {
    std::string s;
    char b[400];
    for (const Tex& t : texs_) {
        if (s.size() > 3000) return s + " ..";
        const TexturePlan& p = t.plan();
        const TextureHeader& h = p.header;
        const u64 bytes = p.buffer ? 4096 : p.layout.total_bytes;
        std::vector<u8> mem(static_cast<size_t>(std::min<u64>(bytes, u64{4} << 20)));
        const bool there = as.Read(h.address, mem.data(), mem.size());
        size_t set = 0;
        for (const u8 x : mem) set += x != 0;
        std::snprintf(b, sizeof b, "\n    texture at binding %u: 0x%llx %s %ux%ux%u, type %u, %u levels (shown %u to %u), swizzle %u%u%u%u, types %u%u%u%u%s; %s, %zu of %zu bytes not 0; image %s%s, %zu parts from targets", items_[t.item].binding, static_cast<unsigned long long>(h.address), p.storage.name,
                      h.width, h.height, h.depth, static_cast<u32>(h.type), h.max_mip_level + 1, h.view_min_mip, h.view_max_mip, h.source[0], h.source[1], h.source[2], h.source[3], h.r_type, h.g_type, h.b_type, h.a_type, h.srgb ? " srgb" : "",
                      there ? "in memory" : "not all in memory", set, mem.size(), t.cached ? "kept" : "made for this", t.upload ? ", filled now" : t.initialised ? ", filled before" : ", NOT filled", t.copies.size());
        s += b;
        if (t.known) if (const TextureCache::Entry* const e = t.known->entry) { std::snprintf(b, sizeof b, " (%s, %zu kept from targets)", e->initialised ? "has been filled" : "has never been filled", e->sources.size()); s += b; }
    }
    return s;
}

std::string TextureSet::Describe() const {
    std::string s;
    char b[96];
    for (const Item& t : items_) {
        const TextureHeader& h = t.known->plan.header;
        std::snprintf(b, sizeof b, "%s0x%llx %s %ux%u%s", s.empty() ? "; textures " : ", ", static_cast<unsigned long long>(h.address), t.known->plan.storage.name, h.width, h.height, t.buffer ? " (buffer)" : "");
        s += b;
        if (s.size() > 1200) return s + " ..";
    }
    return s;
}

void TextureSet::Recorded() {
    if (surfaces_ && surfaces_->used_in_place) for (const AddressSpace::Place& p : read_) surfaces_->used_in_place(p, false);
}

bool TextureSet::uploads() const {
    for (const Tex& t : texs_) if (t.upload || !t.copies.empty()) return true;
    return false;
}

u32 TextureSet::buffers() const {
    u32 n = 0;
    for (const Item& t : items_) n += t.buffer;
    return n;
}

void TextureSet::AddWrites(VkDescriptorSet set, std::vector<VkDescriptorImageInfo>& infos, std::vector<VkWriteDescriptorSet>& writes) const {
    infos.reserve(infos.size() + items_.size()); // the writes point into it: no reallocation after this
    writes.reserve(writes.size() + items_.size() + 8);
    for (const Item& t : items_) {
        VkWriteDescriptorSet& w = writes.emplace_back(VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET});
        w.dstSet = set;
        w.dstBinding = t.binding;
        w.descriptorCount = 1;
        if (t.buffer) {
            w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
            w.pTexelBufferView = &t.buffer_view;
        } else {
            w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            w.pImageInfo = &infos.emplace_back(VkDescriptorImageInfo{t.sampler, t.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL});
        }
    }
}

void TextureSet::Destroy() {
    const Functions& f = dev_.fn();
    const VkDevice device = dev_.device();
    for (Tex& t : texs_) {
        if (t.cached) {
            if ((t.upload || !t.copies.empty()) && !recorded_ && cache_) // never made: the cache must not believe it holds this
                if (TextureCache::Entry* e = cache_->Find(t.key)) {
                    e->seen = {}; e->sources.clear(); e->stamp = {}; e->initialised = t.initialised;
                    if (t.known) t.known->seen = {};
                }
            t.view = VK_NULL_HANDLE; t.image = VK_NULL_HANDLE;
            continue;
        }
        // after the batch that samples it (gpu/vk/device.h)
        dev_.Defer([&f, &dev = dev_, device, view = t.view, image = t.image, memory = t.memory, ms = t.ms] {
            DestroyMs(dev, ms);
            if (view) f.vkDestroyImageView(device, view, nullptr);
            if (image) f.vkDestroyImage(device, image, nullptr);
            dev.FreeImage(memory);
        });
        t.view = VK_NULL_HANDLE; t.image = VK_NULL_HANDLE; t.memory = {};
    }
    texs_.clear();
    items_.clear();
    for (Device::Buffer& b : data_) dev_.DestroyBuffer(b);
    data_.clear();
    dev_.DestroyBuffer(staging_);
}

} // namespace nexus::gpu::vk
