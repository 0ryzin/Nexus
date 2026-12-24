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

std::wstring Wide(const std::string& s) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L' ');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

class Win32Window final : public Window {
public:
    ~Win32Window() override {
        CaptureMouse(false);
        if (hwnd_) DestroyWindow(hwnd_);
    }
    bool Open(const WindowOptions& o, std::string& why) {
        instance_ = GetModuleHandleW(nullptr);
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof wc;
        wc.lpfnWndProc = Proc;
        wc.hInstance = instance_;
        wc.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
        wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        wc.lpszClassName = kClass;
        RegisterClassExW(&wc); // fails harmlessly when already registered
        parent_ = reinterpret_cast<HWND>(o.parent);
        if (parent_ && !IsWindow(parent_)) { why = "the NEXUS window does not exist"; return false; }
        RECT r{0, 0, static_cast<LONG>(o.width), static_cast<LONG>(o.height)};
        if (parent_) GetClientRect(parent_, &r); else AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
        const DWORD style = parent_ ? WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN : WS_OVERLAPPEDWINDOW;
        hwnd_ = CreateWindowExW(0, kClass, Wide(o.title).c_str(), style, parent_ ? 0 : CW_USEDEFAULT, parent_ ? 0 : CW_USEDEFAULT, r.right - r.left, r.bottom - r.top,
                                parent_, nullptr, instance_, this);
        if (!hwnd_) { why = "CreateWindowExW failed (" + std::to_string(GetLastError()) + ")"; return false; }
        embedded_ = parent_ != nullptr;
        SetWindowLongPtrW(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        const RAWINPUTDEVICE mouse{0x01, 0x02, 0, hwnd_}; // the mouse's own movement, for the captured cursor
        RegisterRawInputDevices(&mouse, 1, sizeof mouse);
        if (!o.hidden) Show(true);
        return true;
    }
    void Show(bool on) override {
        shown_ = on;
        if (on) {
            ShowWindow(hwnd_, SW_SHOW);
            SetWindowPos(hwnd_, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
            if (!parent_) SetForegroundWindow(hwnd_);
            SetFocus(hwnd_);
        } else {
            CaptureMouse(false);
            ShowWindow(hwnd_, SW_HIDE);
            if (parent_ && focused()) SetFocus(parent_);
        }
    }
    void SetFullscreen(bool on) override { // without a frame, over the whole monitor
        if (parent_ || on == fullscreen_) return;
        fullscreen_ = on;
        if (on) {
            GetWindowPlacement(hwnd_, &before_);
            MONITORINFO mi{sizeof mi};
            GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &mi);
            SetWindowLongPtrW(hwnd_, GWL_STYLE, WS_POPUP | (IsWindowVisible(hwnd_) ? WS_VISIBLE : 0));
            SetWindowPos(hwnd_, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED);
        } else {
            SetWindowLongPtrW(hwnd_, GWL_STYLE, WS_OVERLAPPEDWINDOW | (IsWindowVisible(hwnd_) ? WS_VISIBLE : 0));
            SetWindowPlacement(hwnd_, &before_);
            SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
        }
    }
    void CaptureMouse(bool on) override {
        if (on == captured_) return;
        captured_ = on;
        if (on) {
            Confine();
            SetCursor(nullptr);
        } else {
            ClipCursor(nullptr);
            SetCursor(LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW)));
        }
    }
    bool Poll() override {
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
        if (closed_) return false;
        if (parent_ && !IsIconic(parent_)) { // the size of the NEXUS window's inside
            RECT want{}, have{};
            GetClientRect(parent_, &want);
            GetClientRect(hwnd_, &have);
            if (want.right > 0 && want.bottom > 0 && (want.right != have.right || want.bottom != have.bottom))
                SetWindowPos(hwnd_, nullptr, 0, 0, want.right, want.bottom, SWP_NOZORDER | SWP_NOACTIVATE);
        }
        // The NEXUS window gives the keyboard to its own page whenever it comes to the front (app_windows.go, WM_ACTIVATE): while the
        // game shows, the game takes it, and with it the mouse. (Not while a button is held somewhere.)
        if (parent_ && shown_ && ++polls_ % 8 == 0 && GetFocus() != hwnd_) {
            const HWND front = GetAncestor(hwnd_, GA_ROOT);
            GUITHREADINFO gi{};
            gi.cbSize = sizeof gi;
            if (front && GetForegroundWindow() == front && !IsIconic(front) && (!GetGUIThreadInfo(GetWindowThreadProcessId(front, nullptr), &gi) || !gi.hwndCapture)) SetFocus(hwnd_);
        }
        if (captured_) Confine();
        return true;
    }
    void Size(u32& w, u32& h) const override {
        RECT r{};
        GetClientRect(hwnd_, &r);
        w = static_cast<u32>(r.right - r.left);
        h = static_cast<u32>(r.bottom - r.top);
    }
    uintptr_t Native() const override { return reinterpret_cast<uintptr_t>(hwnd_); }
    VkResult CreateSurface(VkInstance instance, PFN_vkGetInstanceProcAddr gipa, VkSurfaceKHR* out) override {
        auto create = reinterpret_cast<PFN_vkCreateWin32SurfaceKHR>(gipa(instance, "vkCreateWin32SurfaceKHR"));
        if (!create) return VK_ERROR_EXTENSION_NOT_PRESENT;
        VkWin32SurfaceCreateInfoKHR ci{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
        ci.hinstance = instance_;
        ci.hwnd = hwnd_;
        return create(instance, &ci, nullptr, out);
    }

private:
    void Confine() { // the hidden cursor stays inside
        RECT r{};
        GetClientRect(hwnd_, &r);
        MapWindowPoints(hwnd_, nullptr, reinterpret_cast<POINT*>(&r), 2);
        ClipCursor(&r);
    }
    void Pressed(u32 bit, bool down, LPARAM lp) {
        Cursor(static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp)));
        Button(bit, down);
        if (down) { if (GetFocus() != hwnd_) SetFocus(hwnd_); SetCapture(hwnd_); } // (a drag out of the window goes on)
        else if (GetCapture() == hwnd_) ReleaseCapture();
    }
    static LRESULT CALLBACK Proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<Win32Window*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!self) return DefWindowProcW(hwnd, msg, wp, lp);
        switch (msg) {
        case WM_CLOSE: self->closed_ = true; return 0;
        case WM_DESTROY: self->closed_ = true; self->hwnd_ = nullptr; return 0; // (with the NEXUS window)
        case WM_ERASEBKGND: return 1; // the game's picture covers it
        case WM_SYSCOMMAND: if ((wp & 0xFFF0) == SC_KEYMENU) return 0; break; // Alt alone opens no menu
        case WM_KEYDOWN: case WM_KEYUP: case WM_SYSKEYDOWN: case WM_SYSKEYUP: {
            if (msg == WM_SYSKEYDOWN && wp == VK_F4) break; // Alt+F4 closes
            // the key's place on the keyboard: scan code set 1, the added keys translated to evdev's numbers
            u32 code = static_cast<u32>(lp >> 16) & 0xFF;
            if (wp == VK_PAUSE) code = 119;
            else if (wp == VK_NUMLOCK) code = 69;
            else if (lp & (1 << 24)) {
                switch (code) {
                case 0x1C: code = 96; break;  case 0x1D: code = 97; break;  case 0x35: code = 98; break;  case 0x37: code = 99; break;
                case 0x38: code = 100; break; case 0x47: code = 102; break; case 0x48: code = 103; break; case 0x49: code = 104; break;
                case 0x4B: code = 105; break; case 0x4D: code = 106; break; case 0x4F: code = 107; break; case 0x50: code = 108; break;
                case 0x51: code = 109; break; case 0x52: code = 110; break; case 0x53: code = 111; break; case 0x5B: code = 125; break;
                case 0x5C: code = 126; break; case 0x5D: code = 127; break; default: code = 0; break;
                }
            } else if (code > 88) code = 0;
            const u32 usage = UsageOfEvdev(code);
            if (usage < 256) self->virtual_key_[usage] = static_cast<u8>(wp);
            self->Key(usage, msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN);
            return 0;
        }
        case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: self->Pressed(0, true, lp); return 0;
        case WM_LBUTTONUP: self->Pressed(0, false, lp); return 0;
        case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK: self->Pressed(1, true, lp); return 0;
        case WM_RBUTTONUP: self->Pressed(1, false, lp); return 0;
        case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK: self->Pressed(2, true, lp); return 0;
        case WM_MBUTTONUP: self->Pressed(2, false, lp); return 0;
        case WM_XBUTTONDOWN: case WM_XBUTTONDBLCLK: self->Pressed(GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? 3 : 4, true, lp); return TRUE;
        case WM_XBUTTONUP: self->Pressed(GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? 3 : 4, false, lp); return TRUE;
        case WM_MOUSEMOVE: self->Cursor(static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))); return 0;
        case WM_MOUSEWHEEL: self->Wheel(GET_WHEEL_DELTA_WPARAM(wp) > 0 ? 1 : -1); return 0;
        case WM_INPUT: {
            RAWINPUT raw;
            UINT size = sizeof raw;
            if (self->captured_ && GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER)) != static_cast<UINT>(-1) &&
                raw.header.dwType == RIM_TYPEMOUSE && !(raw.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE))
                self->Moved(raw.data.mouse.lLastX, raw.data.mouse.lLastY);
            break; // (DefWindowProc frees it)
        }
        case WM_SETCURSOR: if (self->captured_ && LOWORD(lp) == HTCLIENT) { SetCursor(nullptr); return TRUE; } break;
        case WM_SETFOCUS:
            self->Focus(true);
            // The page of the NEXUS window can have the keyboard for a moment. A key that was held before and still is goes on; one that was
            // pressed elsewhere does not become the game's.
            if (GetTickCount64() - self->left_at_ < 500)
                for (u32 k = 1; k < 256; ++k) if (self->left_with_[k] && self->virtual_key_[k] && (GetAsyncKeyState(self->virtual_key_[k]) & 0x8000)) self->StillHeld(k);
            return 0;
        case WM_KILLFOCUS:
            self->left_with_ = self->held();
            self->left_at_ = GetTickCount64();
            self->CaptureMouse(false);
            self->Focus(false);
            return 0;
        default: break;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    HINSTANCE instance_ = nullptr;
    HWND hwnd_ = nullptr, parent_ = nullptr;
    WINDOWPLACEMENT before_{sizeof(WINDOWPLACEMENT)};
    u8 virtual_key_[256] = {};        // of each key, as Windows last named it
    std::bitset<256> left_with_;      // the keys held when the keyboard went elsewhere, and when that was
    ULONGLONG left_at_ = 0;
    bool closed_ = false, captured_ = false, shown_ = false;
    u32 polls_ = 0;
};

} // namespace

std::unique_ptr<Window> Window::Create(const WindowOptions& options, std::string& why) {
    auto w = std::make_unique<Win32Window>();
    if (!w->Open(options, why)) return nullptr;
    return w;
}

std::vector<const char*> Window::VulkanExtensions() { return {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME}; }

} // namespace nexus::host
