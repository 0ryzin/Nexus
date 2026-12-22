// SPDX-License-Identifier: GPL-3.0-or-later
// host::Window on XCB (X11). Original NEXUS code, written against the XCB protocol headers and the
// Vulkan specification's VK_KHR_xcb_surface.
#include "host/window.h"

#include <atomic>
#include <algorithm>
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
            CaptureMouse(false);
            if (window_) xcb_destroy_window(conn_, window_);
            xcb_disconnect(conn_);
        }
    }
    bool Open(const WindowOptions& o, std::string& why) {
        int screen_no = 0;
        conn_ = xcb_connect(nullptr, &screen_no);
        if (!conn_ || xcb_connection_has_error(conn_)) { why = "cannot connect to the X server (DISPLAY)"; return false; }
        xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(conn_));
        for (int i = 0; i < screen_no && it.rem; ++i) xcb_screen_next(&it);
        if (!it.rem) { why = "the X server has no such screen"; return false; }
        xcb_screen_t* screen = it.data;
        root_ = screen->root;
        width_ = o.width;
        height_ = o.height;
        parent_ = static_cast<xcb_window_t>(o.parent);
        if (parent_) { // fill it, and hear of its size
            xcb_get_geometry_reply_t* g = xcb_get_geometry_reply(conn_, xcb_get_geometry(conn_, parent_), nullptr);
            if (!g) { why = "the NEXUS window is not on this X server"; return false; }
            width_ = std::max<u32>(g->width, 1);
            height_ = std::max<u32>(g->height, 1);
            std::free(g);
            const u32 mask = XCB_EVENT_MASK_STRUCTURE_NOTIFY;
            xcb_change_window_attributes(conn_, parent_, XCB_CW_EVENT_MASK, &mask); // (this connection's own selection)
            embedded_ = true;
        }
        window_ = xcb_generate_id(conn_);
        // the screen's own visual: a parent with transparency (32 bits) would otherwise hand down its own
        const u32 mask = XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL | XCB_CW_EVENT_MASK | XCB_CW_COLORMAP;
        const u32 values[4] = {screen->black_pixel, 0, XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_KEY_PRESS | XCB_EVENT_MASK_KEY_RELEASE | XCB_EVENT_MASK_FOCUS_CHANGE |
                                                           XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE | XCB_EVENT_MASK_POINTER_MOTION, screen->default_colormap};
        xcb_create_window(conn_, screen->root_depth, window_, parent_ ? parent_ : root_, 0, 0, static_cast<u16>(width_), static_cast<u16>(height_), 0,
                          XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, mask, values);
        const std::string& title = o.title;
        xcb_change_property(conn_, XCB_PROP_MODE_REPLACE, window_, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8, static_cast<u32>(title.size()), title.data());
        if (const xcb_atom_t name = Atom("_NET_WM_NAME"), utf8 = Atom("UTF8_STRING"); name && utf8)
            xcb_change_property(conn_, XCB_PROP_MODE_REPLACE, window_, name, utf8, 8, static_cast<u32>(title.size()), title.data());
        // closing from the window manager: WM_DELETE_WINDOW in WM_PROTOCOLS (ICCCM)
        protocols_ = Atom("WM_PROTOCOLS");
        delete_ = Atom("WM_DELETE_WINDOW");
        if (protocols_ && delete_) xcb_change_property(conn_, XCB_PROP_MODE_REPLACE, window_, protocols_, XCB_ATOM_ATOM, 32, 1, &delete_);
        // an invisible cursor for while the game has the mouse
        const xcb_pixmap_t blank = xcb_generate_id(conn_);
        no_cursor_ = xcb_generate_id(conn_);
        xcb_create_pixmap(conn_, 1, blank, root_, 1, 1);
        const xcb_gcontext_t gc = xcb_generate_id(conn_);
        const u32 zero = 0;
        xcb_create_gc(conn_, gc, blank, XCB_GC_FOREGROUND, &zero);
        const xcb_rectangle_t dot{0, 0, 1, 1};
        xcb_poly_fill_rectangle(conn_, blank, gc, 1, &dot);
        xcb_create_cursor(conn_, no_cursor_, blank, blank, 0, 0, 0, 0, 0, 0, 0, 0);
        xcb_free_gc(conn_, gc);
        xcb_free_pixmap(conn_, blank);
        if (!o.hidden) Show(true);
        xcb_flush(conn_);
        return true;
    }
    void Show(bool on) override {
        if (on) {
            const u32 above = XCB_STACK_MODE_ABOVE;
            xcb_map_window(conn_, window_);
            xcb_configure_window(conn_, window_, XCB_CONFIG_WINDOW_STACK_MODE, &above);
            wants_focus_ = true;
        } else {
            CaptureMouse(false);
            wants_focus_ = false;
            xcb_unmap_window(conn_, window_);
            if (parent_ && focused()) xcb_set_input_focus(conn_, XCB_INPUT_FOCUS_PARENT, parent_, XCB_CURRENT_TIME);
            Focus(false);
        }
        shown_ = on;
        xcb_flush(conn_);
    }
    void SetFullscreen(bool on) override {
        if (parent_ || on == fullscreen_) return;
        const xcb_atom_t state = Atom("_NET_WM_STATE"), full = Atom("_NET_WM_STATE_FULLSCREEN");
        if (!state || !full) return;
        fullscreen_ = on;
        xcb_change_property(conn_, XCB_PROP_MODE_REPLACE, window_, state, XCB_ATOM_ATOM, 32, on ? 1 : 0, &full); // for a window not mapped yet
        xcb_client_message_event_t e{};
        e.response_type = XCB_CLIENT_MESSAGE;
        e.format = 32;
        e.window = window_;
        e.type = state;
        e.data.data32[0] = on;
        e.data.data32[1] = full;
        e.data.data32[3] = 1;
        xcb_send_event(conn_, 0, root_, XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY | XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT, reinterpret_cast<const char*>(&e));
        xcb_flush(conn_);
    }
    void CaptureMouse(bool on) override {
        if (on == captured_) return;
        if (on) {
            xcb_grab_pointer_reply_t* r = xcb_grab_pointer_reply(conn_, xcb_grab_pointer(conn_, 0, window_, XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE | XCB_EVENT_MASK_POINTER_MOTION,
                                                                                         XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC, window_, no_cursor_, XCB_CURRENT_TIME), nullptr);
            const bool got = r && r->status == XCB_GRAB_STATUS_SUCCESS;
            std::free(r);
            if (!got) return; // another program holds it: tried again at the next look
            captured_ = true;
            Warp();
        } else {
            captured_ = false;
            xcb_ungrab_pointer(conn_, XCB_CURRENT_TIME);
        }
        xcb_flush(conn_);
    }
    bool Poll() override {
        xcb_generic_event_t* next = nullptr;
        while (xcb_generic_event_t* e = next ? next : xcb_poll_for_event(conn_)) {
            next = nullptr;
            switch (e->response_type & 0x7F) {
            case XCB_CONFIGURE_NOTIFY: {
                const auto* c = reinterpret_cast<xcb_configure_notify_event_t*>(e);
                if (c->window == window_) { width_ = c->width; height_ = c->height; }
                else if (c->window == parent_) {
                    const u32 size[2] = {std::max<u32>(c->width, 1), std::max<u32>(c->height, 1)};
                    xcb_configure_window(conn_, window_, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, size);
                }
                break;
            }
            case XCB_CLIENT_MESSAGE: {
                const auto* c = reinterpret_cast<xcb_client_message_event_t*>(e);
                if (c->type == protocols_ && c->data.data32[0] == delete_) closed_ = true;
                break;
            }
            case XCB_DESTROY_NOTIFY: {
                const auto* d = reinterpret_cast<xcb_destroy_notify_event_t*>(e);
                if (d->window == window_ || d->window == parent_) { closed_ = true; window_ = 0; }
                break;
            }
            case XCB_KEY_PRESS: case XCB_KEY_RELEASE: {
                // X key codes are the evdev ones plus 8, in X servers and XWayland
                const auto* k = reinterpret_cast<xcb_key_press_event_t*>(e);
                const bool down = (e->response_type & 0x7F) == XCB_KEY_PRESS;
                if (!down) { // a held key repeats as a release and a press at the same moment: not a release
                    next = xcb_poll_for_event(conn_);
                    const auto* n = reinterpret_cast<xcb_key_press_event_t*>(next);
                    if (next && (next->response_type & 0x7F) == XCB_KEY_PRESS && n->detail == k->detail && n->time == k->time && k->time) break;
                }
                if (k->detail >= 8) Key(UsageOfEvdev(k->detail - 8u), down);
                break;
            }
            case XCB_BUTTON_PRESS: case XCB_BUTTON_RELEASE: {
                const auto* b = reinterpret_cast<xcb_button_press_event_t*>(e);
                const bool down = (e->response_type & 0x7F) == XCB_BUTTON_PRESS;
                Cursor(b->event_x, b->event_y);
                switch (b->detail) {
                case 1: Button(0, down); break;
                case 2: Button(2, down); break;
                case 3: Button(1, down); break;
                case 4: if (down) Wheel(1); break;
                case 5: if (down) Wheel(-1); break;
                case 8: Button(3, down); break;
                case 9: Button(4, down); break;
                default: break;
                }
                if (down && !focused()) TakeFocus();
                break;
            }
            case XCB_MOTION_NOTIFY: {
                const auto* m = reinterpret_cast<xcb_motion_notify_event_t*>(e);
                if (!captured_) { Cursor(m->event_x, m->event_y); break; }
                // the cursor is kept in the middle: every step away from it is movement
                const i32 dx = m->event_x - last_[0], dy = m->event_y - last_[1];
                last_[0] = m->event_x;
                last_[1] = m->event_y;
                const i32 cx = static_cast<i32>(width_ / 2), cy = static_cast<i32>(height_ / 2);
                if (m->event_x == cx && m->event_y == cy) break; // its return to the middle
                Moved(dx, dy);
                if (std::abs(m->event_x - cx) > static_cast<i32>(width_ / 4) || std::abs(m->event_y - cy) > static_cast<i32>(height_ / 4)) Warp();
                break;
            }
            case XCB_FOCUS_IN: case XCB_FOCUS_OUT: {
                const auto* f = reinterpret_cast<xcb_focus_in_event_t*>(e);
                if (f->mode == XCB_NOTIFY_MODE_GRAB || f->mode == XCB_NOTIFY_MODE_UNGRAB || f->detail == XCB_NOTIFY_DETAIL_POINTER) break;
                Focus((e->response_type & 0x7F) == XCB_FOCUS_IN);
                if (!focused()) CaptureMouse(false);
                break;
            }
            default: break;
            }
            std::free(e);
        }
        if (xcb_connection_has_error(conn_)) closed_ = true;
        if (!closed_ && shown_ && wants_focus_ && !focused() && ++polls_ % 16 == 0) FollowFocus();
        xcb_flush(conn_);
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
    void Warp() { // the cursor back to the middle
        last_[0] = static_cast<i32>(width_ / 2);
        last_[1] = static_cast<i32>(height_ / 2);
        xcb_warp_pointer(conn_, XCB_NONE, window_, 0, 0, 0, 0, static_cast<i16>(last_[0]), static_cast<i16>(last_[1]));
    }
    void TakeFocus() { xcb_set_input_focus(conn_, XCB_INPUT_FOCUS_PARENT, window_, XCB_CURRENT_TIME); }
    // Inside another window the window manager gives the keyboard to that one: when it has it, the game takes it.
    void FollowFocus() {
        if (!parent_) return;
        xcb_get_input_focus_reply_t* f = xcb_get_input_focus_reply(conn_, xcb_get_input_focus(conn_), nullptr);
        xcb_window_t w = f ? f->focus : 0;
        std::free(f);
        for (int depth = 0; w > 1 && w != root_ && depth < 16; ++depth) {
            if (w == parent_) { TakeFocus(); return; }
            xcb_query_tree_reply_t* t = xcb_query_tree_reply(conn_, xcb_query_tree(conn_, w), nullptr);
            w = t ? t->parent : 0;
            std::free(t);
        }
    }
    xcb_atom_t Atom(const char* name) {
        xcb_intern_atom_reply_t* r = xcb_intern_atom_reply(conn_, xcb_intern_atom(conn_, 0, static_cast<u16>(std::strlen(name)), name), nullptr);
        const xcb_atom_t a = r ? r->atom : 0;
        std::free(r);
        return a;
    }
    xcb_connection_t* conn_ = nullptr;
    xcb_window_t window_ = 0, parent_ = 0, root_ = 0;
    xcb_cursor_t no_cursor_ = 0;
    i32 last_[2] = {0, 0};
    u32 polls_ = 0;
    bool shown_ = false, wants_focus_ = false, captured_ = false;
    xcb_atom_t protocols_ = 0, delete_ = 0;
    std::atomic<u32> width_{0}, height_{0}; // (Size is asked where frames are shown)
    bool closed_ = false;
};

} // namespace

std::unique_ptr<Window> Window::Create(const WindowOptions& options, std::string& why) {
    auto w = std::make_unique<XcbWindow>();
    if (!w->Open(options, why)) return nullptr;
    return w;
}

std::vector<const char*> Window::VulkanExtensions() { return {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_XCB_SURFACE_EXTENSION_NAME}; }

} // namespace nexus::host
