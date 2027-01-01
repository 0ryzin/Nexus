// SPDX-License-Identifier: GPL-3.0-or-later
// What each step of one frame drew, for the report: the programs' addresses, the targets with their formats, sizes and
// averages, the textures' places. A wrong picture is found by the first step whose numbers are wrong. Nothing of the
// game's own data but some numbers of its constants: addresses and averages only. Original NEXUS code.
#pragma once

#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "gpu/gpu.h"
#include "gpu/vk/device.h"
#include "gpu/vk/surfaces.h"

namespace nexus::gpu::vk {

class SceneLog {
public:
    explicit SceneLog(Device& dev) : dev_(dev) {}
    // Any thread: from now on, until Finish.
    void Start() { fresh_ = true; on_ = true; }
    // The same as small pictures of what each pass left, side by side on one sheet, and nothing of what single draws read: quick enough to be
    // made once in a game without being asked for. Each line of Finish names its picture ("[12]"), and a draw after which a target has more
    // texels that are far too bright without green, or no numbers, has a line of its own.
    void StartSheet() { sheet_ = true; Start(); }
    bool sheet() const { return on() && sheet_; }
    static constexpr u32 kAcross = 160, kDown = 90, kColumns = 12;
    bool Sheet(std::vector<u8>& rgba, u32& width, u32& height); // after Finish: what there is of it; gone afterwards
    std::string Tile(const std::vector<float>& rgba, bool bright); // kAcross x kDown texels: " [its number]" (empty: no sheet, or full)
    struct Odd { u32 magenta = 0, none = 0; };
    bool Worse(const CachedSurface& s, std::string& told); // looks at it: whether it has more such texels than at the last look
    std::vector<std::string> Finish();
    bool on() const { return on_.load(std::memory_order_relaxed); }

    // One draw or clear. Those to the same targets make one line, with what the targets hold after the last of them.
    void Draw(const std::string& what, const std::vector<CachedSurface*>& targets, const std::string& textures);
    void Other(const std::string& what); // a launch, a copy
    void Add(std::string s);             // a line of its own
    void Keep(std::string s);            // whether on or not: comes with the next frame that is described (at most 100 lines)
    void EndPass();                      // (looks at the targets: waits for the device)
    // What a target holds, in all or within `part`: waits for the device.
    std::string Look(const CachedSurface& s, const VkRect2D* part = nullptr);

private:
    static constexpr size_t kMost = 1500, kTiles = 240;
    std::atomic<bool> sheet_{false};
    std::vector<std::vector<u8>> tiles_;
    std::vector<float> seen_; // what Look saw: kAcross x kDown x 4 (empty: nothing)
    std::map<u64, Odd> odd_;  // by surface
    u32 worse_ = 0;
    Device& dev_;
    void Fresh() { if (fresh_.exchange(false)) { odd_.clear(); worse_ = 0; count_ = 0; targets_.clear(); ids_.clear(); } } // (what an earlier frame left)
    std::atomic<bool> on_{false}, fresh_{false};
    std::mutex lock_;
    std::vector<std::string> lines_, kept_;
    size_t kept_count_ = 0;
    std::vector<CachedSurface*> targets_;
    std::vector<u64> ids_;
    std::string first_, last_, textures_;
    u32 count_ = 0;
    double Took();       // ms the device worked on what came since the last look at it (0: it has no clock)
    double ms_ = 0;      // of the draws in this line
    u64 seen_ns_ = 0;
};

} // namespace nexus::gpu::vk
