// SPDX-License-Identifier: GPL-3.0-or-later
// Original NEXUS code; see texture_pool.h.
#include "gpu/vk/texture_pool.h"

#include <cstring>
#include <numeric>

#include "gpu/gpu.h"
#include "gpu/texture.h"

namespace nexus::gpu::vk {
using namespace shader::ir;

TexturePool::~TexturePool() {
    std::string why;
    if (!pool_) return;
    dev_.Flush(why);
    dev_.fn().vkDestroyDescriptorPool(dev_.device(), pool_, nullptr);
    dev_.DestroyBuffer(table_);
    dev_.DestroyBuffer(misses_);
}

std::string TexturePool::Begin() {
    if (set_) return {};
    const Functions& f = dev_.fn();
    const VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kPoolSlots}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2}};
    VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
    pi.maxSets = 1;
    pi.poolSizeCount = 2;
    pi.pPoolSizes = sizes;
    if (VkResult r = f.vkCreateDescriptorPool(dev_.device(), &pi, nullptr, &pool_); r) return std::string("the pool of textures: ") + ResultName(r);
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    const VkDescriptorSetLayout layout = dev_.texture_pool_layout();
    ai.descriptorPool = pool_;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &layout;
    std::string why;
    if (!dev_.CreateBuffer(kPoolEntries * 8, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false, table_, why)) return why;
    if (!dev_.CreateBuffer(kPoolKinds * kPoolMisses * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true, misses_, why, true)) return why;
    std::memset(misses_.map, 0, misses_.size);
    if (VkResult r = f.vkAllocateDescriptorSets(dev_.device(), &ai, &set_); r) { set_ = VK_NULL_HANDLE; return std::string("the pool of textures: ") + ResultName(r); }
    const VkDescriptorBufferInfo infos[2] = {{table_.buffer, 0, table_.size}, {misses_.buffer, 0, misses_.size}};
    VkWriteDescriptorSet w[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
    for (u32 k = 0; k < 2; ++k) { w[k].dstSet = set_; w[k].dstBinding = 1 + k; w[k].descriptorCount = 1; w[k].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w[k].pBufferInfo = &infos[k]; }
    f.vkUpdateDescriptorSets(dev_.device(), 2, w, 0, nullptr);
    free_ = std::make_shared<std::vector<u32>>(kPoolSlots);
    std::iota(free_->rbegin(), free_->rend(), 0u);
    places_.assign(size_t{kPoolEntries} * 2, 0);
    for (u32 k = 0; k < kPoolEntries; ++k) changed_.insert(k);
    return {};
}

void TexturePool::Leave(u32 slot) {
    if (slot < kPoolSlots) dev_.Defer([free = free_, slot] { free->push_back(slot); });
}

void TexturePool::Forget() {
    for (const auto& [key, m] : members_) Leave(m.slot);
    members_.clear();
    for (u32 k = 0; k < places_.size() / 2; ++k) if (places_[2 * k + 1]) { places_[2 * k] = places_[2 * k + 1] = 0; changed_.insert(k); }
    as_ = nullptr;
    seen_ = {};
}

bool TexturePool::Place(u32 handle, u32 kind, u32 slot) {
    std::pair<u32, u32> one{handle, PoolWord(kind, slot)};
    const auto places = [](const std::pair<u32, u32>& e) { return PoolPlacesOf(e.first, e.second >> 16 & 15); };
    const auto put = [&](u32 at, const std::pair<u32, u32>& e) { places_[2 * at] = e.first; places_[2 * at + 1] = e.second; changed_.insert(at); };
    const PoolPlaces p = places(one);
    for (const u32 at : {p.first, p.second}) if (places_[2 * at + 1] >> 16 == one.second >> 16 && places_[2 * at] == handle) { if (places_[2 * at + 1] != one.second) put(at, one); return true; }
    for (const u32 at : {p.first, p.second}) if (!places_[2 * at + 1]) { put(at, one); return true; }
    u32 at = p.first;
    for (int turn = 0; turn < 200; ++turn) { // who is there goes to its other place
        std::pair<u32, u32> other{places_[2 * at], places_[2 * at + 1]};
        put(at, one);
        if (!other.second) return true;
        const PoolPlaces q = places(other);
        at = q.first == at ? q.second : q.first;
        one = other;
    }
    return false; // (one has lost its place: the caller begins anew)
}

