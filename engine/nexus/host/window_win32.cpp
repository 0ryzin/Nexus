// SPDX-License-Identifier: GPL-3.0-or-later
// host::Window on Win32. Original NEXUS code, written against the Win32 API and the Vulkan
// specification's VK_KHR_win32_surface.
#include "host/window.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan_win32.h>

namespace nexus::host {
namespace {

const wchar_t kClass[] = L"NexusEngineWindow";

class Win32Window final : public Window {
public:
    ~Win32Window() override {
        if (hwnd_) DestroyWindow(hwnd_);
    }
    bool Open(const std::string& title, u32 w, u32 h, std::string& why) {
        instance_ = GetModuleHandleW(nullptr);
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof wc;
        wc.lpfnWndProc = Proc;
        wc.hInstance = instance_;
        wc.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
        wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        wc.lpszClassName = kClass;
        RegisterClassExW(&wc); // fails harmlessly when already registered
        RECT r{0, 0, static_cast<LONG>(w), static_cast<LONG>(h)};
        AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
        std::wstring wtitle(title.begin(), title.end());
        hwnd_ = CreateWindowExW(0, kClass, wtitle.c_str(), WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top,
                                nullptr, nullptr, instance_, this);
        if (!hwnd_) { why = "CreateWindowExW failed"; return false; }
        SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        ShowWindow(hwnd_, SW_SHOW);
        return true;
    }
    bool Poll() override {
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
        return !closed_;
    }
    void Size(u32& w, u32& h) const override {
        RECT r{};
        GetClientRect(hwnd_, &r);
        w = static_cast<u32>(r.right - r.left);
        h = static_cast<u32>(r.bottom - r.top);
    }
    VkResult CreateSurface(VkInstance instance, PFN_vkGetInstanceProcAddr gipa, VkSurfaceKHR* out) override {
        auto create = reinterpret_cast<PFN_vkCreateWin32SurfaceKHR>(gipa(instance, "vkCreateWin32SurfaceKHR"));
        if (!create) return VK_ERROR_EXTENSION_NOT_PRESENT;
        VkWin32SurfaceCreateInfoKHR ci{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
        ci.hinstance = instance_;
        ci.hwnd = hwnd_;
        return create(instance, &ci, nullptr, out);
    }

private:
    static LRESULT CALLBACK Proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<Win32Window*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_CLOSE && self) {
            self->closed_ = true;
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    HINSTANCE instance_ = nullptr;
    HWND hwnd_ = nullptr;
    bool closed_ = false;
};

} // namespace

std::unique_ptr<Window> Window::Create(const std::string& title, u32 width, u32 height, std::string& why) {
    auto w = std::make_unique<Win32Window>();
    if (!w->Open(title, width, height, why)) return nullptr;
    return w;
}

std::vector<const char*> Window::VulkanExtensions() { return {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME}; }

} // namespace nexus::host
