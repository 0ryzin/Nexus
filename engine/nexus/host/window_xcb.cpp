// SPDX-License-Identifier: GPL-3.0-or-later
// host::Window on XCB (X11). Original NEXUS code, written against the XCB protocol headers and the
// Vulkan specification's VK_KHR_xcb_surface.
#include "host/window.h"

#include <cstdlib>
#include <cstring>

#include <xcb/xcb.h>
#define VK_USE_PLATFORM_XCB_KHR
#include <vulkan/vulkan_xcb.h>

namespace nexus::host {
namespace {

class XcbWindow final : public Window {
public:
    ~XcbWindow() override {
        if (conn_) {
            if (window_) xcb_destroy_window(conn_, window_);
            xcb_disconnect(conn_);
        }
    }
    bool Open(const std::string& title, u32 w, u32 h, std::string& why) {
        int screen_no = 0;
        conn_ = xcb_connect(nullptr, &screen_no);
        if (!conn_ || xcb_connection_has_error(conn_)) { why = "cannot connect to the X server (DISPLAY)"; return false; }
        xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(conn_));
        for (int i = 0; i < screen_no && it.rem; ++i) xcb_screen_next(&it);
        if (!it.rem) { why = "the X server has no such screen"; return false; }
        xcb_screen_t* screen = it.data;
        window_ = xcb_generate_id(conn_);
        const u32 mask = XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK;
        const u32 values[2] = {screen->black_pixel, XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_KEY_PRESS | XCB_EVENT_MASK_KEY_RELEASE | XCB_EVENT_MASK_FOCUS_CHANGE};
        xcb_create_window(conn_, XCB_COPY_FROM_PARENT, window_, screen->root, 0, 0, static_cast<u16>(w), static_cast<u16>(h), 0,
                          XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, mask, values);
        xcb_change_property(conn_, XCB_PROP_MODE_REPLACE, window_, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8, static_cast<u32>(title.size()), title.data());
        // closing from the window manager: WM_DELETE_WINDOW in WM_PROTOCOLS (ICCCM)
        protocols_ = Atom("WM_PROTOCOLS");
        delete_ = Atom("WM_DELETE_WINDOW");
        if (protocols_ && delete_) xcb_change_property(conn_, XCB_PROP_MODE_REPLACE, window_, protocols_, XCB_ATOM_ATOM, 32, 1, &delete_);
        xcb_map_window(conn_, window_);
        xcb_flush(conn_);
        width_ = w;
        height_ = h;
        return true;
    }
    bool Poll() override {
        while (xcb_generic_event_t* e = xcb_poll_for_event(conn_)) {
            switch (e->response_type & 0x7F) {
            case XCB_CONFIGURE_NOTIFY: {
                const auto* c = reinterpret_cast<xcb_configure_notify_event_t*>(e);
                width_ = c->width;
                height_ = c->height;
                break;
            }
            case XCB_CLIENT_MESSAGE: {
                const auto* c = reinterpret_cast<xcb_client_message_event_t*>(e);
                if (c->type == protocols_ && c->data.data32[0] == delete_) closed_ = true;
                break;
            }
            case XCB_DESTROY_NOTIFY: closed_ = true; break;
            case XCB_KEY_PRESS: case XCB_KEY_RELEASE: {
                // X key codes of the evdev / libinput keymap that X servers and XWayland use
                const auto* k = reinterpret_cast<xcb_key_press_event_t*>(e);
                const bool down = (e->response_type & 0x7F) == XCB_KEY_PRESS;
                switch (k->detail) {
                case 111: SetKey(KUp, down); break;    case 116: SetKey(KDown, down); break;
                case 113: SetKey(KLeft, down); break;  case 114: SetKey(KRight, down); break;
                case 53: SetKey(KA, down); break;      case 52: SetKey(KB, down); break;   // X, Z
                case 39: SetKey(KX, down); break;      case 38: SetKey(KY, down); break;   // S, A
                case 24: SetKey(KL, down); break;      case 25: SetKey(KR, down); break;   // Q, W
                case 10: SetKey(KZL, down); break;     case 11: SetKey(KZR, down); break;  // 1, 2
                case 36: SetKey(KPlus, down); break;   case 22: SetKey(KMinus, down); break; // Return, BackSpace
                case 31: SetKey(KStickUp, down); break;   case 45: SetKey(KStickDown, down); break; // I, K
                case 44: SetKey(KStickLeft, down); break; case 46: SetKey(KStickRight, down); break; // J, L
                default: break;
                }
                break;
            }
            case XCB_FOCUS_OUT: for (u32 i = 0; i < KCount; ++i) SetKey(static_cast<Key>(i), false); break;
            default: break;
            }
            std::free(e);
        }
        if (xcb_connection_has_error(conn_)) closed_ = true;
        return !closed_;
    }
    void Size(u32& w, u32& h) const override { w = width_; h = height_; }
    uintptr_t Native() const override { return window_; }
    VkResult CreateSurface(VkInstance instance, PFN_vkGetInstanceProcAddr gipa, VkSurfaceKHR* out) override {
        auto create = reinterpret_cast<PFN_vkCreateXcbSurfaceKHR>(gipa(instance, "vkCreateXcbSurfaceKHR"));
        if (!create) return VK_ERROR_EXTENSION_NOT_PRESENT;
        VkXcbSurfaceCreateInfoKHR ci{VK_STRUCTURE_TYPE_XCB_SURFACE_CREATE_INFO_KHR};
        ci.connection = conn_;
        ci.window = window_;
        return create(instance, &ci, nullptr, out);
    }
    bool ReadPixels(std::vector<u32>& out, u32& w, u32& h) override {
        w = width_;
        h = height_;
        xcb_get_image_cookie_t c = xcb_get_image(conn_, XCB_IMAGE_FORMAT_Z_PIXMAP, window_, 0, 0, static_cast<u16>(w), static_cast<u16>(h), ~0u);
        xcb_get_image_reply_t* r = xcb_get_image_reply(conn_, c, nullptr);
        if (!r) return false;
        const int n = xcb_get_image_data_length(r);
        const bool ok = r->depth == 24 && n >= static_cast<int>(u64{w} * h * 4); // 32 bits per pixel, 0x00RRGGBB
        if (ok) {
            out.resize(u64{w} * h);
            std::memcpy(out.data(), xcb_get_image_data(r), out.size() * 4);
        }
        std::free(r);
        return ok;
    }

private:
    xcb_atom_t Atom(const char* name) {
        xcb_intern_atom_reply_t* r = xcb_intern_atom_reply(conn_, xcb_intern_atom(conn_, 0, static_cast<u16>(std::strlen(name)), name), nullptr);
        const xcb_atom_t a = r ? r->atom : 0;
        std::free(r);
        return a;
    }
    xcb_connection_t* conn_ = nullptr;
    xcb_window_t window_ = 0;
    xcb_atom_t protocols_ = 0, delete_ = 0;
    u32 width_ = 0, height_ = 0;
    bool closed_ = false;
};

} // namespace

std::unique_ptr<Window> Window::Create(const std::string& title, u32 width, u32 height, std::string& why) {
    auto w = std::make_unique<XcbWindow>();
    if (!w->Open(title, width, height, why)) return nullptr;
    return w;
}

std::vector<const char*> Window::VulkanExtensions() { return {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_XCB_SURFACE_EXTENSION_NAME}; }

} // namespace nexus::host
