// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS engine: which blocks of a game's code its runs came to, kept in a file (jit/ahead.h). Original NEXUS code.
#include "abi/code_kept.h"

#include <chrono>
#include <fstream>

#include "jit/ahead.h"
#include "kernel/kernel.h"
#include "common/named_thread.h"

namespace nexus::abi {

namespace {
constexpr u64 kMagic = 0x003145444F43584Eull; // "NXCODE1"
constexpr u64 kMost = 1'500'000;              // blocks; 12 MB
} // namespace

CodeKept::CodeKept(kernel::Kernel& k, std::shared_ptr<kernel::Process> process, std::filesystem::path file) : k_(k), process_(std::move(process)), file_(std::move(file)) {
    if (!process_) return;
    identity_ = kernel::Kernel::CodeIdentity(*process_); // (after an update of the game the places are others)
    if (std::ifstream in(file_, std::ios::binary); in) {
        u64 head[3] = {};
        if (in.read(reinterpret_cast<char*>(head), sizeof head) && head[0] == kMagic && head[1] == identity_ && head[2] <= kMost) {
            before_.resize(static_cast<size_t>(head[2]));
            if (!in.read(reinterpret_cast<char*>(before_.data()), static_cast<std::streamsize>(before_.size() * 8))) before_.clear();
        }
    }
    k_.CodeUsed(*process_, 0); // (made now, while only this thread knows the kernel)
    k_.TranslateAhead(*process_, before_);
    t_ = std::thread([this] {
        AfterTheGame();
        std::unique_lock<std::mutex> l(m_);
        while (!wake_.wait_for(l, std::chrono::seconds(60), [this] { return end_; })) { l.unlock(); Save(); l.lock(); }
    });
}
CodeKept::~CodeKept() {
    if (!t_.joinable()) return;
    { std::lock_guard<std::mutex> l(m_); end_ = true; }
    wake_.notify_all();
    t_.join();
    Save();
}
void CodeKept::Save() {
    const std::vector<u64> now = k_.CodeUsed(*process_, 0);
    if (now.size() == known_) return;
    known_ = now.size();
    const std::vector<u64> all = jit::CodeAhead::Merge(before_, now, kMost);
    if (all.size() == before_.size()) return;
    std::error_code e;
    std::filesystem::create_directories(file_.parent_path(), e);
    std::filesystem::path fresh = file_;
    fresh += ".new";
    {
        std::ofstream out(fresh, std::ios::binary | std::ios::trunc);
        const u64 head[3] = {kMagic, identity_, all.size()};
        out.write(reinterpret_cast<const char*>(head), sizeof head);
        out.write(reinterpret_cast<const char*>(all.data()), static_cast<std::streamsize>(all.size() * 8));
        out.flush();
        if (!out) { out.close(); std::filesystem::remove(fresh, e); return; }
    }
    std::filesystem::rename(fresh, file_, e);
    if (e) std::filesystem::remove(fresh, e);
}

} // namespace nexus::abi
