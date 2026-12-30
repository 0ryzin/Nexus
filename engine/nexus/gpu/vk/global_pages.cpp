// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS: the page table through which programs reach guest memory. Original NEXUS code.
#include "gpu/vk/global_pages.h"

#include <algorithm>

#include "gpu/shader/spirv.h"

namespace nexus::gpu::vk {

namespace {
constexpr u32 kTop = 3, kParts = shader::kPageParts, kIn = shader::kPagesInPart; // (words_ begins with the 16 bytes: e[k] is words_[2 + k])
constexpr u64 kFirst = kTop + kParts + 1;                                          // of the parts, in words_
constexpr u64 kPage = 4096;
} // namespace

void PageTable::Set(u64 scratch, std::vector<Run> runs) {
    if (words_.empty() || words_[2] != scratch) {
        words_.assign(kFirst + kIn, scratch);
        words_[0] = words_[1] = 0;
        std::fill_n(words_.begin() + kTop, kParts + 1, kFirst - 2);
        used_.assign(1, 0);
        dirty_.assign(1, 1);
        free_.clear();
        runs_.clear();
        all_ = true;
    }
    // Both lists are in order: from one end of a run in either to the next.
    size_t a = 0, b = 0;
    u64 at = 0;
    for (;;) {
        while (a < runs_.size() && runs_[a].base + runs_[a].size <= at) ++a;
        while (b < runs.size() && runs[b].base + runs[b].size <= at) ++b;
        if (a == runs_.size() && b == runs.size()) break;
        const Run* const was = a < runs_.size() && runs_[a].base <= at ? &runs_[a] : nullptr;
        const Run* const is = b < runs.size() && runs[b].base <= at ? &runs[b] : nullptr;
        u64 to = ~u64{0};
        if (a < runs_.size()) to = std::min(to, was ? was->base + was->size : runs_[a].base);
        if (b < runs.size()) to = std::min(to, is ? is->base + is->size : runs[b].base);
        if ((was || is) && !(was && is && was->host - was->base == is->host - is->base)) Pages(at, to, is);
        at = to;
    }
    runs_ = std::move(runs);
}

void PageTable::Pages(u64 from, u64 to, const Run* run) {
    from /= kPage;
    to = std::min((to + kPage - 1) / kPage, u64{kParts} * kIn);
    while (from < to) {
        const u64 part = from / kIn, end = std::min(to, (part + 1) * kIn);
        u64& top = words_[kTop + part];
        u64 k = (top + 2 - kFirst) / kIn; // which part it has
        if (!k) {
            if (!run) { from = end; continue; }
            if (free_.empty()) {
                k = used_.size();
                const u64 nowhere = words_[2];
                words_.resize(words_.size() + kIn, nowhere);
                used_.push_back(0);
                dirty_.push_back(1);
            } else {
                k = free_.back();
                free_.pop_back();
            }
            words_[kTop + part] = kFirst - 2 + k * kIn; // (`top` may have moved)
            top_ = true;
        }
        u64* const w = words_.data() + kFirst + k * kIn + from % kIn;
        const u64 nowhere = words_[2];
        for (u64 n = 0; n < end - from; ++n) {
            const u64 now = run ? run->host + ((from + n) * kPage - run->base) : nowhere;
            used_[k] += (now != nowhere) - (w[n] != nowhere);
            w[n] = now;
        }
        dirty_[k] = 1;
        if (!used_[k]) { // (all of its words say that nothing is there: as a new one)
            words_[kTop + part] = kFirst - 2;
            free_.push_back(static_cast<u32>(k));
            top_ = true;
        }
        from = end;
    }
}

std::vector<PageTable::Part> PageTable::Changed() {
    std::vector<Part> out;
    const auto add = [&](u64 at, u64 size) {
        if (!out.empty() && out.back().at + out.back().size == at) out.back().size += size;
        else out.push_back({at, size});
    };
    if (all_ || top_) add(0, kFirst * 8);
    for (size_t k = 0; k < dirty_.size(); ++k)
        if (all_ || dirty_[k]) { add((kFirst + k * kIn) * 8, u64{kIn} * 8); dirty_[k] = 0; }
    all_ = top_ = false;
    return out;
}

} // namespace nexus::gpu::vk
