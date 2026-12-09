// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS runtime (Stage 2): loads a guest program into the NEXUS kernel and runs it on the NEXUS
// CPU. Original NEXUS code. Nothing here uses the upstream-derived engine.
#pragma once
#include <memory>
#include <span>
#include <string>

#include "kernel/kernel.h"

namespace nexus::runtime {

struct LaunchOptions {
    u64 random_seed = 0; // 0: seed from the host (as on hardware, random); tests pass a fixed seed
    u64 slice_instructions = 20000;
};

class Runtime {
public:
    explicit Runtime(const LaunchOptions& opt = {});
    kernel::Kernel& kernel() { return *kernel_; }
    std::shared_ptr<kernel::Process> process() const { return process_; }

    // Creates the process, maps the NRO and creates and starts its main thread. "" on success.
    std::string LoadNro(std::span<const u8> file, const std::string& name);
    kernel::RunResult Run(u64 max_instructions) { return kernel_->Run(max_instructions); }

    // Process layout NEXUS uses for programs without NPDM metadata (NRO). See KERNEL.md section 4.
    static kernel::Layout DefaultLayout39();

private:
    std::unique_ptr<kernel::Kernel> kernel_;
    std::shared_ptr<kernel::Process> process_;
};

} // namespace nexus::runtime
