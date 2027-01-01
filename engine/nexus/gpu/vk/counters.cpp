// SPDX-License-Identifier: GPL-3.0-or-later
// Counters and reports. Original NEXUS code; see counters.h. Report numbers: NVIDIA open-gpu-doc
// clb197.h (MIT), SET_REPORT_SEMAPHORE_D_REPORT.
#include "gpu/vk/counters.h"

#include <iterator>

#include "gpu/gpu.h"

namespace nexus::gpu::vk {

namespace {
enum : u32 {
    kNone = 0, kInputVertices = 1, kSamples = 2, kInputPrimitives = 3, kVertex = 5, kGeometry = 7, kGeometryPrimitives = 9,
    kZcull0 = 10, kZcull1 = 12, kZcull2 = 14, kZcull3 = 16, kClipperIn = 15, kClipperOut = 17, kPrimitivesOut = 18, kPixel = 19, kSamples64 = 21,
    kControl = 27, kEvaluation = 29, kTessPrimitives = 31,
    kFeedbackWritten = 11, kFeedbackNeeded = 13, kFeedbackShort = 6, kFeedbackShortTotal = 30, kFeedbackBytes = 26,
};
} // namespace

Counters::~Counters() {
    const Functions& f = dev_.fn();
    for (VkQueryPool p : {samples_, statistics_}) if (p) f.vkDestroyQueryPool(dev_.device(), p, nullptr);
}

std::string Counters::Want(u32 report) {
    const Functions& f = dev_.fn();
    VkQueryPoolCreateInfo ci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    ci.queryCount = kQueries;
    switch (report) {
    case kNone: case kZcull0: case kZcull1: case kZcull2: case kZcull3: return {}; // nothing to count: NEXUS culls nothing by zcull, so its statistics are 0
    case kSamples: case kSamples64:
        if (count_samples_) return {};
        if (!dev_.caps().precise_occlusion) return "samples passed (the Vulkan device has no precise occlusion queries)";
        ci.queryType = VK_QUERY_TYPE_OCCLUSION;
        if (VkResult r = f.vkCreateQueryPool(dev_.device(), &ci, nullptr, &samples_); r) return std::string("vkCreateQueryPool failed: ") + ResultName(r);
        count_samples_ = true;
        return {};
    case kInputVertices: case kInputPrimitives: case kVertex: case kGeometry: case kGeometryPrimitives: case kClipperIn: case kClipperOut: case kPrimitivesOut:
    case kPixel: case kControl: case kEvaluation: case kTessPrimitives:
        if (count_statistics_) return {};
        if (!dev_.caps().pipeline_statistics) return "invocation and primitive counters (the Vulkan device has no pipeline statistics)";
        bits_ = 0xE7; // vertices, primitives, vertex invocations, clipper in and out, pixel invocations
        if (dev_.caps().geometry) bits_ |= 0x18;
        if (dev_.caps().tessellation) bits_ |= 0x300;
        ci.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS;
        ci.pipelineStatistics = bits_;
        if (VkResult r = f.vkCreateQueryPool(dev_.device(), &ci, nullptr, &statistics_); r) return std::string("vkCreateQueryPool failed: ") + ResultName(r);
        count_statistics_ = true;
        return {};
    case kFeedbackWritten: case kFeedbackNeeded: case kFeedbackShort: case kFeedbackShortTotal: case kFeedbackBytes: return {}; // each such draw is waited for and counted
    default: return "3D report " + std::to_string(report) + " (clocks and clean-target reports are not supported yet)";
    }
}

std::string Counters::Report(const ReportCall& r, AddressSpace& as) {
    if (std::string e = Want(r.report); !e.empty()) return e;
    const u32 bytes = r.four_words ? 16 : 4;
    if (!as.Find(r.address) || !as.Find(r.address + bytes - 1)) return "a report at an unmapped GPU address"; // (read, one that is still to come there would be waited for)
    const u64 id = next_id_++;
    const bool zero = r.report == kZcull0 || r.report == kZcull1 || r.report == kZcull2 || r.report == kZcull3, samples = r.report == kSamples || r.report == kSamples64;
    waiting_[id] = {&as, r.address, bytes, (r.report == kNone || zero) && !r.high_word, r.report == kNone ? r.payload : 0, samples, r.time, samples ? "a count of samples" : r.report == kNone ? "a time" : zero ? "a count of zcull" : "another count"};
    if (on_waiting) on_waiting();
    dev_.DeferResult([this, id, r] {
        auto it = waiting_.find(id);
        if (it == waiting_.end()) return; // the address space has gone
        AddressSpace& to = *it->second.as;
        waiting_.erase(it);
        const u64 v = r.report ? value_[r.report] : r.payload;
        if (r.four_words) {
            const u64 w[2] = {v, r.time};
            to.Write(r.address, w, 16);
        } else {
            const u32 w = static_cast<u32>(r.high_word ? v >> 32 : v);
            to.Write(r.address, &w, 4);
        }
    });
    return {};
}

bool Counters::OnlySamples(const AddressSpace& as, u64 lo, u64 hi) const {
    bool any = false;
    for (const auto& [id, w] : waiting_) {
        if (w.as != &as || w.address >= hi || lo >= w.address + w.bytes) continue;
        if (!w.samples) return false;
        any = true;
    }
    return any;
}
bool Counters::ToCome(const AddressSpace& as, u64 address, u32 bytes, u64& value) const {
    for (auto it = waiting_.rbegin(); it != waiting_.rend(); ++it) {
        const Waiting& w = it->second;
        if (w.as != &as || w.address >= address + bytes || address >= w.address + w.bytes) continue;
        if (!w.known || w.address != address || (w.bytes == 4 && bytes > 4)) return false;
        value = w.value;
        return true;
    }
    return false;
}
bool Counters::Overlay(const AddressSpace& as, u64 address, u32 bytes, u8* out, u64 now, bool before, bool& samples) const {
    u64 n = 0;
    samples = false;
    for (const auto& [id, w] : waiting_) { // (the oldest first)
        if (w.as != &as || w.address >= address + bytes || address >= w.address + w.bytes) continue;
        if (!w.known && !w.samples) return false;
        if (!w.known) { ++n; samples = true; if (before) continue; }
        const u64 v[2] = {w.known ? w.value : n, w.time ? w.time : now};
        const u8* const from = reinterpret_cast<const u8*>(v);
        for (u32 k = 0; k < w.bytes && k < 16; ++k) if (w.address + k >= address && w.address + k < address + bytes) out[w.address + k - address] = from[k];
    }
    return true;
}
const char* Counters::What(const AddressSpace& as, u64 lo, u64 hi) const {
    for (const auto& [id, w] : waiting_) if (w.as == &as && w.address < hi && lo < w.address + w.bytes) return w.what;
    return "";
}
void Counters::Later(AddressSpace& as, u64 address, u32 bytes, std::function<void()> f, const u64* value) {
    const u64 id = next_id_++;
    waiting_[id] = {&as, address, bytes, value != nullptr, value ? *value : 0};
    if (on_waiting) on_waiting();
    dev_.AfterFlying([this, id, f = std::move(f)] {
        if (waiting_.erase(id)) f(); // (or the address space has gone)
    });
}

std::string Counters::Release(const ReportCall& r, AddressSpace& as) {
    const u64 w[2] = {r.payload, r.time};
    const u32 one = r.high_word ? 0 : static_cast<u32>(r.payload);
    return (r.four_words ? as.Write(r.address, w, 16) : as.Write(r.address, &one, 4)) ? std::string() : "a report at an unmapped GPU address";
}

std::string Counters::Clear(u32 report) {
    if (std::string e = Want(report); !e.empty()) return e;
    dev_.Defer([this, report] {
        value_[report] = 0;
        if (report == kSamples) value_[kSamples64] = 0;
        for (u32 k : {kZcull0, kZcull1, kZcull2, kZcull3}) value_[k] = 0;
    });
    return {};
}

std::string Counters::MakeRoom() {
    std::string why;
    if (next_ != kQueries) return {};
    if (!dev_.Flush(why)) return why;
    next_ = 0;
    return {};
}
std::string Counters::Prepare(bool samples, Queries& q) {
    if (!dev_.busy()) next_ = 0; // every query of an earlier batch has been read
    if (!(count_samples_ && samples) && !count_statistics_) return {};
    std::string why;
    if (std::string e = MakeRoom(); !e.empty()) return e;
    if (next_ == 0) samples_ready_ = statistics_ready_ = false;
    const bool reset_samples = count_samples_ && samples && !samples_ready_, reset_statistics = count_statistics_ && !statistics_ready_;
    if (reset_samples || reset_statistics) {
        const bool ok = dev_.As("counts of queries").Record([&](VkCommandBuffer cmd) {
            if (reset_samples) dev_.fn().vkCmdResetQueryPool(cmd, samples_, 0, kQueries);
            if (reset_statistics) dev_.fn().vkCmdResetQueryPool(cmd, statistics_, 0, kQueries);
        }, why);
        if (!ok) return why;
        samples_ready_ |= reset_samples;
        statistics_ready_ |= reset_statistics;
    }
    if (count_samples_ && samples) q.samples = static_cast<int>(next_);
    if (count_statistics_) q.statistics = static_cast<int>(next_);
    ++next_;
    return {};
}

u64 Counters::samples() const { return value_[kSamples64]; }
void Counters::Begin(VkCommandBuffer cmd, const Queries& q) const {
    if (q.samples >= 0) dev_.fn().vkCmdBeginQuery(cmd, samples_, static_cast<u32>(q.samples), VK_QUERY_CONTROL_PRECISE_BIT);
    if (q.statistics >= 0) dev_.fn().vkCmdBeginQuery(cmd, statistics_, static_cast<u32>(q.statistics), 0);
}
void Counters::End(VkCommandBuffer cmd, const Queries& q) const {
    if (q.samples >= 0) dev_.fn().vkCmdEndQuery(cmd, samples_, static_cast<u32>(q.samples));
    if (q.statistics >= 0) dev_.fn().vkCmdEndQuery(cmd, statistics_, static_cast<u32>(q.statistics));
}

void Counters::Recorded(const Queries& q) {
    if (q.samples < 0 && q.statistics < 0) return;
    dev_.Defer([this, q] {
        const Functions& f = dev_.fn();
        constexpr VkQueryResultFlags kFlags = VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT;
        if (q.samples >= 0) {
            u64 n = 0;
            if (f.vkGetQueryPoolResults(dev_.device(), samples_, static_cast<u32>(q.samples), 1, 8, &n, 8, kFlags) == VK_SUCCESS) {
                value_[kSamples] += n;
                value_[kSamples64] += n;
            }
        }
        if (q.statistics < 0) return;
        u64 got[10] = {}, s[10] = {};
        if (f.vkGetQueryPoolResults(dev_.device(), statistics_, static_cast<u32>(q.statistics), 1, sizeof got, got, sizeof got, kFlags) != VK_SUCCESS) return;
        for (u32 bit = 0, k = 0; bit < 10; ++bit) if (bits_ >> bit & 1) s[bit] = got[k++]; // results follow the order of the bits
        value_[kInputVertices] += q.exact_input ? q.vertices : s[0];
        value_[kInputPrimitives] += q.exact_input ? q.primitives : s[1];
        value_[kVertex] += s[2];
        value_[kGeometry] += s[3];
        value_[kGeometryPrimitives] += s[4];
        value_[kClipperIn] += s[5];
        value_[kClipperOut] += s[6];
        value_[kPrimitivesOut] += s[5]; // what leaves the last vertex stage goes to the clipper
        value_[kPixel] += s[7];
        value_[kControl] += s[8];
        value_[kEvaluation] += s[9];
        // the tessellator's primitives: the geometry program runs once for each, else they reach the clipper
        if (q.tess) value_[kTessPrimitives] += q.geometry ? s[3] : s[5];
    });
}

void Counters::AddFeedback(u64 written, u64 needed) {
    dev_.Defer([this, written, needed] {
        value_[kFeedbackWritten] += written;
        value_[kFeedbackNeeded] += needed;
        value_[kFeedbackShort] += needed - written;
        value_[kFeedbackShortTotal] += needed - written;
    });
}
void Counters::SetFeedbackBytes(u64 bytes) { dev_.Defer([this, bytes] { value_[kFeedbackBytes] = bytes; }); }

bool Counters::Pending(const AddressSpace& as, u64 lo, u64 hi) const {
    for (const auto& [id, w] : waiting_)
        if (w.as == &as && w.address < hi && lo < w.address + w.bytes) return true;
    return false;
}

void Counters::Forget(const AddressSpace& as) {
    for (auto it = waiting_.begin(); it != waiting_.end();) it = it->second.as == &as ? waiting_.erase(it) : std::next(it);
}

} // namespace nexus::gpu::vk
