// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS loader: NPDM (program metadata, "main.npdm" in an ExeFS). Original NEXUS code.
// Layout from https://switchbrew.org/wiki/NPDM (read 2026-12-09): META (0x80 bytes: flags,
// main thread priority/core/stack size, name, ACI0/ACID offsets and sizes), ACI0 (program id and
// the FS/service/kernel capability blocks, offsets relative to ACI0) and kernel capability
// descriptors identified by their low-bit pattern. NEXUS applies the ACI0 kernel capabilities
// (what the process asks for); the ACID (what its signer allows) is not checked, as NEXUS does not
// verify signatures.
#pragma once
#include <bitset>
#include <span>
#include <string>
#include <vector>

#include "common/types.h"

namespace nexus::loader {

struct Npdm {
    bool is_64bit = true;
    u8 address_space = 3; // 0 32-bit, 1 64-bit (36-bit), 2 32-bit without reserved area, 3 64-bit (39-bit), 4 64-bit (42-bit)
    u8 main_priority = 44, main_core = 0;
    u32 system_resource_size = 0, main_stack_size = 0;
    std::string name;
    u64 program_id = 0;
    bool switch2() const { return program_id >> 56 == 4; } // Nintendo numbers the programs for the Switch 2 04..., the Switch's 01...
    // kernel capabilities (ACI0)
    bool has_thread_info = false;
    u8 lowest_priority = 63, highest_priority = 0, min_core = 0, max_core = 3;
    std::bitset<128> svcs;
    u32 handle_table_size = 0; // 0: not given
    u8 program_type = 0;       // 0 system, 1 application, 2 applet
    u16 kernel_major = 0, kernel_minor = 0;
    bool enable_debug = false;
    std::vector<std::string> services_allowed; // service access control: names (may end with *)
    std::vector<std::string> services_hosted;
};

std::string ParseNpdm(std::span<const u8> file, Npdm& out);

} // namespace nexus::loader
