// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Horizon services (Stage 2): NEXUS's own implementations of Horizon service interfaces,
// written from public documentation (switchbrew). Original NEXUS code. Each service implements the
// commands listed in its file; anything else is reported as a NEXUS gap, never answered with an
// invented result.
#pragma once
#include <functional>
#include <memory>
#include <set>
#include <string>

#include "fs/storage.h"
#include "kernel/kernel.h"

namespace nexus::horizon {

// Host-side settings the services need.
struct HostConfig {
    std::string sd_root;   // host folder used as the SD card ("" = none)
    std::string save_root; // host folder for save data ("" = none); never the production engine's
    std::function<fs::StoragePtr(u64 program_id)> romfs; // the RomFS of a loaded program, if any
    std::set<std::string> open_saves; // (fsp-srv bookkeeping: save data currently mounted)
};

// Registers the services implemented so far: the "sm:" named port and the services sm: hands out.
void RegisterServices(kernel::Kernel& k, std::shared_ptr<HostConfig> cfg = nullptr);

} // namespace nexus::horizon