std::string TexturePool::Prepare(AddressSpace& as, const u32* regs, int sampler_via_header, std::map<std::vector<u32>, VkSampler>& samplers,
                                 const std::function<std::string(const u32*, const TexBinding&)>& problem) {
    if (std::string e = Begin(); !e.empty()) return e;
    const u64 heads = (u64{regs[0x1574 / 4] & 0xFF} << 32) | regs[0x1578 / 4], heads_size = (u64{regs[0x157C / 4] & 0x3FFFFF} + 1) * 32;
    if (as_ != &as || heads_ != heads) { // the handles mean something else now
        Forget();
        as_ = &as;
        heads_ = heads;
        heads_stamp_ = {};
    }
    heads_size_ = heads_size;
    const bool next = batch_ != dev_.batches();
    if (next) {
        batch_ = dev_.batches();
        u32* const left = static_cast<u32*>(misses_.map);
        for (u32 k = 0; k < kPoolKinds * kPoolMisses; ++k) {
            const u32 handle = left[k];
            if (!handle) continue;
            left[k] = 0;
            if (members_.size() >= kPoolSlots * 3 / 4) { ++full; Forget(); as_ = &as; } // (what is still in use is asked for again)
            fresh_ |= members_.try_emplace({handle, k / kPoolMisses}).second;
            ++asked;
        }
    }
    const AddressSpace::Mapping* const at = as.Find(heads);
    const GuestMemory* const memory = at ? at->memory.get() : nullptr;
    const bool news = next && memory && !(surfaces_.Now(as, memory) == seen_);
    if (!members_.empty() && (fresh_ || news || era_ != textures_.era() + textures_.sampler_era)) {
        if (memory) seen_ = surfaces_.Now(as, memory);
        if (std::string e = Renew(as, regs, sampler_via_header, samplers, problem); !e.empty()) return e;
        era_ = textures_.era() + textures_.sampler_era;
        fresh_ = false;
        ++renewed;
    }
    if (changed_.empty()) return {};
    std::string why;
    Device::Buffer staging;
    if (!dev_.Transient(changed_.size() * 8, 16, staging, why)) return why;
    std::vector<VkBufferCopy> copies;
    u32* const to = static_cast<u32*>(static_cast<void*>(staging.map));
    for (const u32 k : changed_) {
        const VkDeviceSize n = copies.empty() ? 0 : copies.back().srcOffset + copies.back().size - staging.offset;
        std::memcpy(to + n / 4, &places_[2 * size_t{k}], 8);
        if (!copies.empty() && copies.back().dstOffset + copies.back().size == u64{k} * 8) copies.back().size += 8;
        else copies.push_back({staging.offset + n, u64{k} * 8, 8});
    }
    changed_.clear();
    if (!dev_.As("the pool of textures").Record([&](VkCommandBuffer cmd) {
            VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            mb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            dev_.fn().vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
            dev_.fn().vkCmdCopyBuffer(cmd, staging.buffer, table_.buffer, static_cast<u32>(copies.size()), copies.data());
            mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            dev_.fn().vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
        }, why)) return "the pool of textures: " + why;
    return {};
}

// Every member's texture as it is now: found in the cache in no time when nothing happened to it, else brought up to date.
std::string TexturePool::Renew(AddressSpace& as, const u32* regs, int sampler_via_header, std::map<std::vector<u32>, VkSampler>& samplers,
                               const std::function<std::string(const u32*, const TexBinding&)>& problem) {
    if (!as.Unchanged(heads_, heads_size_, heads_stamp_)) as.Watch(heads_, heads_size_, heads_stamp_); // (a header that is written is news)
    TextureSet all(dev_, surfaces_.copier(), &textures_, &surfaces_, as.id());
    std::vector<std::pair<const std::pair<u32, u32>, Member>*> of;
    std::vector<std::pair<const std::pair<u32, u32>, Member>*> none;
    for (auto& m : members_) {
        const auto& [handle, kind] = m.first;
        const TexBinding use = PoolBinding(kind);
        TextureDescriptors d;
        std::string why;
        CloseReads close(as);
        bool there = ReadTextureDescriptorsOf(regs, close, handle, d, why, sampler_via_header);
        if (there) {
            const TextureHeader h = DecodeTic(d.tic);
            there = h.type != TicType::D1Buffer && TextureFitsUse(h, use) && SampledType(h) == 0 && as.Find(h.address) && problem(d.tic, use).empty() && all.AddPooled(d, use, static_cast<u32>(of.size())).empty();
        }
        if (there) of.push_back(&m); else none.push_back(&m);
    }
    if (std::string e = all.Create(as, samplers); !e.empty()) return e;
    if (all.uploads()) {
        std::string why, bad;
        if (!dev_.As("textures filled").Record([&](VkCommandBuffer cmd) { bad = all.RecordUpload(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT); }, why)) return why;
        if (!bad.empty()) return bad;
    }
    std::vector<VkDescriptorImageInfo> infos;
    std::vector<VkWriteDescriptorSet> writes;
    infos.reserve(of.size());
    bool room = true;
    all.Each([&](u32 k, VkImageView view, VkSampler sampler) {
        auto& [key, m] = *of[k];
        if (m.slot != kPoolNone && m.view == view && m.sampler == sampler) return;
        if (free_->empty()) { room = false; return; }
        Leave(m.slot);
        m = {free_->back(), view, sampler}; // (another number: recorded work may still read the old one)
        free_->pop_back();
        room &= Place(key.first, key.second, m.slot);
        infos.push_back({sampler, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL});
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = set_;
        w.dstArrayElement = m.slot;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w.pImageInfo = &infos.back();
        writes.push_back(w);
    });
    for (auto* n : none) {
        Leave(n->second.slot);
        n->second = {};
        room &= Place(n->first.first, n->first.second, kPoolNone); // (not asked for again)
    }
    if (!writes.empty()) dev_.fn().vkUpdateDescriptorSets(dev_.device(), static_cast<u32>(writes.size()), writes.data(), 0, nullptr);
    all.Recorded();
    if (!room) { ++full; const AddressSpace* const here = as_; Forget(); as_ = here; }
    return {};
}

} // namespace nexus::gpu::vk
