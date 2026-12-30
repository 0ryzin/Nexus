// SPDX-License-Identifier: GPL-3.0-or-later
// Pipelines (pipelines.h). Original NEXUS code.
#include "gpu/vk/pipelines.h"

#include "common/named_thread.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <thread>

namespace nexus::gpu::vk {

namespace {
// The plain words of a state, in one order for writing, reading and comparing.
template <typename S, typename F> void Words(S& s, const F& f) {
    for (auto* v : {&s.topology, &s.patch_points, &s.restart, &s.viewports, &s.windows, &s.windows_exclusive, &s.depth_clamp, &s.discard, &s.polygon_mode, &s.depth_bias,
                    &s.cull_mode, &s.front_face, &s.smooth_lines, &s.provoking_last, &s.conservative, &s.negative_one_to_one, &s.samples, &s.min_shading, &s.sample_mask,
                    &s.alpha_to_coverage, &s.alpha_to_one, &s.custom_positions, &s.positions[0], &s.positions[1], &s.positions[2], &s.positions[3], &s.depth_test,
                    &s.depth_write, &s.depth_op, &s.stencil_test, &s.depth_bounds, &s.logic, &s.logic_op})
        f(*v);
    for (auto& side : s.stencil) for (auto& v : side) f(v);
}
VkShaderStageFlagBits StageBit(shader::SpirvStage s) {
    switch (s) {
    case shader::SpirvStage::TessControl: return VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT;
    case shader::SpirvStage::Task: return VK_SHADER_STAGE_TASK_BIT_EXT;
    case shader::SpirvStage::Mesh: return VK_SHADER_STAGE_MESH_BIT_EXT;
    case shader::SpirvStage::TessEval: return VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
    case shader::SpirvStage::Geometry: return VK_SHADER_STAGE_GEOMETRY_BIT;
    case shader::SpirvStage::Fragment: return VK_SHADER_STAGE_FRAGMENT_BIT;
    case shader::SpirvStage::Compute: return VK_SHADER_STAGE_COMPUTE_BIT;
    default: return VK_SHADER_STAGE_VERTEX_BIT;
    }
}
constexpr size_t kBlendWords = sizeof(VkPipelineColorBlendAttachmentState) / 4;
static_assert(kBlendWords == 8 && sizeof(VkVertexInputBindingDescription) == 12 && sizeof(VkVertexInputAttributeDescription) == 16);
} // namespace

void GraphicsState::Write(std::vector<u32>& w) const {
    Words(*this, [&](const u32& v) { w.push_back(v); });
    w.push_back(static_cast<u32>(targets.size()) | static_cast<u32>(blend.size()) << 8 | static_cast<u32>(bindings.size()) << 16 | static_cast<u32>(attributes.size()) << 24);
    w.insert(w.end(), targets.begin(), targets.end());
    const auto raw = [&](const auto& v) {
        const size_t at = w.size(), n = v.size() * sizeof v[0] / 4;
        w.resize(at + n);
        if (n) std::memcpy(w.data() + at, v.data(), n * 4);
    };
    raw(blend);
    raw(bindings);
    raw(attributes);
}
bool GraphicsState::Read(const std::vector<u32>& w) {
    size_t at = 0;
    bool ok = true;
    Words(*this, [&](u32& v) { if (at < w.size()) v = w[at++]; else ok = false; });
    if (!ok || at >= w.size()) return false;
    const u32 n = w[at++], nt = n & 0xFF, nb = n >> 8 & 0xFF, nv = n >> 16 & 0xFF, na = n >> 24;
    if (nt < 2 || nt > 10 || nb > 8 || nb > nt - 2 || nv > 17 || na > 32 || w.size() != at + nt + nb * kBlendWords + nv * 3 + na * 4) return false;
    targets.assign(w.begin() + static_cast<std::ptrdiff_t>(at), w.begin() + static_cast<std::ptrdiff_t>(at + nt));
    at += nt;
    const auto raw = [&](auto& v, u32 count) {
        v.resize(count);
        const size_t bytes = count * sizeof v[0];
        if (bytes) std::memcpy(v.data(), w.data() + at, bytes);
        at += bytes / 4;
    };
    raw(blend, nb);
    raw(bindings, nv);
    raw(attributes, na);
    // what would be undefined behaviour in the driver is not let through; its own limits were met when it was written
    return viewports >= 1 && viewports <= 16 && windows <= 8 && samples >= 1 && samples <= 16 && std::has_single_bit(samples) && targets.back() == samples && patch_points <= 32 &&
           topology <= VK_PRIMITIVE_TOPOLOGY_PATCH_LIST && polygon_mode <= VK_POLYGON_MODE_POINT && cull_mode <= 3 && front_face <= 1 && depth_op <= 7 && logic_op <= 15;
}

Pipelines::~Pipelines() {
    { std::lock_guard<std::mutex> l(m_); stop_ = true; jobs_.clear(); urgent_.clear(); }
    work_.notify_all();
    for (std::thread& t : threads_) t.join();
    for (auto& [k, j] : pending_) Destroy(j->made);
    for (Better& b : better_) Destroy(b.job->made);
    for (const auto& j : not_used_) Destroy(j->made);
    for (Pipeline& p : replaced_) Destroy(p);
    for (auto& [k, p] : graphics_) Destroy(p);
    for (auto& [k, p] : compute_) Destroy(p);
    for (auto& [k, p] : passes_) dev_.fn().vkDestroyRenderPass(dev_.device(), p, nullptr);
}
void Pipelines::Destroy(Pipeline& p) const {
    const auto& f = dev_.fn();
    const VkDevice d = dev_.device();
    if (p.pipeline) f.vkDestroyPipeline(d, p.pipeline, nullptr);
    if (p.layout) f.vkDestroyPipelineLayout(d, p.layout, nullptr);
    if (p.set_layout) f.vkDestroyDescriptorSetLayout(d, p.set_layout, nullptr);
    p = {};
}

VkRenderPass Pipelines::RenderPass(const std::vector<u32>& t, std::string& why) {
    if (auto it = passes_.find(t); it != passes_.end()) return it->second;
    const size_t locations = t.size() - 2;
    const VkFormat depth = static_cast<VkFormat>(t[locations]);
    const VkSampleCountFlagBits samples = static_cast<VkSampleCountFlagBits>(t[locations + 1]);
    std::vector<VkAttachmentDescription> att;
    std::vector<VkAttachmentReference> refs(locations, {VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED});
    for (size_t k = 0; k < locations; ++k) {
        if (!t[k]) continue;
        refs[k] = {static_cast<u32>(att.size()), VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        att.push_back({0, static_cast<VkFormat>(t[k]), samples, VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                       VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL});
    }
    VkAttachmentReference zref{static_cast<u32>(att.size()), VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    if (depth)
        att.push_back({0, depth, samples, VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_LOAD,
                       VK_ATTACHMENT_STORE_OP_STORE, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL});
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = static_cast<u32>(refs.size());
    sub.pColorAttachments = refs.data();
    sub.pDepthStencilAttachment = depth ? &zref : nullptr;
    VkRenderPassCreateInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rp.attachmentCount = static_cast<u32>(att.size());
    rp.pAttachments = att.data();
    rp.subpassCount = 1;
    rp.pSubpasses = &sub;
    VkRenderPass pass = VK_NULL_HANDLE;
    if (VkResult r = dev_.fn().vkCreateRenderPass(dev_.device(), &rp, nullptr, &pass); r) {
        why = std::string("vkCreateRenderPass failed: ") + ResultName(r);
        return VK_NULL_HANDLE;
    }
    passes_.emplace(t, pass);
    return pass;
}

std::string Pipelines::Make(const GraphicsState* s, const std::vector<ShaderPtr>& shaders, VkRenderPass pass, Pipeline& p, bool quick) const {
    const auto& f = dev_.fn();
    const VkDevice device = dev_.device();
    std::vector<VkShaderModule> modules;
    const auto end = [&](const std::string& e) {
        for (VkShaderModule m : modules) f.vkDestroyShaderModule(device, m, nullptr);
        if (!e.empty()) Destroy(p);
        return e;
    };
    const auto fail = [&](const char* what, VkResult r) { return end(std::string(what) + " failed: " + ResultName(r)); };
    std::vector<VkDescriptorSetLayoutBinding> lb;
    for (const ShaderPtr& ptr : shaders) {
        const shader::CompiledShader& sh = *ptr;
        const VkShaderStageFlags stage = StageBit(sh.stage);
        for (u32 i = 0; i < 18; ++i) if (sh.cbufs_used >> i & 1) lb.push_back({sh.iface.cbuf_binding_base + i, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, stage, nullptr});
        for (u32 r = 0; r < sh.textures.size(); ++r)
            if (!sh.iface.texture_absent.count(sh.textures[r].first))
                lb.push_back({sh.iface.texture_binding_base + r, sh.iface.texture_buffer.count(sh.textures[r].first) ? VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, stage, nullptr});
        if (sh.Records()) lb.push_back({sh.iface.image_binding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, stage, nullptr});
        if (sh.uses_global) lb.push_back({sh.iface.global_table_binding, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, stage, nullptr});
    }
    VkDescriptorSetLayoutCreateInfo sl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    sl.bindingCount = static_cast<u32>(lb.size());
    sl.pBindings = lb.data();
    if (VkResult r = f.vkCreateDescriptorSetLayout(device, &sl, nullptr, &p.set_layout); r) return fail("vkCreateDescriptorSetLayout", r);
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    const VkDescriptorSetLayout sets[2] = {p.set_layout, dev_.texture_pool_layout()};
    pl.setLayoutCount = std::any_of(shaders.begin(), shaders.end(), [](const ShaderPtr& sh) { return sh->uses_pool; }) ? 2 : 1;
    if (pl.setLayoutCount == 2 && !sets[1]) return end("a program that uses the pool of textures, which this device has not");
    pl.pSetLayouts = sets;
    const VkPushConstantRange vertex_id{VK_SHADER_STAGE_VERTEX_BIT, 0, 4};
    if (s) { pl.pushConstantRangeCount = 1; pl.pPushConstantRanges = &vertex_id; }
    if (VkResult r = f.vkCreatePipelineLayout(device, &pl, nullptr, &p.layout); r) return fail("vkCreatePipelineLayout", r);

    std::vector<VkPipelineShaderStageCreateInfo> stages;
    for (const ShaderPtr& sh : shaders) {
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = sh->spirv.size() * 4;
        mi.pCode = sh->spirv.data();
        VkShaderModule m;
        if (VkResult r = f.vkCreateShaderModule(device, &mi, nullptr, &m); r) return fail("vkCreateShaderModule", r);
        modules.push_back(m);
        VkPipelineShaderStageCreateInfo si{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        si.stage = StageBit(sh->stage);
        si.module = m;
        si.pName = "main";
        stages.push_back(si);
    }
    if (!s) {
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage = stages[0];
        ci.layout = p.layout;
        ci.flags = VK_PIPELINE_CREATE_DISPATCH_BASE_BIT | (quick ? VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT : 0); // large grids run as several vkCmdDispatchBase
        if (VkResult r = f.vkCreateComputePipelines(device, dev_.pipeline_cache(), 1, &ci, nullptr, &p.pipeline); r) return fail("vkCreateComputePipelines", r);
        return end({});
    }
    p.render_pass = pass;
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = static_cast<u32>(s->bindings.size());
    vi.pVertexBindingDescriptions = s->bindings.data();
    vi.vertexAttributeDescriptionCount = static_cast<u32>(s->attributes.size());
    vi.pVertexAttributeDescriptions = s->attributes.data();
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = static_cast<VkPrimitiveTopology>(s->topology);
    ia.primitiveRestartEnable = s->restart ? VK_TRUE : VK_FALSE;
    VkPipelineTessellationStateCreateInfo ts{VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO};
    ts.patchControlPoints = s->patch_points;
    VkPipelineViewportDepthClipControlCreateInfoEXT clip_ci{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT};
    clip_ci.negativeOneToOne = VK_TRUE;
    VkPipelineViewportStateCreateInfo vs{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    if (s->negative_one_to_one && !lose_minus_one) vs.pNext = &clip_ci;
    vs.viewportCount = vs.scissorCount = s->viewports;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.depthClampEnable = s->depth_clamp;
    rs.rasterizerDiscardEnable = s->discard;
    rs.polygonMode = static_cast<VkPolygonMode>(s->polygon_mode);
    rs.depthBiasEnable = s->depth_bias;
    rs.cullMode = s->cull_mode;
    rs.frontFace = static_cast<VkFrontFace>(s->front_face);
    rs.lineWidth = 1.0f; // (dynamic)
    VkPipelineRasterizationLineStateCreateInfoEXT line_ci{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_LINE_STATE_CREATE_INFO_EXT};
    line_ci.lineRasterizationMode = VK_LINE_RASTERIZATION_MODE_RECTANGULAR_SMOOTH_EXT;
    if (s->smooth_lines) rs.pNext = &line_ci;
    VkPipelineRasterizationProvokingVertexStateCreateInfoEXT provoking_ci{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT};
    provoking_ci.provokingVertexMode = VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT;
    if (s->provoking_last) { provoking_ci.pNext = rs.pNext; rs.pNext = &provoking_ci; }
    VkPipelineRasterizationConservativeStateCreateInfoEXT conservative_ci{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_CONSERVATIVE_STATE_CREATE_INFO_EXT};
    conservative_ci.conservativeRasterizationMode = VK_CONSERVATIVE_RASTERIZATION_MODE_OVERESTIMATE_EXT;
    if (s->conservative) { conservative_ci.pNext = rs.pNext; rs.pNext = &conservative_ci; }
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = static_cast<VkSampleCountFlagBits>(s->samples);
    ms.minSampleShading = std::bit_cast<float>(s->min_shading);
    ms.sampleShadingEnable = ms.minSampleShading > 0.0f;
    ms.pSampleMask = &s->sample_mask;
    ms.alphaToCoverageEnable = s->alpha_to_coverage;
    ms.alphaToOneEnable = s->alpha_to_one;
    VkSampleLocationEXT at[16];
    for (u32 i = 0; i < 16; ++i) { const u32 b = s->positions[i / 4] >> (i % 4 * 8); at[i] = {static_cast<float>(b & 0xF) / 16.0f, static_cast<float>(b >> 4 & 0xF) / 16.0f}; }
    VkPipelineSampleLocationsStateCreateInfoEXT locations{VK_STRUCTURE_TYPE_PIPELINE_SAMPLE_LOCATIONS_STATE_CREATE_INFO_EXT};
    locations.sampleLocationsEnable = VK_TRUE;
    locations.sampleLocationsInfo = {VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT, nullptr, ms.rasterizationSamples, {1, 1}, s->samples, at};
    if (s->custom_positions) ms.pNext = &locations;
    VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    dss.depthTestEnable = s->depth_test;
    dss.depthWriteEnable = s->depth_write;
    dss.depthCompareOp = static_cast<VkCompareOp>(s->depth_op);
    dss.stencilTestEnable = s->stencil_test;
    dss.depthBoundsTestEnable = s->depth_bounds;
    for (int side = 0; side < 2; ++side) {
        VkStencilOpState& o = side ? dss.back : dss.front;
        o = {static_cast<VkStencilOp>(s->stencil[side][0]), static_cast<VkStencilOp>(s->stencil[side][1]), static_cast<VkStencilOp>(s->stencil[side][2]), static_cast<VkCompareOp>(s->stencil[side][3]), 0, 0, 0};
    }
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = static_cast<u32>(s->blend.size());
    cb.pAttachments = s->blend.data();
    cb.logicOpEnable = s->logic;
    cb.logicOp = static_cast<VkLogicOp>(s->logic_op);
    std::vector<VkDynamicState> dyn{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_LINE_WIDTH};
    if (s->depth_bias) dyn.push_back(VK_DYNAMIC_STATE_DEPTH_BIAS);
    if (s->depth_bounds) dyn.push_back(VK_DYNAMIC_STATE_DEPTH_BOUNDS);
    if (s->stencil_test) dyn.insert(dyn.end(), {VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE});
    VkPipelineDiscardRectangleStateCreateInfoEXT windows_ci{VK_STRUCTURE_TYPE_PIPELINE_DISCARD_RECTANGLE_STATE_CREATE_INFO_EXT};
    windows_ci.discardRectangleMode = s->windows_exclusive ? VK_DISCARD_RECTANGLE_MODE_EXCLUSIVE_EXT : VK_DISCARD_RECTANGLE_MODE_INCLUSIVE_EXT;
    windows_ci.discardRectangleCount = s->windows;
    if (s->windows) dyn.push_back(VK_DYNAMIC_STATE_DISCARD_RECTANGLE_EXT);
    VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    ds.dynamicStateCount = static_cast<u32>(dyn.size());
    ds.pDynamicStates = dyn.data();
    VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    if (s->windows) gi.pNext = &windows_ci;
    if (quick) gi.flags = VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT;
    gi.stageCount = static_cast<u32>(stages.size());
    gi.pStages = stages.data();
    gi.pVertexInputState = &vi;
    gi.pInputAssemblyState = &ia;
    gi.pTessellationState = s->patch_points ? &ts : nullptr;
    gi.pViewportState = &vs;
    gi.pRasterizationState = &rs;
    gi.pMultisampleState = &ms;
    gi.pColorBlendState = &cb;
    gi.pDepthStencilState = s->targets[s->targets.size() - 2] ? &dss : nullptr;
    gi.pDynamicState = &ds;
    gi.layout = p.layout;
    gi.renderPass = pass;
    if (VkResult r = f.vkCreateGraphicsPipelines(device, dev_.pipeline_cache(), 1, &gi, nullptr, &p.pipeline); r) return fail("vkCreateGraphicsPipelines", r);
    return end({});
}

std::vector<u32> Pipelines::KeyOf(const GraphicsState& s, const std::vector<ShaderPtr>& shaders) {
    std::vector<u32> key;
    key.reserve(160);
    for (const ShaderPtr& p : shaders) { const u64 a = reinterpret_cast<std::uintptr_t>(p.get()); key.push_back(static_cast<u32>(a)); key.push_back(static_cast<u32>(a >> 32)); }
    s.Write(key);
    return key;
}
void Pipelines::Note(const GraphicsState* s, const std::vector<ShaderPtr>& shaders) {
    if (!list) return;
    PipelineRecord r;
    for (const ShaderPtr& p : shaders) { if (!p->cache_key) return; r.shaders.push_back(p->cache_key); }
    if (s) s->Write(r.state);
    list->Add(std::move(r));
}

void Pipelines::Help(bool urgent) {
    if (!urgent) AfterTheGame(); // (somebody waits for the other)
    std::deque<std::shared_ptr<Job>>& from = urgent ? urgent_ : jobs_;
    std::unique_lock<std::mutex> l(m_);
    for (;;) {
        work_.wait(l, [&] { return stop_ || !from.empty(); });
        if (stop_) return;
        const std::shared_ptr<Job> j = std::move(from.front());
        from.pop_front();
        l.unlock();
        Pipeline p;
        std::string why = Make(j->compute ? nullptr : &j->state, j->shaders, j->pass, p, j->quick);
        l.lock();
        j->made = p;
        j->why = std::move(why);
        j->done = true;
        finished_.notify_all();
    }
}
std::shared_ptr<Pipelines::Job> Pipelines::Quick(const std::shared_ptr<Job>& good) {
    auto q = std::make_shared<Job>();
    q->compute = good->compute;
    q->state = good->state;
    q->shaders = good->shaders;
    q->pass = good->pass;
    q->quick = true;
    const auto since = clock::now();
    std::unique_lock<std::mutex> l(m_);
    urgent_.push_back(q);
    work_.notify_all();
    finished_.wait(l, [&] { return good->done || (q->done && q->why.empty()); });
    if (good->done) {
        if (const auto at = std::find(urgent_.begin(), urgent_.end(), q); at != urgent_.end()) urgent_.erase(at);
        else not_used_.push_back(q);
        return nullptr;
    }
    ++quick_;
    quick_ns_ += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - since).count());
    return q;
}
// A finished one goes to the others.
const Pipeline* Pipelines::Take(std::map<std::vector<u32>, std::shared_ptr<Job>>::iterator at, std::string& why) {
    const std::shared_ptr<Job> j = at->second;
    std::vector<u32> key = at->first;
    pending_.erase(at);
    if (!j->why.empty()) { why = j->why; return nullptr; }
    keep_.insert(keep_.end(), j->shaders.begin(), j->shaders.end());
    const Pipeline* p = &graphics_.emplace(std::move(key), j->made).first->second;
    Note(&j->state, j->shaders);
    return p;
}

void Pipelines::StartHelpers() {
    if (!threads_.empty()) return;
    const unsigned n = helpers ? helpers : std::clamp(std::thread::hardware_concurrency() / 2, 1u, 8u);
    for (unsigned k = 0; k <= n; ++k) threads_.emplace_back([this, k] { Help(!k); });
}
void Pipelines::TakeBetter() {
    if (better_.empty() || ++looked_ % 32) return;
    std::lock_guard<std::mutex> l(m_);
    std::erase_if(better_, [&](Better& b) {
        if (!b.job->done) return false;
        if (b.job->why.empty()) { replaced_.push_back(*b.place); *b.place = b.job->made; }
        return true;
    });
}

const Pipeline* Pipelines::Graphics(const GraphicsState& s, const std::vector<ShaderPtr>& shaders, std::string& why, bool* later, bool wait_a_little) {
    TakeBetter();
    std::vector<u32> key = KeyOf(s, shaders);
    if (last_ && key == last_key_) return last_; // (most draws are like the one before)
    auto it = graphics_.find(key);
    if (it == graphics_.end()) {
        const VkRenderPass pass = RenderPass(s.targets, why);
        if (!pass) return nullptr;
        const auto from = clock::now();
        auto job = pending_.find(key);
        if (job == pending_.end() && background) {
            StartHelpers();
            auto j = std::make_shared<Job>();
            j->state = s;
            j->shaders = shaders;
            j->pass = pass;
            job = pending_.emplace(key, j).first;
            std::unique_lock<std::mutex> l(m_);
            jobs_.push_back(j);
            work_.notify_all();
            finished_.wait_for(l, std::chrono::milliseconds(later ? 1 : moment_ms), [&] { return j->done; }); // (from the driver's cache it is there at once)
            l.unlock();
            Made(from);
        }
        if (job != pending_.end()) {
            Job& j = *job->second;
            {
                std::unique_lock<std::mutex> l(m_);
                if (!j.done && later && wait_a_little) {
                    const auto since = clock::now();
                    if (const auto left = patience.Left(); left > std::chrono::microseconds(500)) finished_.wait_for(l, left, [&] { return j.done; });
                    patience.Spend(clock::now() - since);
                    Made(since, false);
                }
                if (!j.done && later) { *later = true; return nullptr; }
                if (!j.done) { // a draw that cannot do without: its turn comes first, and until it is there one without optimisation does
                    if (const auto q = std::find(jobs_.begin(), jobs_.end(), job->second); q != jobs_.end()) { auto me = std::move(*q); jobs_.erase(q); jobs_.push_front(std::move(me)); }
                    const std::shared_ptr<Job> mine = job->second;
                    l.unlock();
                    const std::shared_ptr<Job> quick = Quick(mine);
                    Made(from, false);
                    if (quick) {
                        pending_.erase(job);
                        keep_.insert(keep_.end(), shaders.begin(), shaders.end());
                        Pipeline* const at = &graphics_.emplace(key, quick->made).first->second;
                        Note(&s, shaders);
                        better_.push_back({at, mine});
                        last_key_ = std::move(key);
                        return last_ = at;
                    }
                }
            }
            const Pipeline* const p = Take(job, why);
            if (!p) return nullptr;
            last_key_ = std::move(key);
            return last_ = p;
        }
        Pipeline p;
        if (why = Make(&s, shaders, pass, p); !why.empty()) return nullptr;
        Made(from);
        keep_.insert(keep_.end(), shaders.begin(), shaders.end());
        it = graphics_.emplace(key, p).first;
        Note(&s, shaders);
    }
    last_key_ = std::move(key);
    return last_ = &it->second;
}
const Pipeline* Pipelines::Compute(const ShaderPtr& sh, std::string& why) {
    TakeBetter();
    auto it = compute_.find(sh.get());
    if (it == compute_.end()) {
        Pipeline p;
        const auto from = clock::now();
        std::shared_ptr<Job> j;
        bool good = !background;
        if (background) {
            StartHelpers();
            j = std::make_shared<Job>();
            j->compute = true;
            j->shaders = {sh};
            std::unique_lock<std::mutex> l(m_);
            jobs_.push_front(j);
            work_.notify_all();
            good = finished_.wait_for(l, std::chrono::milliseconds(moment_ms), [&] { return j->done; });
            if (good) { p = j->made; why = j->why; }
        } else why = Make(nullptr, {sh}, VK_NULL_HANDLE, p);
        if (!good) {
            if (const std::shared_ptr<Job> q = Quick(j)) p = q->made;
            else { good = true; std::lock_guard<std::mutex> l(m_); p = j->made; why = j->why; }
        }
        if (good && !why.empty()) return nullptr;
        Made(from);
        keep_.push_back(sh);
        it = compute_.emplace(sh.get(), p).first;
        Note(nullptr, {sh});
        if (!good) better_.push_back({&it->second, j});
    }
    return &it->second;
}

size_t Pipelines::Prebuild(const std::vector<PipelineRecord>& records, const shader::ShaderCache& cache, const std::function<bool(u32, u32)>& progress) {
    struct Job { bool compute = false; GraphicsState state; std::vector<ShaderPtr> shaders; std::vector<u32> key; VkRenderPass pass = VK_NULL_HANDLE; Pipeline made; bool ok = false; };
    std::vector<Job> jobs;
    std::string why;
    for (const PipelineRecord& r : records) {
        Job j;
        j.compute = r.state.empty();
        for (u64 k : r.shaders) j.shaders.push_back(cache.Find(k));
        if (j.shaders.empty() || std::any_of(j.shaders.begin(), j.shaders.end(), [](const ShaderPtr& p) { return !p || !p->Ok(); })) continue; // (its programs are not there any more)
        if (j.compute) {
            if (j.shaders.size() != 1 || j.shaders[0]->stage != shader::SpirvStage::Compute || compute_.count(j.shaders[0].get())) continue;
        } else {
            u32 seen = 0;
            for (const ShaderPtr& p : j.shaders) { const u32 b = StageBit(p->stage); if (seen & b || p->stage == shader::SpirvStage::Compute) seen = ~0u; else seen |= b; }
            if (seen == ~0u || !(seen & (VK_SHADER_STAGE_VERTEX_BIT | (dev_.caps().mesh ? VK_SHADER_STAGE_MESH_BIT_EXT : 0))) || !j.state.Read(r.state)) continue;
            j.key = KeyOf(j.state, j.shaders);
            if (graphics_.count(j.key) || !(j.pass = RenderPass(j.state.targets, why))) continue;
        }
        jobs.push_back(std::move(j));
    }
    const u32 total = static_cast<u32>(jobs.size());
    std::atomic<u32> next{0}, done{0};
    std::atomic<bool> stop{false};
    const auto work = [&](bool tell) {
        for (u32 k; !stop && (k = next.fetch_add(1)) < total;) {
            Job& j = jobs[k];
            j.ok = Make(j.compute ? nullptr : &j.state, j.shaders, j.pass, j.made).empty();
            const u32 n = ++done;
            if (tell && progress && !progress(n, total)) stop = true;
        }
    };
    if (progress && !progress(0, total)) return 0;
    std::vector<std::thread> helpers;
    const u32 threads = std::min(total, std::clamp(std::thread::hardware_concurrency(), 1u, 16u));
    for (u32 k = 1; k < threads; ++k) helpers.emplace_back(work, false);
    work(true);
    for (std::thread& t : helpers) t.join();
    size_t made = 0;
    for (Job& j : jobs) {
        if (!j.ok) continue;
        const bool added = j.compute ? compute_.emplace(j.shaders[0].get(), j.made).second : graphics_.emplace(std::move(j.key), j.made).second;
        if (!added) { Destroy(j.made); continue; }
        keep_.insert(keep_.end(), j.shaders.begin(), j.shaders.end());
        ++made;
    }
    if (progress) progress(total, total);
    return made;
}

} // namespace nexus::gpu::vk
