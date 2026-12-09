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
    bool use_jit = false; // AArch64 code on the NEXUS recompiler instead of the interpreter
};

class Runtime {
public:
    explicit Runtime(const LaunchOptions& opt = {});
    kernel::Kernel& kernel() { return *kernel_; }
    std::shared_ptr<kernel::Process> process() const { return process_; }

    // Creates the process, maps the NRO and creates and starts its main thread. "" on success.
    // aarch32: the NRO holds 32-bit (A32/T32) code and runs in a 32-bit process (the NRO format
    // itself does not say which).
    std::string LoadNro(std::span<const u8> file, const std::string& name, bool aarch32 = false);
    kernel::RunResult Run(u64 max_instructions) { return kernel_->Run(max_instructions); }

    // Process layout NEXUS uses for programs without NPDM metadata (NRO). See KERNEL.md section 4.
    static kernel::Layout DefaultLayout39();
    // 32-bit process (AArch32 code): alias (map) region 0x40000000 and heap region 0x80000000, each
    // 0x40000000 bytes, as the kernel places them without ASLR (switchbrew Memory layout); code at
    // 0x200000 and stack/TLS above the heap are NEXUS's choice.
    static kernel::Layout DefaultLayout32();

private:
    std::unique_ptr<kernel::Kernel> kernel_;
    std::shared_ptr<kernel::Process> process_;
};

} // namespace nexus::runtime
