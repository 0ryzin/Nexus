// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS runtime (Stage 2): loads a guest program into the NEXUS kernel and runs it on the NEXUS
// CPU. Original NEXUS code. Nothing here uses the upstream-derived engine.
#pragma once
#include <map>
#include <string>
#include <memory>
#include <vector>
#include <span>
#include <string>

#include "fs/keys.h"
#include "fs/storage.h"
#include <functional>

#include "horizon/services.h"
#include "runtime/content.h"
#include "kernel/kernel.h"
#include "loader/npdm.h"

namespace nexus::runtime {

struct LaunchOptions {
    u64 random_seed = 0; // 0: seed from the host (as on hardware, random); tests pass a fixed seed
    u64 slice_instructions = 20000;
    bool use_jit = false; // AArch64 code on the NEXUS recompiler instead of the interpreter
    bool core_threads = false; // a host thread per emulated core, in real time (kernel::KernelOptions)
    bool gpu_thread = false; // the GPU's work on a thread of its own (horizon::HostConfig::gpu_thread)
    bool keep_going = false; // after something NEXUS does not have (kernel::KernelOptions)
    std::string sd_root;   // host folder used as the SD card ("" = no SD card)
    std::string save_root; // host folder for save data ("" = none); keep separate from the production engine's saves
    std::shared_ptr<gpu::shader::ShaderCache> shader_cache;     // compiled shaders (gpu/vk/disk_cache.h); none: kept for this run only
    gpu::Renderer* renderer = nullptr;                          // where draws go (none: draws stop with a gap)
    std::function<void(const horizon::PresentedFrame&)> present; // each frame the display shows
    std::shared_ptr<audio::AudioCore> audio;                     // where guest audio goes (none: audio outputs are gaps)
    // For a program another one started (Runtime::LeaveTo): that one's index, and what it left (am's user channel).
    i32 previous_program = -1;
    std::vector<std::vector<u8>> user_channel;
    std::string homebrew_arguments; // the command line of an NRO that another one started ("": its own path only)
    // Controller input for the connected npad (see horizon::HostConfig::input).
    std::function<void(u64& buttons, i32 sticks[4])> input;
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
    // Loads an ExeFS: "main.npdm" plus the NSO modules "rtld", "main", "subsdk0".."subsdk9" and
    // "sdk" (each optional except main), placed one after another from the start of the code
    // region in that order; the first one present is the entry point. The NPDM decides the
    // address space, the main thread's priority, core and stack size, and the SVCs and priorities
    // the process may use. "" on success.
    std::string LoadExeFs(const std::map<std::string, std::vector<u8>>& files, const std::string& name);
    // Loads one NSO file. With a main.npdm beside it, it is a game's ExeFS folder, which is loaded whole (the
    // modules' names with or without ".nso"; a romfs.bin beside them is its RomFS). Without, it is a program
    // of its own, with what homebrew gets: a 64-bit process that may do everything.
    std::string LoadNsoFile(const std::string& path, const std::string& name);
    // Loads packaged content with the user's keys: a program NCA, an NSP or NSZ (its tickets' title keys
    // are added to `keys`; the program NCA is the one launched), an XCI or XCZ (its secure partition), or a
    // NUP container (which needs no keys).
    // The program's ExeFS (section 0) goes through LoadExeFs; its RomFS (section 1), if any, is
    // kept for the file-system services (romfs()). "" on success.
    // `extra`: the game's updates and add-ons (runtime/content.h); `program`: which of a game's programs.
    std::string LoadContent(fs::StoragePtr file, fs::KeySet& keys, const std::string& name, const std::vector<fs::StoragePtr>& extra = {}, u32 program = 0, const fs::Unpack& unpack = {});
    // The user's installed firmware, for the shared fonts, system data and the system version; before a
    // game is started. The number of archives that could be opened.
    size_t UseFirmware(const std::string& registered_folder, const fs::KeySet& keys);
    // What services present to the game (console state, dialogs, folders); to be set before running.
    horizon::HostConfig& config() { return *cfg_; }
    // Files given to LoadContent that could not be used, and why.
    const std::vector<std::string>& notes() const { return notes_; }
    bool switch2() const { return switch2_; } // the content is a Switch 2 game
    fs::StoragePtr romfs() const { return romfs_; }
    // Once the program has ended: the one it asked to be started next (am ExecuteProgram), by its index; -1: none.
    // It runs in a Runtime of its own, made with options that LeaveTo() has filled in.
    i32 next_program() const { return cfg_->next_program; }
    void LeaveTo(LaunchOptions& next) const;
    // Likewise for homebrew: the NRO file on this computer that it asked its loader to start next; "": none.
    std::string next_homebrew(std::string* arguments = nullptr) const;
    kernel::RunResult Run(u64 max_instructions) { return kernel_->Run(max_instructions); }

    // Process layout NEXUS uses for programs without NPDM metadata (NRO). See KERNEL.md section 4.
    static kernel::Layout DefaultLayout39();
    // 32-bit process (AArch32 code): alias (map) region 0x40000000 and heap region 0x80000000, each
    // 0x40000000 bytes, as the kernel places them without ASLR (switchbrew Memory layout); code at
    // 0x200000 and stack/TLS above the heap are NEXUS's choice.
    static kernel::Layout DefaultLayout32(bool alias = true); // (without: its place goes to the heap)
    // The 36-bit address space of 64-bit programs made with the first SDKs.
    static kernel::Layout DefaultLayout36();

private:
    static void ReadSymbols(kernel::Process& p, u64 base, u64 size);
    std::string LoadModules(const std::map<std::string, std::vector<u8>>& files, const loader::Npdm& npdm, const std::string& name);
    std::string HomebrewEnvironment(kernel::Thread& t, kernel::Handle main_thread, u64 at, std::span<const u8> file, const std::string& name);
    std::string StartMainThread(u64 entry, u64 stack_size, i32 priority, i32 core);
    std::string homebrew_arguments_;
    u64 homebrew_settings_ = 0; // (HomebrewEnvironment's page)
    std::unique_ptr<kernel::Kernel> kernel_;
    std::shared_ptr<kernel::Process> process_;
    fs::StoragePtr romfs_;
    std::shared_ptr<horizon::HostConfig> cfg_;
    std::map<u64, fs::StoragePtr> add_ons_, programs_;
    Firmware firmware_;
    std::vector<std::string> notes_;
    bool switch2_ = false;
};

} // namespace nexus::runtime
