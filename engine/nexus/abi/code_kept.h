// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS engine: which blocks of a game's code its runs came to, kept in a file (jit/ahead.h). Original NEXUS code.
#pragma once
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "common/types.h"

namespace nexus::kernel { class Kernel; class Process; }

namespace nexus::abi {

// Made when the program is loaded and before it runs; saves the list now and then, and when it goes (before the kernel does).
class CodeKept {
public:
    CodeKept(kernel::Kernel& k, std::shared_ptr<kernel::Process> process, std::filesystem::path file);
    ~CodeKept();
    CodeKept(const CodeKept&) = delete;
    CodeKept& operator=(const CodeKept&) = delete;
    size_t before() const { return before_.size(); }
    void Save();

private:
    kernel::Kernel& k_;
    std::shared_ptr<kernel::Process> process_;
    std::filesystem::path file_;
    u64 identity_ = 0;
    std::vector<u64> before_;
    size_t known_ = 0;
    std::mutex m_;
    std::condition_variable wake_;
    bool end_ = false;
    std::thread t_;
};

} // namespace nexus::abi
