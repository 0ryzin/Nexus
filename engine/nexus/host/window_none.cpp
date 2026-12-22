// SPDX-License-Identifier: GPL-3.0-or-later
// host::Window where NEXUS was built without a window system (no XCB headers found).
#include "host/window.h"

namespace nexus::host {

std::unique_ptr<Window> Window::Create(const std::string&, u32, u32, std::string& why) {
    why = "this NEXUS build has no window system support (XCB was not found when it was built)";
    return nullptr;
}

std::vector<const char*> Window::VulkanExtensions() { return {}; }

} // namespace nexus::host
