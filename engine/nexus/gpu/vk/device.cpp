// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Vulkan device. Original NEXUS code.
#include "common/work.h"
#include "gpu/shader/ir.h"
#include "gpu/vk/device.h"

#include "common/memory_use.h"
#include "common/host_alloc.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>

namespace nexus::gpu::vk {

namespace {
#define NEXUS_VK_TRY(call, what) do { const VkResult r_ = (call); if (r_ != VK_SUCCESS) { why = std::string(what) + ": " + ResultName(r_); return false; } } while (0)

int Rank(VkPhysicalDeviceType t) {
    switch (t) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return 4;
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return 3;
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return 2;
    case VK_PHYSICAL_DEVICE_TYPE_CPU: return 1;
    default: return 0;
    }
}
} // namespace

std::unique_ptr<Device> Device::Create(const DeviceOptions& opt, std::string& why) {
    std::unique_ptr<Device> d(new Device());
    Functions& f = d->f_;
    if (!LoadVulkan(f, why)) return nullptr;
    u32 version = VK_API_VERSION_1_0;
    if (f.vkEnumerateInstanceVersion) f.vkEnumerateInstanceVersion(&version);
    if (version < VK_API_VERSION_1_2) { why = "the Vulkan loader is older than 1.2"; return nullptr; }

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "NEXUS";
    app.pEngineName = "NEXUS";
    app.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    const char* layer = "VK_LAYER_KHRONOS_validation";
    if (opt.validation) { ici.enabledLayerCount = 1; ici.ppEnabledLayerNames = &layer; }
    ici.enabledExtensionCount = static_cast<u32>(opt.instance_extensions.size());
    ici.ppEnabledExtensionNames = opt.instance_extensions.data();
    VkResult r = f.vkCreateInstance(&ici, nullptr, &d->instance_);
    if (r != VK_SUCCESS && opt.validation) { ici.enabledLayerCount = 0; r = f.vkCreateInstance(&ici, nullptr, &d->instance_); }
    if (r != VK_SUCCESS) { why = std::string("vkCreateInstance: ") + ResultName(r); return nullptr; }
    if (!LoadInstance(f, d->instance_, why)) return nullptr;

    u32 n = 0;
    f.vkEnumeratePhysicalDevices(d->instance_, &n, nullptr);
    std::vector<VkPhysicalDevice> devs(n);
    f.vkEnumeratePhysicalDevices(d->instance_, &n, devs.data());
    int best = -1;
    for (const VkPhysicalDevice& p : devs) {
        VkPhysicalDeviceProperties pr;
        f.vkGetPhysicalDeviceProperties(p, &pr);
        if (pr.apiVersion < VK_API_VERSION_1_2) continue;
        int rank = Rank(pr.deviceType);
        if (opt.index >= 0 && &p == &devs[0] + opt.index) rank += 50; // (NEXUS's choice; a name given for a test is stronger)
        if (!opt.prefer.empty() && std::strstr(pr.deviceName, opt.prefer.c_str())) rank += 100;
        if (rank > best) { best = rank; d->phys_ = p; }
    }
    if (!d->phys_) { why = "no Vulkan 1.2 device"; return nullptr; }

    VkPhysicalDeviceProperties pr;
    f.vkGetPhysicalDeviceProperties(d->phys_, &pr);
    Capabilities& c = d->caps_;
    c.device_name = pr.deviceName;
    c.api_version = pr.apiVersion;
    c.vendor_id = pr.vendorID;
    c.device_id = pr.deviceID;
    c.gather_nudge = c.vendor_id == 0x1002 || c.vendor_id == 0x8086 || c.vendor_id == 0x5143; // AMD, Intel, Qualcomm
    if (const char* e = std::getenv("NEXUS_VK_GATHER_NUDGE")) c.gather_nudge = *e == '1';
    c.type = pr.deviceType;
    c.cpu = pr.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
    c.limits = DeviceLimits::From(pr.limits);

    // device extensions
    std::vector<VkExtensionProperties> exts;
    {
        u32 en = 0;
        f.vkEnumerateDeviceExtensionProperties(d->phys_, nullptr, &en, nullptr);
        exts.resize(en);
        f.vkEnumerateDeviceExtensionProperties(d->phys_, nullptr, &en, exts.data());
        exts.resize(en);
    }
    auto Has = [&exts](const char* name) {
        for (const VkExtensionProperties& e : exts)
            if (!std::strcmp(e.extensionName, name)) return true;
        return false;
    };
    d->budget_known_ = Has(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
    // what the device supports
    VkPhysicalDeviceVulkan12Features have12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceFeatures2 have{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    have.pNext = &have12;
    VkPhysicalDeviceVulkan11Features have11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    VkPhysicalDeviceDepthClipControlFeaturesEXT have_clip{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT};
    VkPhysicalDeviceLineRasterizationFeaturesEXT have_lines{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LINE_RASTERIZATION_FEATURES_EXT};
    VkPhysicalDeviceTransformFeedbackFeaturesEXT have_xfb{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT};
    VkPhysicalDeviceProvokingVertexFeaturesEXT have_provoking{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT};
    VkPhysicalDeviceCustomBorderColorFeaturesEXT have_border{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    VkPhysicalDeviceNonSeamlessCubeMapFeaturesEXT have_seams{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_NON_SEAMLESS_CUBE_MAP_FEATURES_EXT};
    VkPhysicalDeviceFaultFeaturesEXT have_fault{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};
    VkPhysicalDeviceMeshShaderFeaturesEXT have_mesh{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
    VkPhysicalDeviceMeshShaderPropertiesEXT meshes{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_PROPERTIES_EXT};
    VkPhysicalDeviceProvokingVertexPropertiesEXT provoking{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_PROPERTIES_EXT};
    VkPhysicalDeviceDiscardRectanglePropertiesEXT rectangles{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DISCARD_RECTANGLE_PROPERTIES_EXT};
    {
        have12.pNext = &have11;
        void** tail = &have11.pNext;
        if (Has(VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME)) { *tail = &have_provoking; tail = &have_provoking.pNext; }
        if (Has(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME)) { *tail = &have_border; tail = &have_border.pNext; }
        if (Has(VK_EXT_NON_SEAMLESS_CUBE_MAP_EXTENSION_NAME)) { *tail = &have_seams; tail = &have_seams.pNext; }
        if (Has(VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME)) { *tail = &have_xfb; tail = &have_xfb.pNext; }
        if (Has(VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME)) { *tail = &have_clip; tail = &have_clip.pNext; }
        if (Has(VK_EXT_MESH_SHADER_EXTENSION_NAME)) { *tail = &have_mesh; tail = &have_mesh.pNext; }
        if (Has(VK_EXT_DEVICE_FAULT_EXTENSION_NAME)) { *tail = &have_fault; tail = &have_fault.pNext; }
        if (Has(VK_EXT_LINE_RASTERIZATION_EXTENSION_NAME)) { *tail = &have_lines; tail = &have_lines.pNext; }
    }
    f.vkGetPhysicalDeviceFeatures2(d->phys_, &have);
    // float controls and driver name (Vulkan 1.2 properties)
    {
        PFN_vkGetPhysicalDeviceProperties2 props2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
            f.vkGetInstanceProcAddr(d->instance_, "vkGetPhysicalDeviceProperties2"));
        if (props2) {
            VkPhysicalDeviceVulkan12Properties p12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
            VkPhysicalDeviceVulkan11Properties p11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES};
            VkPhysicalDeviceExternalMemoryHostPropertiesEXT hostp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
            VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
            p2.pNext = &p12;
            p12.pNext = &p11;
            VkPhysicalDeviceSampleLocationsPropertiesEXT slp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLE_LOCATIONS_PROPERTIES_EXT};
            if (Has(VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME)) p11.pNext = &hostp;
            if (Has(VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME)) { slp.pNext = p11.pNext; p11.pNext = &slp; }
            if (Has(VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME)) { provoking.pNext = p11.pNext; p11.pNext = &provoking; }
            if (Has(VK_EXT_MESH_SHADER_EXTENSION_NAME)) { meshes.pNext = p11.pNext; p11.pNext = &meshes; }
            if (Has(VK_EXT_DISCARD_RECTANGLES_EXTENSION_NAME)) { rectangles.pNext = p11.pNext; p11.pNext = &rectangles; }
            props2(d->phys_, &p2);
            // positions are multiples of 1/16 in 0..15/16: what the guest's registers can express
            if (slp.sampleLocationSampleCounts && slp.sampleLocationCoordinateRange[0] <= 0.0f && slp.sampleLocationCoordinateRange[1] >= 0.9375f &&
                slp.sampleLocationSubPixelBits >= 4)
                c.sample_location_counts = slp.sampleLocationSampleCounts;
            c.max_allocation = p11.maxMemoryAllocationSize;
            c.host_import_align = hostp.minImportedHostPointerAlignment;
            c.driver_name = p12.driverName;
            c.rounds_depth24 = p12.driverID != VK_DRIVER_ID_AMD_PROPRIETARY;
            const VkSubgroupFeatureFlags ops = p11.subgroupSupportedOperations;
            c.wide_lanes = p11.subgroupSize > 32; // (a guest warp has 32 threads)
            if (std::getenv("NEXUS_VK_WIDE_LANES")) c.wide_lanes = true;
            if (ops & VK_SUBGROUP_FEATURE_BALLOT_BIT) c.lane_stages = p11.subgroupSupportedStages;
            if (ops & VK_SUBGROUP_FEATURE_SHUFFLE_BIT) c.shuffle_stages = p11.subgroupSupportedStages;
            if (ops & VK_SUBGROUP_FEATURE_QUAD_BIT)
                c.quad_stages = p11.subgroupSupportedStages & (p11.subgroupQuadOperationsInAllStages ? ~0u : VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT);
            if (ops & (c.wide_lanes ? VK_SUBGROUP_FEATURE_BALLOT_BIT : VK_SUBGROUP_FEATURE_VOTE_BIT)) c.vote_stages = p11.subgroupSupportedStages;
            c.denorm_preserve32 = p12.shaderDenormPreserveFloat32;
            c.denorm_flush32 = p12.shaderDenormFlushToZeroFloat32;
            c.signed_zero_inf_nan32 = p12.shaderSignedZeroInfNanPreserveFloat32;
        }
    }
    // Maxwell keeps denormals: ask for that where the driver can, else flushing where it can only
    // flush, else nothing (the driver's choice).
    c.denorm_mode = c.denorm_preserve32 ? shader::DenormMode::Preserve : c.denorm_flush32 ? shader::DenormMode::Flush : shader::DenormMode::Unspecified;

    VkPhysicalDeviceFeatures want{};
    const VkPhysicalDeviceFeatures& h = have.features;
    want.robustBufferAccess = c.robust_buffers = h.robustBufferAccess; // indices and offsets a game gets wrong read nothing, instead of ending the device
    want.geometryShader = c.geometry = h.geometryShader;
    want.tessellationShader = c.tessellation = h.tessellationShader;
    want.shaderInt64 = c.int64 = h.shaderInt64;
    want.shaderFloat64 = c.float64 = h.shaderFloat64;
    want.shaderImageGatherExtended = c.image_gather_extended = h.shaderImageGatherExtended;
    want.imageCubeArray = c.image_cube_array = h.imageCubeArray;
    want.independentBlend = c.independent_blend = h.independentBlend;
    want.depthClamp = c.depth_clamp = h.depthClamp;
    want.multiViewport = c.multi_viewport = h.multiViewport;
    want.samplerAnisotropy = c.sampler_anisotropy = h.samplerAnisotropy;
    if (h.samplerAnisotropy) c.least_anisotropy = std::min(opt.least_anisotropy, static_cast<u32>(pr.limits.maxSamplerAnisotropy));
    want.occlusionQueryPrecise = c.precise_occlusion = h.occlusionQueryPrecise;
    want.pipelineStatisticsQuery = c.pipeline_statistics = h.pipelineStatisticsQuery;
    want.sampleRateShading = c.sample_rate_shading = h.sampleRateShading;
    want.alphaToOne = c.alpha_to_one = h.alphaToOne;
    want.logicOp = c.logic_op = h.logicOp;
    want.dualSrcBlend = c.dual_source_blend = h.dualSrcBlend;
    want.depthBounds = c.depth_bounds = h.depthBounds;
    want.depthBiasClamp = c.depth_bias_clamp = h.depthBiasClamp;
    want.fillModeNonSolid = c.fill_mode_non_solid = h.fillModeNonSolid;
    want.wideLines = c.wide_lines = h.wideLines;
    if (h.wideLines) std::memcpy(c.line_widths, pr.limits.lineWidthRange, sizeof c.line_widths);
    want.largePoints = c.large_points = h.largePoints;
    want.shaderClipDistance = c.clip_distance = h.shaderClipDistance;
    want.fragmentStoresAndAtomics = c.fragment_stores_and_atomics = h.fragmentStoresAndAtomics;
    want.vertexPipelineStoresAndAtomics = c.vertex_stores_and_atomics = h.vertexPipelineStoresAndAtomics;
    want.textureCompressionBC = c.texture_bc = h.textureCompressionBC;
    c.recode = opt.recode;
    want.textureCompressionASTC_LDR = c.texture_astc_ldr = h.textureCompressionASTC_LDR;
    if (const char* off = std::getenv("NEXUS_VK_ASTC"); !opt.astc || (off && off[0] == '0')) c.texture_astc_ldr = false; // unpacked on the CPU, as for devices without
    want.textureCompressionETC2 = c.texture_etc2 = h.textureCompressionETC2;
    if (const char* off = std::getenv("NEXUS_VK_VERTEX_FORMATS"); !opt.vertex_formats || (off && off[0] == '0')) c.vertex_formats = false;
    if (const char* off = std::getenv("NEXUS_VK_ODD_FORMATS"); !opt.odd_formats || (off && off[0] == '0')) c.odd_formats = false;
    if (const char* off = std::getenv("NEXUS_VK_ETC2"); !opt.etc2 || (off && off[0] == '0')) c.texture_etc2 = false;
    VkPhysicalDeviceVulkan11Features want11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    if (h.drawIndirectFirstInstance && have11.shaderDrawParameters && !(std::getenv("NEXUS_VK_INDIRECT") && *std::getenv("NEXUS_VK_INDIRECT") == '0')) want.drawIndirectFirstInstance = want11.shaderDrawParameters = c.indirect = true;
    VkPhysicalDeviceVulkan12Features want12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    want12.bufferDeviceAddress = c.buffer_device_address = have12.bufferDeviceAddress;
    c.direct_images = c.buffer_device_address && c.int64 && c.vertex_stores_and_atomics && c.fragment_stores_and_atomics && !(std::getenv("NEXUS_VK_MIRRORS") && *std::getenv("NEXUS_VK_MIRRORS") == '0'); // (storage images in the card's memory)
    // a pool of textures (gpu/vk/texture_pool.h): descriptors that are written while others of the same set are in use
    c.texture_pool = c.vertex_stores_and_atomics && c.fragment_stores_and_atomics && have12.descriptorIndexing && have12.shaderSampledImageArrayNonUniformIndexing && have12.descriptorBindingPartiallyBound &&
                     have12.descriptorBindingSampledImageUpdateAfterBind && have12.descriptorBindingUpdateUnusedWhilePending && have12.runtimeDescriptorArray &&
                     !(std::getenv("NEXUS_VK_POOL") && *std::getenv("NEXUS_VK_POOL") == '0');
    if (c.texture_pool) want12.descriptorIndexing = want12.shaderSampledImageArrayNonUniformIndexing = want12.descriptorBindingPartiallyBound = want12.descriptorBindingSampledImageUpdateAfterBind =
        want12.descriptorBindingUpdateUnusedWhilePending = want12.runtimeDescriptorArray = VK_TRUE;
    want12.samplerFilterMinmax = c.filter_minmax = have12.samplerFilterMinmax;
    want12.samplerMirrorClampToEdge = c.mirror_clamp_to_edge = have12.samplerMirrorClampToEdge;

    u32 qn = 0;
    f.vkGetPhysicalDeviceQueueFamilyProperties(d->phys_, &qn, nullptr);
    std::vector<VkQueueFamilyProperties> qf(qn);
    f.vkGetPhysicalDeviceQueueFamilyProperties(d->phys_, &qn, qf.data());
    d->family_ = ~0u;
    for (u32 i = 0; i < qn; ++i)
        if ((qf[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) { d->family_ = i; break; }
    if (d->family_ == ~0u) { why = "no queue family with graphics and compute"; return nullptr; }
    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = d->family_;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    want11.pNext = &want12;
    dci.pNext = &want11;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.pEnabledFeatures = &want;
    // guest memory in place: the extension, device addresses and 64-bit integers (for the shaders'
    // table), and an alignment that guest allocations satisfy (common/host_alloc.h)
    std::vector<const char*> enable;
    const char* env = std::getenv("NEXUS_VK_HOST_IMPORT");
    const bool want_import = opt.host_import && !(env && env[0] == '0');
    if (want_import && Has(VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME) && c.buffer_device_address && c.int64 && c.host_import_align &&
        c.host_import_align <= kHostAllocationAlign && !(kHostAllocationAlign % c.host_import_align)) {
        enable.push_back(VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
        c.host_import = true;
    }
    VkPhysicalDeviceDepthClipControlFeaturesEXT want_clip{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT};
    VkPhysicalDeviceLineRasterizationFeaturesEXT want_lines{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LINE_RASTERIZATION_FEATURES_EXT};
    void** want_tail = &want12.pNext;
    if (Has(VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME) && have_clip.depthClipControl) {
        enable.push_back(VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME);
        want_clip.depthClipControl = VK_TRUE;
        *want_tail = &want_clip;
        want_tail = &want_clip.pNext;
        c.depth_clip_control = true;
    }
    if (Has(VK_EXT_LINE_RASTERIZATION_EXTENSION_NAME) && have_lines.smoothLines) {
        enable.push_back(VK_EXT_LINE_RASTERIZATION_EXTENSION_NAME);
        want_lines.smoothLines = VK_TRUE;
        *want_tail = &want_lines;
        want_tail = &want_lines.pNext;
        c.smooth_lines = true;
    }
    VkPhysicalDeviceProvokingVertexFeaturesEXT want_provoking{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT};
    if (have_provoking.provokingVertexLast && provoking.provokingVertexModePerPipeline) { // (else one mode for a whole render pass)
        enable.push_back(VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME);
        want_provoking.provokingVertexLast = VK_TRUE;
        *want_tail = &want_provoking;
        want_tail = &want_provoking.pNext;
        c.provoking_vertex_last = true;
    }
    VkPhysicalDeviceCustomBorderColorFeaturesEXT want_border{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    if (have_border.customBorderColors && have_border.customBorderColorWithoutFormat) {
        enable.push_back(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
        want_border.customBorderColors = want_border.customBorderColorWithoutFormat = VK_TRUE;
        *want_tail = &want_border;
        want_tail = &want_border.pNext;
        c.custom_border_color = true;
    }
    VkPhysicalDeviceNonSeamlessCubeMapFeaturesEXT want_seams{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_NON_SEAMLESS_CUBE_MAP_FEATURES_EXT};
    if (have_seams.nonSeamlessCubeMap) {
        enable.push_back(VK_EXT_NON_SEAMLESS_CUBE_MAP_EXTENSION_NAME);
        want_seams.nonSeamlessCubeMap = VK_TRUE;
        *want_tail = &want_seams;
        want_tail = &want_seams.pNext;
        c.non_seamless_cube = true;
    }
    if (Has(VK_EXT_DEPTH_RANGE_UNRESTRICTED_EXTENSION_NAME)) { enable.push_back(VK_EXT_DEPTH_RANGE_UNRESTRICTED_EXTENSION_NAME); c.depth_range_unrestricted = true; }
    if (Has(VK_EXT_CONSERVATIVE_RASTERIZATION_EXTENSION_NAME)) { enable.push_back(VK_EXT_CONSERVATIVE_RASTERIZATION_EXTENSION_NAME); c.conservative_raster = true; }
    if (Has(VK_EXT_DISCARD_RECTANGLES_EXTENSION_NAME)) { enable.push_back(VK_EXT_DISCARD_RECTANGLES_EXTENSION_NAME); c.max_discard_rectangles = rectangles.maxDiscardRectangles; }
    VkPhysicalDeviceTransformFeedbackFeaturesEXT want_xfb{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT};
    if (Has(VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME) && have_xfb.transformFeedback) {
        enable.push_back(VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME);
        want_xfb.transformFeedback = VK_TRUE;
        *want_tail = &want_xfb;
        want_tail = &want_xfb.pNext;
        c.transform_feedback = true;
    }
    VkPhysicalDeviceMeshShaderFeaturesEXT want_mesh{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
    if (Has(VK_EXT_MESH_SHADER_EXTENSION_NAME) && have_mesh.meshShader && have_mesh.taskShader) {
        enable.push_back(VK_EXT_MESH_SHADER_EXTENSION_NAME);
        want_mesh.meshShader = want_mesh.taskShader = VK_TRUE;
        *want_tail = &want_mesh;
        want_tail = &want_mesh.pNext;
        c.mesh = true;
        c.mesh_shared = meshes.maxMeshSharedMemorySize;
        c.mesh_payload = std::min(meshes.maxTaskPayloadSize, meshes.maxTaskPayloadAndSharedMemorySize);
        c.mesh_vertices = meshes.maxMeshOutputVertices;
        c.mesh_primitives = meshes.maxMeshOutputPrimitives;
        c.mesh_components = meshes.maxMeshOutputComponents;
        c.mesh_threads = std::min(meshes.maxMeshWorkGroupInvocations, meshes.maxTaskWorkGroupInvocations);
    }
    if (Has(VK_EXT_SHADER_VIEWPORT_INDEX_LAYER_EXTENSION_NAME) && have12.shaderOutputLayer && have12.shaderOutputViewportIndex && c.multi_viewport) {
        enable.push_back(VK_EXT_SHADER_VIEWPORT_INDEX_LAYER_EXTENSION_NAME);
        want12.shaderOutputLayer = want12.shaderOutputViewportIndex = VK_TRUE;
        c.vertex_layer = true;
    }
    if (c.sample_location_counts) {
        enable.push_back(VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME);
        c.sample_locations = true;
    }
    // what the device was doing when it was lost, for the report
    VkPhysicalDeviceFaultFeaturesEXT want_fault{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};
    const bool fault = Has(VK_EXT_DEVICE_FAULT_EXTENSION_NAME) && have_fault.deviceFault;
    if (fault) {
        enable.push_back(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
        want_fault.deviceFault = VK_TRUE;
        *want_tail = &want_fault;
        want_tail = &want_fault.pNext;
    }
    const bool checkpoints = Has(VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME);
    if (checkpoints) enable.push_back(VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME);
    if (opt.swapchain) {
        if (!Has(VK_KHR_SWAPCHAIN_EXTENSION_NAME)) { why = "the Vulkan device has no VK_KHR_swapchain"; return nullptr; }
        enable.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    }
    dci.enabledExtensionCount = static_cast<u32>(enable.size());
    dci.ppEnabledExtensionNames = enable.data();
    r = f.vkCreateDevice(d->phys_, &dci, nullptr, &d->device_);
    if (r != VK_SUCCESS) { why = std::string("vkCreateDevice: ") + ResultName(r); return nullptr; }
    if (const char* on = std::getenv("NEXUS_VK_BARE"); opt.bare || (on && on[0] == '1')) {
        c.indirect = false;
        c.smooth_lines = c.wide_lines = c.large_points = c.provoking_vertex_last = c.conservative_raster = c.depth_range_unrestricted = false;
        c.sample_locations = c.alpha_to_one = c.depth_bias_clamp = c.depth_bounds = c.vertex_formats = c.odd_formats = false;
        c.depth_clip_control = c.filter_minmax = c.custom_border_color = c.non_seamless_cube = c.mirror_clamp_to_edge = c.sampler_anisotropy = false;
    }
    if (!LoadDevice(f, d->device_, why)) return nullptr;
    f.vkGetDeviceQueue(d->device_, d->family_, 0, &d->queue_);
    if (fault) d->fault_info_ = reinterpret_cast<PFN_vkGetDeviceFaultInfoEXT>(f.vkGetDeviceProcAddr(d->device_, "vkGetDeviceFaultInfoEXT"));
    if (checkpoints) {
        d->set_checkpoint_ = reinterpret_cast<PFN_vkCmdSetCheckpointNV>(f.vkGetDeviceProcAddr(d->device_, "vkCmdSetCheckpointNV"));
        d->get_checkpoints_ = reinterpret_cast<PFN_vkGetQueueCheckpointDataNV>(f.vkGetDeviceProcAddr(d->device_, "vkGetQueueCheckpointDataNV"));
        if (!d->get_checkpoints_) d->set_checkpoint_ = nullptr;
        if (d->set_checkpoint_) d->marks_.resize(1u << 14);
    }
    if (c.host_import) {
        d->host_pointer_props_ = reinterpret_cast<PFN_vkGetMemoryHostPointerPropertiesEXT>(f.vkGetDeviceProcAddr(d->device_, "vkGetMemoryHostPointerPropertiesEXT"));
        if (!d->host_pointer_props_) c.host_import = false;
    }
    if (c.max_discard_rectangles) {
        d->discard_rectangles_ = reinterpret_cast<PFN_vkCmdSetDiscardRectangleEXT>(f.vkGetDeviceProcAddr(d->device_, "vkCmdSetDiscardRectangleEXT"));
        if (!d->discard_rectangles_) c.max_discard_rectangles = 0;
    }
    if (c.mesh) {
        d->draw_mesh_ = reinterpret_cast<PFN_vkCmdDrawMeshTasksEXT>(f.vkGetDeviceProcAddr(d->device_, "vkCmdDrawMeshTasksEXT"));
        if (!d->draw_mesh_) c.mesh = false;
    }
    if (c.transform_feedback) {
        auto get = [&](const char* n) { return f.vkGetDeviceProcAddr(d->device_, n); };
        d->feedback_.bind = reinterpret_cast<PFN_vkCmdBindTransformFeedbackBuffersEXT>(get("vkCmdBindTransformFeedbackBuffersEXT"));
        d->feedback_.begin = reinterpret_cast<PFN_vkCmdBeginTransformFeedbackEXT>(get("vkCmdBeginTransformFeedbackEXT"));
        d->feedback_.end = reinterpret_cast<PFN_vkCmdEndTransformFeedbackEXT>(get("vkCmdEndTransformFeedbackEXT"));
        if (!d->feedback_.bind || !d->feedback_.begin || !d->feedback_.end) c.transform_feedback = false;
    }
    f.vkGetPhysicalDeviceMemoryProperties(d->phys_, &d->memory_);
    {
        VkPhysicalDeviceProperties p{};
        f.vkGetPhysicalDeviceProperties(d->phys_, &p);
        u32 n = 0;
        f.vkGetPhysicalDeviceQueueFamilyProperties(d->phys_, &n, nullptr);
        std::vector<VkQueueFamilyProperties> q(n);
        f.vkGetPhysicalDeviceQueueFamilyProperties(d->phys_, &n, q.data());
        const u32 bits = d->family_ < n ? q[d->family_].timestampValidBits : 0;
        VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qi.queryCount = (2 + kTimed) * kSlots;
        if (bits && p.limits.timestampPeriod > 0 && f.vkCreateQueryPool(d->device_, &qi, nullptr, &d->times_) == VK_SUCCESS) {
            d->tick_ns_ = static_cast<double>(p.limits.timestampPeriod);
            d->time_mask_ = bits >= 64 ? ~u64{0} : (u64{1} << bits) - 1;
        } else {
            d->times_ = VK_NULL_HANDLE;
        }
    }
    d->images_.Init(&d->f_, d->device_);
    d->formats_.resize(VK_FORMAT_ASTC_12x12_SRGB_BLOCK + 1);
    for (size_t k = 0; k < d->formats_.size(); ++k) f.vkGetPhysicalDeviceFormatProperties(d->phys_, static_cast<VkFormat>(k), &d->formats_[k]);

    VkCommandPoolCreateInfo cp{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cp.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cp.queueFamilyIndex = d->family_;
    r = f.vkCreateCommandPool(d->device_, &cp, nullptr, &d->pool_);
    if (r != VK_SUCCESS) { why = std::string("vkCreateCommandPool: ") + ResultName(r); return nullptr; }
    VkCommandBufferAllocateInfo cba{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cba.commandPool = d->pool_;
    cba.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cba.commandBufferCount = 1;
    const VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    for (Slot& s : d->slots_) {
        r = f.vkAllocateCommandBuffers(d->device_, &cba, &s.cmd);
        if (r != VK_SUCCESS) { why = std::string("vkAllocateCommandBuffers: ") + ResultName(r); return nullptr; }
        r = f.vkCreateFence(d->device_, &fci, nullptr, &s.fence);
        if (r != VK_SUCCESS) { why = std::string("vkCreateFence: ") + ResultName(r); return nullptr; }
    }
    if (!d->UsePipelineCache({}, why)) return nullptr;
    const char* const own = std::getenv("NEXUS_VK_RECORDER"); // 0: without the thread; 1: with it, whatever the processor
    if (own ? *own != '0' : std::thread::hardware_concurrency() >= 6) {
        CommandExtensions x{d->set_checkpoint_, d->draw_mesh_, d->discard_rectangles_, d->feedback_.bind, d->feedback_.begin, d->feedback_.end};
        d->recorder_ = std::make_unique<Recorder>(d->f_, x, d->queue_, d->queue_lock_);
        d->set_checkpoint_ = x.set_checkpoint; d->draw_mesh_ = x.draw_mesh; d->discard_rectangles_ = x.discard_rectangles;
        d->feedback_ = {x.bind_feedback, x.begin_feedback, x.end_feedback};
    }
    if (d->caps_.texture_pool) { // (what is in it: gpu/vk/texture_pool.h)
        constexpr VkShaderStageFlags all = VK_SHADER_STAGE_ALL;
        const VkDescriptorSetLayoutBinding b[3] = {{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, shader::ir::kPoolSlots, all, nullptr}, {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, all, nullptr}, {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, all, nullptr}};
        const VkDescriptorBindingFlags flags[3] = {VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT, 0, 0};
        VkDescriptorSetLayoutBindingFlagsCreateInfo fi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
        fi.bindingCount = 3;
        fi.pBindingFlags = flags;
        VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.pNext = &fi;
        li.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
        li.bindingCount = 3;
        li.pBindings = b;
        if (f.vkCreateDescriptorSetLayout(d->device_, &li, nullptr, &d->texture_pool_layout_)) { d->texture_pool_layout_ = VK_NULL_HANDLE; d->caps_.texture_pool = false; }
    }
    return d;
}

const VkFormatProperties& Device::FormatProperties(VkFormat v) const {
    if (static_cast<size_t>(v) < formats_.size()) return formats_[static_cast<size_t>(v)];
    std::lock_guard<std::mutex> l(more_formats_lock_);
    const auto [it, fresh] = more_formats_.try_emplace(v);
    if (fresh) f_.vkGetPhysicalDeviceFormatProperties(phys_, v, &it->second);
    return it->second;
}

Device::~Device() {
    if (device_) {
        std::string why;
        Flush(why);
        recorder_.reset();
        f_.vkDeviceWaitIdle(device_);
        for (auto* list : {&chunks_.used, &chunks_.free}) for (Buffer& b : *list) DestroyBufferNow(b);
        for (auto& k : kept_) DestroyBufferNow(k->buffer);
        kept_.clear();
        EndLate(true);
        for (auto* list : {&set_pools_.used, &set_pools_.free}) for (VkDescriptorPool p : *list) f_.vkDestroyDescriptorPool(device_, p, nullptr);
        if (texture_pool_layout_) f_.vkDestroyDescriptorSetLayout(device_, texture_pool_layout_, nullptr);
        if (pipeline_cache_) f_.vkDestroyPipelineCache(device_, pipeline_cache_, nullptr);
        if (times_) f_.vkDestroyQueryPool(device_, times_, nullptr);
        for (Slot& s : slots_) if (s.fence) f_.vkDestroyFence(device_, s.fence, nullptr);
        if (pool_) f_.vkDestroyCommandPool(device_, pool_, nullptr);
        images_.Clear();
        f_.vkDestroyDevice(device_, nullptr);
    }
    if (instance_) f_.vkDestroyInstance(instance_, nullptr);
}

bool Device::UsePipelineCache(const std::vector<u8>& data, std::string& why) {
    VkPhysicalDeviceProperties p{};
    f_.vkGetPhysicalDeviceProperties(phys_, &p);
    u32 h[4] = {};
    if (!data.empty()) {
        if (data.size() < 32) { why = "too short"; return false; }
        std::memcpy(h, data.data(), sizeof h); // header length, version, vendor, device, then the driver's id
        if (h[0] != 32 || h[1] != VK_PIPELINE_CACHE_HEADER_VERSION_ONE || h[2] != p.vendorID || h[3] != p.deviceID || std::memcmp(data.data() + 16, p.pipelineCacheUUID, VK_UUID_SIZE) != 0) {
            why = "made by another device or driver version";
            return false;
        }
    }
    VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    ci.initialDataSize = data.size();
    ci.pInitialData = data.data();
    VkPipelineCache c = VK_NULL_HANDLE;
    if (VkResult r = f_.vkCreatePipelineCache(device_, &ci, nullptr, &c); r) { why = std::string("vkCreatePipelineCache failed: ") + ResultName(r); return false; }
    if (pipeline_cache_) f_.vkDestroyPipelineCache(device_, pipeline_cache_, nullptr);
    pipeline_cache_ = c;
    return true;
}
std::vector<u8> Device::PipelineCacheData() const {
    size_t n = 0;
    if (!pipeline_cache_ || f_.vkGetPipelineCacheData(device_, pipeline_cache_, &n, nullptr) != VK_SUCCESS) return {};
    std::vector<u8> d(n);
    if (f_.vkGetPipelineCacheData(device_, pipeline_cache_, &n, d.data()) != VK_SUCCESS) return {}; // (it grew meanwhile: next time)
    d.resize(n);
    return d;
}

u32 Device::MemoryType(u32 bits, VkMemoryPropertyFlags want) const {
    for (u32 i = 0; i < memory_.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (memory_.memoryTypes[i].propertyFlags & want) == want) return i;
    return ~0u;
}

bool Device::CreateBuffer(VkDeviceSize size, VkBufferUsageFlags usage, bool host, Buffer& out, std::string& why, bool read) {
    out = Buffer{};
    out.size = size;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = usage;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    NEXUS_VK_TRY(f_.vkCreateBuffer(device_, &bi, nullptr, &out.buffer), "vkCreateBuffer");
    VkMemoryRequirements req;
    f_.vkGetBufferMemoryRequirements(device_, out.buffer, &req);
    u32 type = host ? HostMemoryType(req.memoryTypeBits, read) : MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == ~0u && !host) type = MemoryType(req.memoryTypeBits, 0);
    if (type == ~0u) { why = "no memory type for a buffer"; return false; }
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    VkMemoryAllocateFlagsInfo flags{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
    flags.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    const bool bda = (usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) != 0;
    if (bda) ai.pNext = &flags;
    NEXUS_VK_TRY(f_.vkAllocateMemory(device_, &ai, nullptr, &out.memory), "vkAllocateMemory");
    NEXUS_VK_TRY(f_.vkBindBufferMemory(device_, out.buffer, out.memory, 0), "vkBindBufferMemory");
    if (host) {
        NEXUS_VK_TRY(f_.vkMapMemory(device_, out.memory, 0, VK_WHOLE_SIZE, 0, &out.map), "vkMapMemory");
        if (!(memory_.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) (out.counted = &MemoryUse::Of().device_buffers)->fetch_add(size);
    }
    if (bda) {
        VkBufferDeviceAddressInfo info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
        info.buffer = out.buffer;
        out.address = f_.vkGetBufferDeviceAddress(device_, &info);
        if (!host) ranges_[out.address] = {out.address, size, false, 0};
    }
    return true;
}

bool Device::ImportHost(void* host, VkDeviceSize size, Buffer& out, std::string& why) {
    out = Buffer{};
    if (!caps_.host_import || !host_pointer_props_) { why = "host memory import is not available"; return false; }
    const u64 a = caps_.host_import_align;
    if ((reinterpret_cast<uintptr_t>(host) % a) || (size % a) || !size) { why = "host memory to import is not aligned to minImportedHostPointerAlignment"; return false; }
    out.size = size;
    VkExternalMemoryBufferCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.pNext = &ext;
    bi.size = size;
    bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
               VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    NEXUS_VK_TRY(f_.vkCreateBuffer(device_, &bi, nullptr, &out.buffer), "vkCreateBuffer (imported)");
    VkMemoryRequirements req;
    f_.vkGetBufferMemoryRequirements(device_, out.buffer, &req);
    VkMemoryHostPointerPropertiesEXT hp{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (VkResult r = host_pointer_props_(device_, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, host, &hp); r) {
        why = std::string("vkGetMemoryHostPointerPropertiesEXT: ") + ResultName(r);
        DestroyBuffer(out);
        return false;
    }
    const u32 type = HostMemoryType(req.memoryTypeBits & hp.memoryTypeBits, true); // (the emulated processor works there)
    if (type == ~0u) { why = "no host-coherent memory type for imported host memory"; DestroyBuffer(out); return false; }
    VkImportMemoryHostPointerInfoEXT imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT};
    imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    imp.pHostPointer = host;
    VkMemoryAllocateFlagsInfo flags{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
    flags.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    flags.pNext = &imp;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.pNext = &flags;
    ai.allocationSize = size;
    ai.memoryTypeIndex = type;
    if (VkResult r = f_.vkAllocateMemory(device_, &ai, nullptr, &out.memory); r) {
        why = std::string("vkAllocateMemory (imported host memory): ") + ResultName(r);
        DestroyBuffer(out);
        return false;
    }
    if (VkResult r = f_.vkBindBufferMemory(device_, out.buffer, out.memory, 0); r) {
        why = std::string("vkBindBufferMemory (imported): ") + ResultName(r);
        DestroyBuffer(out);
        return false;
    }
    VkBufferDeviceAddressInfo info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    info.buffer = out.buffer;
    out.address = f_.vkGetBufferDeviceAddress(device_, &info);
    ranges_[out.address] = {out.address, size, true, 0};
    (out.counted = &MemoryUse::Of().taken_in)->fetch_add(size);
    return true;
}

bool Device::Kept(VkDeviceSize size, Buffer& out, std::string& why) {
    constexpr VkBufferUsageFlags kUsage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
    constexpr VkDeviceSize kAlign = 256;
    out = Buffer{};
    if (size > kKeptBlock / 4) {
        if (CreateBuffer(size, kUsage, true, out, why)) return true;
        DestroyBufferNow(out);
        return false;
    }
    size = (size + kAlign - 1) / kAlign * kAlign;
    const auto take = [&](KeptBlock& b) {
        VkDeviceSize at;
        if (!b.Take(size, kAlign, at)) return false;
        out = b.buffer;
        out.map = static_cast<u8*>(b.buffer.map) + at;
        out.offset = at;
        out.size = size;
        out.kept = true;
        return true;
    };
    for (auto& b : kept_) if (take(*b)) return true;
    auto b = std::make_unique<KeptBlock>();
    if (!CreateBuffer(kKeptBlock, kUsage, true, b->buffer, why)) { DestroyBufferNow(b->buffer); return false; }
    kept_.push_back(std::move(b));
    return take(*kept_.back());
}

bool Device::Transient(VkDeviceSize size, VkDeviceSize align, Buffer& out, std::string& why) {
    out = Buffer{};
    const VkBufferUsageFlags usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                                     VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                                     (caps_.buffer_device_address ? VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0);
    if (size > kChunk / 2) return CreateBuffer(size, usage, true, out, why); // its own
    VkDeviceSize at = chunks_.used.empty() ? kChunk : (chunk_used_ + align - 1) / align * align;
    if (at + size > kChunk) {
        Buffer b;
        if (!chunks_.free.empty()) { b = chunks_.free.back(); chunks_.free.pop_back(); }
        else if (!CreateBuffer(kChunk, usage, true, b, why)) { DestroyBufferNow(b); return false; }
        chunks_.used.push_back(b);
        at = 0;
    }
    out = chunks_.used.back();
    out.map = static_cast<u8*>(out.map) + at;
    out.offset = at;
    if (out.address) out.address += at;
    out.size = size;
    out.transient = true;
    chunk_used_ = at + size;
    return true;
}

bool Device::AllocateSet(VkDescriptorSetLayout layout, VkDescriptorSet& out, std::string& why) {
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &layout;
    constexpr u32 kSets = 512;
    for (int attempt = 0;; ++attempt) {
        if (!set_pools_.used.empty() && pool_sets_ < kSets) { // (counted here: a driver may let a pool grow for ever, llvmpipe does)
            ai.descriptorPool = set_pools_.used.back();
            const VkResult r = f_.vkAllocateDescriptorSets(device_, &ai, &out);
            if (r == VK_SUCCESS) { ++pool_sets_; return true; }
            if (attempt || (r != VK_ERROR_OUT_OF_POOL_MEMORY && r != VK_ERROR_FRAGMENTED_POOL)) { why = std::string("vkAllocateDescriptorSets failed: ") + ResultName(r); return false; }
        }
        VkDescriptorPool pool = VK_NULL_HANDLE;
        if (!set_pools_.free.empty()) {
            pool = set_pools_.free.back();
            set_pools_.free.pop_back();
            f_.vkResetDescriptorPool(device_, pool, 0);
        } else {
            const VkDescriptorPoolSize ps[4] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kSets * 8}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kSets * 8},
                                                {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kSets * 5}, {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, kSets * 2}};
            VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            pi.maxSets = kSets;
            pi.poolSizeCount = 4;
            pi.pPoolSizes = ps;
            NEXUS_VK_TRY(f_.vkCreateDescriptorPool(device_, &pi, nullptr, &pool), "vkCreateDescriptorPool");
        }
        set_pools_.used.push_back(pool);
        pool_sets_ = 0;
    }
}

void Device::BeginOperation() {
    chunks_.first = chunks_.used.empty() ? 0 : chunks_.used.size() - 1;
    set_pools_.first = set_pools_.used.empty() ? 0 : set_pools_.used.size() - 1;
}

void Device::BeginPass(const Pass& p) {
    VkRenderPassBeginInfo rb{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rb.renderPass = p.pass;
    rb.framebuffer = p.framebuffer;
    rb.renderArea = {{0, 0}, {p.width, p.height}};
    f_.vkCmdBeginRenderPass(cmd_, &rb, VK_SUBPASS_CONTENTS_INLINE);
    pass_ = p;
    in_pass_ = true;
    ++passes_;
}

void Device::EndPass() {
    if (in_pass_) { f_.vkCmdEndRenderPass(cmd_); From(cmd_, kPasses); }
    in_pass_ = false;
}

void Device::DestroyBuffer(Buffer& b, std::shared_ptr<const void> owner) {
    if (b.transient) { b = Buffer{}; return; } // the shared buffer stays
    if (busy() && (b.buffer || b.memory)) { // recorded work may use it
        Buffer held = b;
        deferred_.push_back([this, held, owner = std::move(owner)]() mutable { DestroyBufferNow(held, std::move(owner)); });
        b = Buffer{};
        return;
    }
    DestroyBufferNow(b, std::move(owner));
}

void Device::DestroyBufferNow(Buffer& b, std::shared_ptr<const void> owner) {
    if (b.kept) {
        const auto it = std::find_if(kept_.begin(), kept_.end(), [&](const auto& k) { return k->buffer.buffer == b.buffer; });
        if (it != kept_.end()) {
            (*it)->Give(b.offset, b.size);
            if ((*it)->empty() && std::count_if(kept_.begin(), kept_.end(), [](const auto& k) { return k->empty(); }) > 1) { // one empty block is enough
                DestroyBufferNow((*it)->buffer);
                kept_.erase(it);
            }
        }
        b = Buffer{};
        return;
    }
    if (b.address && !b.map && b.memory) { // (mapped ones are the renderer's own, and many)
        if (const auto it = ranges_.find(b.address); it != ranges_.end()) {
            it->second.gone = batches_;
            past_.push_back(it->second);
            if (past_.size() > 512) past_.pop_front();
            ranges_.erase(it);
        }
        late_bytes_ += b.size;
        late_.push_back({b, batches_, std::move(owner)});
        b = Buffer{};
        EndLate(false);
        return;
    }
    Release(b);
}
namespace { u64 NumberOf(VkBuffer b) { u64 n = 0; std::memcpy(&n, &b, sizeof b); return n; } }
VkBufferView Device::TexelView(VkBuffer buffer, VkFormat format, VkDeviceSize offset, VkDeviceSize range, std::string& why) {
    auto& of = texel_views_[NumberOf(buffer)];
    if (of.size() > 8192) { // (a shared buffer, at ever other places)
        Defer([this, old = std::move(of)] { for (const auto& [k, v] : old) f_.vkDestroyBufferView(device_, v, nullptr); });
        of = {};
    }
    const ViewKey key{offset, range, static_cast<u32>(format)};
    if (const auto it = of.find(key); it != of.end()) return it->second;
    VkBufferViewCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO};
    bi.buffer = buffer;
    bi.format = format;
    bi.offset = offset;
    bi.range = range;
    VkBufferView v = VK_NULL_HANDLE;
    if (const VkResult r = f_.vkCreateBufferView(device_, &bi, nullptr, &v); r) { why = std::string("vkCreateBufferView failed: ") + ResultName(r); return VK_NULL_HANDLE; }
    of.emplace(key, v);
    return v;
}
void Device::ForgetViews(VkBuffer b) { // (nothing uses it any more)
    const auto it = texel_views_.find(NumberOf(b));
    if (it == texel_views_.end()) return;
    for (const auto& [k, v] : it->second) f_.vkDestroyBufferView(device_, v, nullptr);
    texel_views_.erase(it);
}

void Device::Release(Buffer& b) {
    if (b.map) f_.vkUnmapMemory(device_, b.memory);
    if (b.buffer) { ForgetViews(b.buffer); f_.vkDestroyBuffer(device_, b.buffer, nullptr); }
    if (b.memory) f_.vkFreeMemory(device_, b.memory, nullptr);
    if (b.counted) b.counted->fetch_sub(b.size);
    b = Buffer{};
}

void Device::EndLate(bool all) {
    constexpr VkDeviceSize kMost = u64{512} << 20;
    while (!late_.empty() && (all || late_bytes_ > kMost || completed() >= late_.front().batch + keep_more)) {
        late_bytes_ -= late_.front().b.size;
        Release(late_.front().b);
        late_.pop_front();
    }
}
std::string Device::WhoseIs(VkDeviceAddress at) const {
    char b[240];
    std::string s;
    const auto tell = [&](const Range& r, const char* where) {
        std::snprintf(b, sizeof b, "; %s %s of %llu bytes at 0x%llx", where, r.host ? "guest memory taken in" : "a buffer of the card", static_cast<unsigned long long>(r.size), static_cast<unsigned long long>(r.at));
        s += b;
        if (r.gone) { std::snprintf(b, sizeof b, ", which went %llu batches ago", static_cast<unsigned long long>(batches_ - r.gone)); s += b; }
    };
    if (auto it = ranges_.upper_bound(at); it != ranges_.begin()) {
        const Range& r = std::prev(it)->second;
        if (at < r.at + r.size) tell(r, "inside");
        else if (at - (r.at + r.size) < (u64{64} << 20)) { std::snprintf(b, sizeof b, "%llu bytes behind", static_cast<unsigned long long>(at - (r.at + r.size))); const std::string w = b; tell(r, w.c_str()); }
    }
    int told = 0;
    for (auto it = past_.rbegin(); it != past_.rend() && told < 3; ++it) if (at + 0x1000 > it->at && at < it->at + it->size + 0x10000) tell(*it, at < it->at + it->size ? "inside" : "just behind"), ++told;
    if (s.empty()) s = "; no buffer of the renderer is or was there lately (an image, or the driver's)";
    return s;
}

// Loading takes many shared buffers at once; those that none of the last batches needed go back.
void Device::TrimChunks() {
    idle_chunks_ = std::min(idle_chunks_, chunks_.free.size());
    if (++idle_batches_ < 256) return;
    for (size_t n = idle_chunks_ > 2 ? idle_chunks_ - 2 : 0; n; --n) {
        DestroyBufferNow(chunks_.free.front()); // (free: no work uses them)
        chunks_.free.erase(chunks_.free.begin());
    }
    idle_chunks_ = SIZE_MAX;
    idle_batches_ = 0;
}

void Device::Defer(std::function<void()> f) {
    if (busy()) deferred_.push_back(std::move(f)); // (with the next batch, when those on their way are the last ones: Flush runs it too)
    else f();
}

void Device::Serialise() {
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    f_.vkCmdPipelineBarrier(cmd_, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

void Device::Time(VkCommandBuffer cmd, Timed what) {
    std::vector<Timed>& timed = slots_[slot_].timed;
    if (!times_ || cmd != cmd_ || timed.size() >= kTimed || (!timed.empty() && timed.back() == what)) return;
    if (timed.size() + 1 == kTimed) what = {2, reinterpret_cast<u64>(kFull)}; // (told as what it is, and not as the last one's)
    timed.push_back(what);
    f_.vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, times_, (2 + kTimed) * slot_ + 1 + static_cast<u32>(timed.size()));
}

std::string Device::BusyMostFor() const {
    std::vector<std::pair<Timed, TimeOf>> all;
    std::lock_guard<std::mutex> g(times_lock_);
    all.assign(times_of_.begin(), times_of_.end());
    std::sort(all.begin(), all.end(), [](const auto& a, const auto& b) { return a.second.ns > b.second.ns; });
    std::string out;
    for (size_t k = 0; k < all.size() && k < 40; ++k) {
        char b[240];
        const auto& [what, t] = all[k];
        if (what.first < 2) std::snprintf(b, sizeof b, "\n    %.0f ms, %llu times: %s program 0x%llx", static_cast<double>(t.ns) / 1e6, static_cast<unsigned long long>(t.times), what.first ? "launches of" : "draws with pixel", static_cast<unsigned long long>(what.second));
        else std::snprintf(b, sizeof b, "\n    %.0f ms, %llu times: %s", static_cast<double>(t.ns) / 1e6, static_cast<unsigned long long>(t.times), reinterpret_cast<const char*>(what.second));
        out += b;
        if (const auto it = what.first < 2 ? about_.find(what.second) : about_.end(); it != about_.end()) out += " (" + it->second + ")";
    }
    return out;
}

void Device::Mark(VkCommandBuffer cmd, const DeviceMark& m) {
    Time(cmd, {static_cast<u8>(m.compute), m.compute ? m.program[0] : m.program[1] ? m.program[1] : m.program[0]});
    if (!set_checkpoint_) return;
    marks_[++mark_ % marks_.size()] = m;
    set_checkpoint_(cmd, reinterpret_cast<const void*>(static_cast<uintptr_t>(mark_)));
}

std::string Device::Fault(VkResult r) {
    if (r != VK_ERROR_DEVICE_LOST || !fault_.empty()) return fault_;
    std::string& out = fault_;
    out = " (guest memory " + std::string(caps_.host_import ? "in place" : "copied") + ")";
    char b[320];
    if (fault_info_) {
        VkDeviceFaultCountsEXT n{VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
        if (fault_info_(device_, &n, nullptr) == VK_SUCCESS) {
            std::vector<VkDeviceFaultAddressInfoEXT> addresses(n.addressInfoCount);
            std::vector<VkDeviceFaultVendorInfoEXT> vendor(n.vendorInfoCount);
            n.vendorBinarySize = 0;
            VkDeviceFaultInfoEXT info{VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT};
            info.pAddressInfos = addresses.data();
            info.pVendorInfos = vendor.data();
            const VkResult got = fault_info_(device_, &n, &info);
            if (got == VK_SUCCESS || got == VK_INCOMPLETE) {
                info.description[VK_MAX_DESCRIPTION_SIZE - 1] = 0;
                out += std::string("; the driver says: ") + info.description;
                static const char* kKind[] = {"none", "read of", "write of", "run of", "instruction pointer (unknown)", "instruction pointer (invalid)", "instruction pointer (fault)"};
                for (u32 k = 0; k < n.addressInfoCount && k < 8; ++k) {
                    std::snprintf(b, sizeof b, "; %s 0x%llx (to 0x%llx more)", addresses[k].addressType < 7 ? kKind[addresses[k].addressType] : "address",
                                  static_cast<unsigned long long>(addresses[k].reportedAddress), static_cast<unsigned long long>(addresses[k].addressPrecision));
                    out += b + (addresses[k].addressType >= 1 && addresses[k].addressType <= 2 ? WhoseIs(addresses[k].reportedAddress) : std::string());
                }
                for (u32 k = 0; k < n.vendorInfoCount && k < 8; ++k) {
                    vendor[k].description[VK_MAX_DESCRIPTION_SIZE - 1] = 0;
                    std::snprintf(b, sizeof b, "; %s (0x%llx, 0x%llx)", vendor[k].description, static_cast<unsigned long long>(vendor[k].vendorFaultCode), static_cast<unsigned long long>(vendor[k].vendorFaultData));
                    out += b;
                }
            }
        }
    }
    if (get_checkpoints_) {
        u32 n = 0;
        get_checkpoints_(queue_, &n, nullptr);
        std::vector<VkCheckpointDataNV> data(n, VkCheckpointDataNV{VK_STRUCTURE_TYPE_CHECKPOINT_DATA_NV});
        get_checkpoints_(queue_, &n, data.data());
        u64 ended = 0;
        for (const VkCheckpointDataNV& d : data)
            if (d.stage & VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT) ended = std::max<u64>(ended, reinterpret_cast<uintptr_t>(d.pCheckpointMarker));
        for (u32 k = 0; k < n && k < 8; ++k) {
            const u64 at = reinterpret_cast<uintptr_t>(data[k].pCheckpointMarker);
            if (!at || at > mark_ || mark_ - at >= marks_.size()) continue;
            const DeviceMark& m = marks_[at % marks_.size()];
            std::snprintf(b, sizeof b, "; %s %s, %llu before the last recorded: programs 0x%llx 0x%llx, %u x %u x %u",
                          data[k].stage & VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT ? "begun" : data[k].stage & VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT ? "ended" : "at",
                          m.compute ? "compute" : "draw", static_cast<unsigned long long>(mark_ - at), static_cast<unsigned long long>(m.program[0]),
                          static_cast<unsigned long long>(m.program[1]), m.count[0], m.count[1], m.count[2]);
            out += b;
        }
        // all before that mark is done, so the draw or launch right after it is the oldest one still at work
        if (ended && ended <= mark_ && mark_ - ended < marks_.size() && on_suspect) on_suspect(marks_[ended % marks_.size()].key, out);
    }
    return out;
}

bool Device::Retire(bool wait, std::string& why) {
    Slot& s = slots_[(slot_ + kSlots - flying_) % kSlots];
    if (recorder_ && !recorder_->Submitted(s.number)) { // (the fence is the recorder's until then)
        if (!wait) return false;
        recorder_->WaitFor(s.number);
    }
    VkResult r = recorder_ ? recorder_->failed() : VK_SUCCESS; // (then nothing signals it)
    if (r == VK_SUCCESS) r = f_.vkGetFenceStatus(device_, s.fence);
    if (r == VK_NOT_READY) {
        if (!wait) return false;
        const auto from = std::chrono::steady_clock::now();
        r = f_.vkWaitForFences(device_, 1, &s.fence, VK_TRUE, UINT64_MAX);
        ++waits_;
        const u64 waited = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - from).count());
        wait_ns_ += waited;
        Work::Did(Work::CardWaits, waited);
    }
    --flying_;
    s.number = 0;
    u64 t[2];
    if (times_ && r == VK_SUCCESS && f_.vkGetQueryPoolResults(device_, times_, (2 + kTimed) * static_cast<u32>(&s - slots_), 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
        const u64 begin = std::max(t[0] & time_mask_, last_end_), end = t[1] & time_mask_; // (one may begin while the one before ends)
        if (end > begin && static_cast<double>(end - begin) * tick_ns_ < 10e9) busy_ns_ += static_cast<u64>(static_cast<double>(end - begin) * tick_ns_);
        std::vector<u64> at(s.timed.size());
        if (!at.empty() && f_.vkGetQueryPoolResults(device_, times_, (2 + kTimed) * static_cast<u32>(&s - slots_) + 2, static_cast<u32>(at.size()), at.size() * 8, at.data(), 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            std::lock_guard<std::mutex> g(times_lock_);
            u64 from = begin;
            for (size_t k = 0; k <= at.size(); ++k) { // what one began goes on to the next
                const u64 to = k < at.size() ? at[k] & time_mask_ : end;
                if (to <= from) continue;
                TimeOf& t = times_of_[k ? s.timed[k - 1] : Timed{2, reinterpret_cast<u64>(kOther)}];
                ++t.times;
                t.ns += static_cast<u64>(static_cast<double>(to - from) * tick_ns_);
                from = to;
            }
        }
        last_end_ = end;
    }
    s.timed.clear();
    if (r == VK_SUCCESS) r = f_.vkResetFences(device_, 1, &s.fence);
    if (r == VK_SUCCESS && !recorder_) r = f_.vkResetCommandBuffer(s.cmd, 0); // (the recorder's thread alone uses the pool)
    if (r != VK_SUCCESS && lost_.empty()) lost_ = std::string("waiting for the device: ") + ResultName(r) + Fault(r);
    chunks_.free.insert(chunks_.free.end(), s.chunks.begin(), s.chunks.end());
    set_pools_.free.insert(set_pools_.free.end(), s.pools.begin(), s.pools.end());
    s.chunks.clear();
    s.pools.clear();
    // deferred work runs even after a failure: the device is idle or lost either way
    std::vector<std::function<void()>> run;
    run.swap(s.deferred);
    for (auto& f : run) f();
    TrimChunks();
    EndLate(false);
    if (lost_.empty()) return true;
    why = lost_;
    return false;
}

bool Device::Kick(std::string& why, const Semaphores& sem) {
    if (!open_) return results_ ? Flush(why) : true;
    EndPass();
    open_ = false;
    recorded_ = 0;
    Slot& s = slots_[slot_];
    Recycle(chunks_, s.chunks);
    Recycle(set_pools_, s.pools);
    s.deferred.swap(deferred_);
    s.number = ++batches_;
    slot_ = (slot_ + 1) % kSlots;
    ++flying_;
    if (times_) f_.vkCmdWriteTimestamp(cmd_, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, times_, (2 + kTimed) * static_cast<u32>(&s - slots_) + 1);
    VkResult r = VK_SUCCESS;
    if (recorder_) { // (an error is found when its end is waited for)
        recorder_->Submit({s.fence, sem.wait, sem.stage, sem.signal}, s.number);
    } else if (r = f_.vkEndCommandBuffer(s.cmd); r == VK_SUCCESS) {
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &s.cmd;
        if (sem.wait) { si.waitSemaphoreCount = 1; si.pWaitSemaphores = &sem.wait; si.pWaitDstStageMask = &sem.stage; }
        if (sem.signal) { si.signalSemaphoreCount = 1; si.pSignalSemaphores = &sem.signal; }
        std::lock_guard<std::mutex> g(queue_lock_);
        r = f_.vkQueueSubmit(queue_, 1, &si, s.fence);
    }
    if (r != VK_SUCCESS) { // nothing will ever signal its fence
        why = std::string("vkQueueSubmit failed: ") + ResultName(r) + Fault(r);
        std::string ignored;
        while (flying_ > 1) Retire(true, ignored);
        flying_ = 0;
        s.number = 0;
        chunks_.free.insert(chunks_.free.end(), s.chunks.begin(), s.chunks.end());
        set_pools_.free.insert(set_pools_.free.end(), s.pools.begin(), s.pools.end());
        s.chunks.clear();
        s.pools.clear();
        std::vector<std::function<void()>> run;
        run.swap(s.deferred);
        for (auto& f : run) f();
        results_ = false;
        return false;
    }
    if (results_) return Flush(why);
    while (flying_ && Retire(false, why)) {} // what has completed meanwhile
    if (!lost_.empty()) { why = lost_; return false; }
    while (flying_ > kMostFlying) if (!Retire(true, why)) return false;
    return true;
}

bool Device::Flush(std::string& why) {
    results_ = false;
    bool ok = Kick(why);
    while (flying_) if (!Retire(true, why)) ok = false;
    std::vector<std::function<void()>> run; // (put off since the last batch, for those that were on their way)
    run.swap(deferred_);
    for (auto& f : run) f();
    return ok;
}

bool Device::Poll(u64 ns, std::string& why) {
    if (flying_ && ns && recorder_) recorder_->WaitFor(slots_[(slot_ + kSlots - flying_) % kSlots].number);
    if (flying_ && ns) f_.vkWaitForFences(device_, 1, &slots_[(slot_ + kSlots - flying_) % kSlots].fence, VK_TRUE, ns);
    while (flying_ && Retire(false, why)) {}
    return lost_.empty();
}

bool Device::WaitFor(u64 batch, std::string& why) {
    while (flying_ && slots_[(slot_ + kSlots - flying_) % kSlots].number <= batch) if (!Retire(true, why)) return false;
    return true;
}

bool Device::BeginOneTime(std::string& why) {
    cmd_ = recorder_ ? recorder_->cmd() : slots_[slot_].cmd; // (free: at most kMostFlying are on their way)
    if (recorder_) recorder_->Begin(slots_[slot_].cmd);
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (!recorder_) NEXUS_VK_TRY(f_.vkBeginCommandBuffer(cmd_, &begin), "vkBeginCommandBuffer");
    if (times_) {
        f_.vkCmdResetQueryPool(cmd_, times_, (2 + kTimed) * slot_, 2 + kTimed);
        f_.vkCmdWriteTimestamp(cmd_, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, times_, (2 + kTimed) * slot_);
    }
    slots_[slot_].timed.clear();
    if (flying_) Serialise(); // after those before it
    return true;
}

Device::VideoMemory Device::GetVideoMemory() const {
    VideoMemory v;
    for (u32 h = 0; h < memory_.memoryHeapCount; ++h) if (memory_.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) v.size += memory_.memoryHeaps[h].size;
    if (!budget_known_) return v;
    const auto get = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties2>(f_.vkGetInstanceProcAddr(instance_, "vkGetPhysicalDeviceMemoryProperties2"));
    if (!get) return v;
    VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
    VkPhysicalDeviceMemoryProperties2 m{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2};
    m.pNext = &budget;
    get(phys_, &m);
    for (u32 h = 0; h < memory_.memoryHeapCount; ++h)
        if (memory_.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) { v.used += budget.heapUsage[h]; v.budget += budget.heapBudget[h]; }
    return v;
}

VkDeviceSize Device::ImageBudget() const {
    constexpr VkDeviceSize kMiB = 1u << 20, kLeast = 512 * kMiB;
    // memory that the processor uses too: no more than was always taken
    if (caps_.type != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) return 1792 * kMiB;
    const VideoMemory v = GetVideoMemory();
    if (!v.budget) return std::clamp<VkDeviceSize>(v.size / 2, kLeast, 6144 * kMiB);
    // a tenth stays free, for what is not images and for other programs
    const VkDeviceSize mine = std::min<VkDeviceSize>(images_.reserved(), v.used), others = v.used - mine, most = v.budget / 10 * 9;
    return std::clamp<VkDeviceSize>(most > others ? most - others : 0, kLeast, 6144 * kMiB);
}

VkResult Device::BindImage(VkImage image, ImageMemory& out) {
    VkMemoryRequirements req;
    f_.vkGetImageMemoryRequirements(device_, image, &req);
    VkResult r = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    if (const u32 type = MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT); type != ~0u) r = images_.Allocate(req.size, req.alignment, type, out);
    for (u32 k = 0; r != VK_SUCCESS && k < memory_.memoryTypeCount; ++k)
        if (req.memoryTypeBits >> k & 1 && !(memory_.memoryTypes[k].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) r = images_.Allocate(req.size, req.alignment, k, out);
    if (r == VK_SUCCESS) r = f_.vkBindImageMemory(device_, image, out.memory, out.offset);
    if (r != VK_SUCCESS) images_.Free(out);
    return r;
}

} // namespace nexus::gpu::vk
