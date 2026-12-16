// SPDX-License-Identifier: GPL-3.0-or-later
// Run-time loading of the Vulkan loader library. Original NEXUS code.
#include "gpu/vk/vk.h"

#if defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace nexus::gpu::vk {

namespace {
void* OpenLibrary() {
#if defined(_WIN32)
    return reinterpret_cast<void*>(LoadLibraryA("vulkan-1.dll"));
#else
    static const char* const names[] = {
#if defined(__APPLE__)
        "libvulkan.1.dylib", "libMoltenVK.dylib",
#else
        "libvulkan.so.1", "libvulkan.so",
#endif
    };
    for (const char* n : names)
        if (void* h = dlopen(n, RTLD_NOW | RTLD_LOCAL)) return h;
    return nullptr;
#endif
}
void* Symbol(void* lib, const char* name) {
#if defined(_WIN32)
    return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(lib), name));
#else
    return dlsym(lib, name);
#endif
}
} // namespace

bool LoadVulkan(Functions& f, std::string& why) {
    static void* lib = OpenLibrary(); // kept open for the process
    if (!lib) { why = "no Vulkan loader found on this system"; return false; }
    f.vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(Symbol(lib, "vkGetInstanceProcAddr"));
    if (!f.vkGetInstanceProcAddr) { why = "the Vulkan loader has no vkGetInstanceProcAddr"; return false; }
#define NEXUS_VK_LOAD(fn) f.fn = reinterpret_cast<PFN_##fn>(f.vkGetInstanceProcAddr(VK_NULL_HANDLE, #fn));
    NEXUS_VK_GLOBAL(NEXUS_VK_LOAD)
#undef NEXUS_VK_LOAD
    if (!f.vkCreateInstance) { why = "the Vulkan loader has no vkCreateInstance"; return false; }
    return true; // vkEnumerateInstanceVersion is absent on Vulkan 1.0 loaders: callers check
}

bool LoadInstance(Functions& f, VkInstance instance, std::string& why) {
#define NEXUS_VK_LOAD(fn) \
    f.fn = reinterpret_cast<PFN_##fn>(f.vkGetInstanceProcAddr(instance, #fn)); \
    if (!f.fn) { why = "Vulkan instance function " #fn " is missing"; return false; }
    NEXUS_VK_INSTANCE(NEXUS_VK_LOAD)
#undef NEXUS_VK_LOAD
    return true;
}

bool LoadDevice(Functions& f, VkDevice device, std::string& why) {
#define NEXUS_VK_LOAD(fn) \
    f.fn = reinterpret_cast<PFN_##fn>(f.vkGetDeviceProcAddr(device, #fn)); \
    if (!f.fn) { why = "Vulkan device function " #fn " is missing"; return false; }
    NEXUS_VK_DEVICE(NEXUS_VK_LOAD)
#undef NEXUS_VK_LOAD
    return true;
}

const char* ResultName(VkResult r) {
    switch (r) {
    case VK_SUCCESS: return "VK_SUCCESS";
    case VK_NOT_READY: return "VK_NOT_READY";
    case VK_TIMEOUT: return "VK_TIMEOUT";
    case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
    case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
    case VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
    case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
    case VK_ERROR_EXTENSION_NOT_PRESENT: return "VK_ERROR_EXTENSION_NOT_PRESENT";
    case VK_ERROR_FEATURE_NOT_PRESENT: return "VK_ERROR_FEATURE_NOT_PRESENT";
    case VK_ERROR_INCOMPATIBLE_DRIVER: return "VK_ERROR_INCOMPATIBLE_DRIVER";
    case VK_ERROR_FORMAT_NOT_SUPPORTED: return "VK_ERROR_FORMAT_NOT_SUPPORTED";
    default: return "VkResult error";
    }
}

} // namespace nexus::gpu::vk
