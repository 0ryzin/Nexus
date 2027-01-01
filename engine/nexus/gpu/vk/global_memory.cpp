// SPDX-License-Identifier: GPL-3.0-or-later
// Guest global memory for shaders. Original NEXUS code; see global_memory.h.
#include "gpu/shader/ampere.h"
#include "gpu/vk/global_memory.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <set>
#include <tuple>

#include "common/host_alloc.h"
#include "common/host_stats.h"
#include "gpu/gpu.h"
#include "gpu/shader/global_bases.h"
#include "gpu/shader/spirv.h"

namespace nexus::gpu::vk {

namespace {
std::string Hex(u64 v) {
    char b[24];
    std::snprintf(b, sizeof b, "0x%llX", static_cast<unsigned long long>(v));
    return b;
}
constexpr u64 kLateStays = 200'000; // operations: some minutes
constexpr VkDeviceSize kScratchBytes = 64 * 1024;
using Entry = GuestMemoryView::Entry;

std::vector<PageTable::Run> RunsOf(const std::vector<Entry>& e) {
    std::vector<PageTable::Run> r;
    r.reserve(e.size());
    for (const Entry& x : e) r.push_back({x.base, x.size, x.host});
    return r;
}
} // namespace

// ---- the view --------------------------------------------------------------------------------

GuestMemoryView::~GuestMemoryView() { Reset(); }

void GuestMemoryView::Reset() {
    std::string why;
    dev_.Flush(why); // imports are released only when no recorded work can use them
    for (auto& [key, imp] : imports_) dev_.DestroyBuffer(imp.buf, imp.owner); // the memory is released before its owner
    imports_.clear();
    for (Import& i : leaving_) dev_.DestroyBuffer(i.buf, i.owner);
    leaving_.clear();
    wanted_.clear();
    dev_.DestroyBuffer(table_);
    dev_.DestroyBuffer(scratch_);
    as_ = nullptr;
    as_generation_ = 0;
    memory_generations_.clear();
    entries_.clear();
    prepared_ = nullptr;
    failed_.clear();
    ranges_ = 0;
}

GuestMemoryView::Stats GuestMemoryView::stats() const {
    Stats s;
    s.rebuilds = rebuilds_;
    s.ranges = ranges_;
    s.imports = imports_.size();
    for (const auto& [key, imp] : imports_) s.imported_bytes += imp.buf.size;
    return s;
}

const GuestMemoryView::Entry* GuestMemoryView::At(u64 gpu_addr, u64 size) const {
    auto it = std::upper_bound(entries_.begin(), entries_.end(), gpu_addr, [](u64 a, const Entry& e) { return a < e.base; });
    if (it == entries_.begin()) return nullptr;
    --it;
    const u64 off = gpu_addr - it->base;
    return off < it->size && size <= it->size - off ? &*it : nullptr;
}
bool GuestMemoryView::FindHost(u64 at, u64 size, VkBuffer& buffer, VkDeviceSize& offset) const {
    for (const auto& [key, imp] : imports_) {
        if (at < imp.buf.address || at + size > imp.buf.address + imp.buf.size) continue;
        buffer = imp.buf.buffer;
        offset = at - imp.buf.address;
        return true;
    }
    return false;
}
u64 GuestMemoryView::Find(u64 gpu_addr, u64 size) const {
    const Entry* const e = At(gpu_addr, size);
    return e ? e->host + (gpu_addr - e->base) : 0;
}
bool GuestMemoryView::Find(u64 gpu_addr, u64 size, VkBuffer& buffer, VkDeviceSize& offset) const {
    const Entry* const e = At(gpu_addr, size);
    if (!e) return false;
    buffer = e->buffer;
    offset = e->offset + (gpu_addr - e->base);
    return true;
}

void GuestMemoryView::Measure() {
    const auto now = Now();
    if (fixed_ || (budget_ && now - measured_ < std::chrono::milliseconds(500))) return;
    measured_ = now;
    when_.emplace_back(now, op_);
    while (when_.size() > 128) when_.pop_front();
    constexpr u64 GiB = u64{1} << 30;
    const u64 installed = pretend_.first ? pretend_.first : HostStats::Installed(), left = pretend_.first ? pretend_.second : HostStats::Free();
    budget_ = installed ? std::clamp<u64>(installed / 8 * 3, GiB, 12 * GiB) : 2 * GiB;
    const u64 little = std::min<u64>(installed / 10, 2 * GiB);
    const bool is_short = installed && left && left < little;
    takes_all_ = is_short ? 0 : std::min(budget_, installed ? std::clamp<u64>(installed / 5, GiB, 6 * GiB) : 2 * GiB);
    stays_ = !is_short ? std::chrono::milliseconds(0) : left < little / 2 ? std::chrono::milliseconds(4000) : std::chrono::milliseconds(15000);
    if (stays_.count()) { // (what is too old goes now)
        const u64 since = Since(stays_);
        if (std::any_of(wanted_.begin(), wanted_.end(), [since](const auto& w) { return w.second < since; })) changed_ = true;
    }
}
u64 GuestMemoryView::Since(std::chrono::milliseconds ago) const {
    const auto from = Now() - ago;
    u64 op = 0;
    for (const auto& [at, first] : when_) if (at <= from) op = first; else break;
    return op;
}
void GuestMemoryView::Touch(u64 gpu_addr, u64 size) {
    const u64 first = gpu_addr >> kStep, last = (gpu_addr + size - 1) >> kStep;
    if (first == last && first == touched_ && op_ == touched_op_) return;
    for (u64 k = first; k <= last; ++k) if (const auto it = wanted_.find(k); it != wanted_.end()) it->second = std::max(it->second, op_);
    touched_ = last;
    touched_op_ = op_;
}
void GuestMemoryView::BeginOperation() {
    prepared_ = nullptr;
    ++op_;
    if (!(op_ & 63)) Measure();
    for (Import& i : leaving_) {
        dev_.DestroyBuffer(i.buf, std::move(i.owner)); // (after the work so far) the memory is released, then the owner
    }
    leaving_.clear();
}
void GuestMemoryView::Want(const AddressSpace& as, u64 gpu_addr, u64 size) {
    if (!size) return;
    if (as_ != &as) { wanted_.clear(); as_ = &as; as_generation_ = 0; changed_ = true; }
    for (u64 k = gpu_addr >> kStep; k <= (gpu_addr + size - 1) >> kStep; ++k) {
        const auto [it, fresh] = wanted_.try_emplace(k, op_);
        if (!fresh) it->second = std::max(it->second, op_);
        changed_ |= fresh;
    }
}
u64 GuestMemoryView::Reach(AddressSpace& as, u64 gpu_addr, u64 size) {
    VkBuffer b;
    VkDeviceSize at;
    return Reach(as, gpu_addr, size, b, at) ? Find(gpu_addr, size) : 0;
}
bool GuestMemoryView::Reach(AddressSpace& as, u64 gpu_addr, u64 size, VkBuffer& buffer, VkDeviceSize& offset) {
    if (!Prepare(as).empty()) return false;
    if (Find(gpu_addr, size, buffer, offset)) { Touch(gpu_addr, size); return true; }
    Want(as, gpu_addr, size);
    return changed_ && Prepare(as).empty() && Find(gpu_addr, size, buffer, offset);
}
bool GuestMemoryView::Reach(AddressSpace& as, u64 gpu_addr, u64 size, std::vector<Piece>& out) {
    if (!Prepare(as).empty() || !size) return false;
    for (int turn = 0; turn < 2; ++turn) {
        const size_t before = out.size();
        u64 done = 0;
        while (done < size) {
            const Entry* const e = At(gpu_addr + done, 1);
            if (!e) {
                if (u64 base = 0; const auto* const m = as.Find(gpu_addr + done, &base)) {
                    // mapped for the card, but the game gave the memory behind it back: a hole too, as far as nothing is there
                    const u64 in = gpu_addr + done - base, n = std::min(m->size - in, size - done);
                    std::vector<HostRun> there;
                    if (m->memory->Registers() || !m->memory->HostRuns(m->cpu_addr + in, n, there)) break;
                    const u64 gap = there.empty() ? n : there[0].addr - (m->cpu_addr + in);
                    if (!gap) break; // (it is there, and not taken in yet)
                    done += gap;
                    continue;
                }
                const auto next = as.mappings().upper_bound(gpu_addr + done);
                done = next == as.mappings().end() ? size : std::min(size, next->first - gpu_addr);
                continue;
            }
            const u64 in = gpu_addr + done - e->base, n = std::min(e->size - in, size - done);
            out.push_back({e->buffer, e->offset + in, n, done});
            done += n;
        }
        if (done == size && out.size() > before) { Touch(gpu_addr, size); return true; }
        out.resize(before);
        if (turn) break;
        Want(as, gpu_addr, size);
        if (!changed_ || !Prepare(as).empty()) break;
    }
    return false;
}
void GuestMemoryView::LookForMisses(const AddressSpace& as) {
    const u64* const missed = reinterpret_cast<const u64*>(static_cast<const u8*>(scratch_.map) + shader::kMissesAt);
    for (u32 k = 0; k < shader::kMisses; ++k) {
        const u64 at = missed[k];
        if (!at || wanted_.count(at >> kStep) || !as.Find(at)) continue;
        Want(as, at, 1);
        wanted_[at >> kStep] = op_ + kLateStays; // (nobody else says that it is still used)
        ++late_;
    }
}

std::string GuestMemoryView::Prepare(AddressSpace& as) {
    if (prepared_ == &as && !changed_) return failed_;
    std::string why;
    if (!scratch_.buffer) {
        if (!dev_.CreateBuffer(kScratchBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, true, scratch_, why, true)) return why;
    }
    if (as_ == &as && !took_all_) LookForMisses(as);
    std::memset(static_cast<u8*>(scratch_.map) + shader::kMissesAt, 0, 8 * shader::kMisses);
    if (as_ != &as) Want(as, 0, 1);
    // the same address space, unchanged, with unchanged guest memories: the table stands
    bool same = !changed_ && as_ == &as && as_generation_ == as.generation() && (table_.buffer || !failed_.empty());
    if (same) {
        for (auto& [mem, gen] : memory_generations_) {
            const u64 now = mem->MapGeneration();
            if (now == gen) continue;
            // something was mapped or unmapped there: of what this address space maps?
            std::vector<std::pair<u64, u64>> where;
            same = mem->ChangedMaps(gen + 1, where);
            for (const auto& [at, m] : as.mappings()) {
                if (!same) break;
                if (m.memory.get() == mem) for (const auto& [lo, hi] : where) if (lo < m.cpu_addr + m.size && m.cpu_addr < hi) { same = false; break; }
            }
            if (!same) break;
            gen = now;
        }
    }
    if (same) { prepared_ = &as; return failed_; }
    // A new table: recorded work has read the old one when this one is copied over it, and what the old one named stays
    // until that work is done (ReleaseUnused).
    return Rebuild(as);
}

// A table that cannot be made is tried again when the address space changes, not for every draw; and what the last one
// used goes in either case (it kept memory that the game had given back).
std::string GuestMemoryView::Rebuild(AddressSpace& as) {
    ++rebuilds_;
    const u64 generation = as.generation();
    changed_ = false;
    failed_ = BuildTable(as);
    ReleaseUnused();
    as_ = &as;
    as_generation_ = generation;
    prepared_ = &as;
    return failed_;
}

void GuestMemoryView::ReleaseUnused() {
    for (auto it = imports_.begin(); it != imports_.end();) {
        if (it->second.used) { ++it; continue; }
        leaving_.push_back(std::move(it->second));
        it = imports_.erase(it);
    }
}

std::string GuestMemoryView::BuildTable(AddressSpace& as) {
    const Work::Timer timer(Work::Tables);
    entries_.clear();
    const Capabilities& caps = dev_.caps();
    // pieces: the largest multiple of the allocation alignment the device allocates at once
    u64 piece = std::min<u64>(caps.max_allocation ? caps.max_allocation : (u64{256} << 20), u64{256} << 20);
    piece &= ~(kHostAllocationAlign - 1);
    if (!piece) return "the device's maxMemoryAllocationSize is smaller than one host allocation unit";

    for (auto& [key, imp] : imports_) imp.used = false;
    left_out.clear();
    u64 refused = 0;
    memory_generations_.clear();
    std::vector<Entry> entries;
    // The parts of host allocations behind the mappings, in order of their places there.
    struct Part { const u8* alloc; u64 alloc_size, off, size, guest; std::shared_ptr<const void> owner; bool shared; };
    std::vector<Part> parts;
    std::vector<HostRun> runs;
    if (all_) {
        u64 mapped = 0;
        for (const auto& [at, m] : as.mappings()) if (!m.memory->Registers()) mapped += m.size;
        took_all_ = mapped <= (fixed_ ? budget_ : takes_all_) || !caps.direct_images; // (more than that: what is asked for, and what programs miss)
    }
    for (const auto& [gpu_base, m] : as.mappings()) {
        // the generation is read before the runs: a change while they are read rebuilds next time
        const GuestMemory* mem = m.memory.get();
        if (std::none_of(memory_generations_.begin(), memory_generations_.end(), [mem](const auto& p) { return p.first == mem; }))
            memory_generations_.push_back({mem, m.memory->MapGeneration()});
        runs.clear();
        if (m.memory->Registers()) continue; // (the Switch 2's page of syncpoints: every draw was refused because of it)
        if (!m.memory->HostRuns(m.cpu_addr, m.size, runs))
            return "global memory: the guest memory behind the GPU mapping at " + Hex(gpu_base) + " cannot be used in place";
        for (const HostRun& r : runs) {
            if (!r.alloc || reinterpret_cast<uintptr_t>(r.alloc) % kHostAllocationAlign || r.alloc_size % kHostAllocationAlign)
                return "global memory: a guest allocation behind the GPU mapping at " + Hex(gpu_base) + " is not aligned for import";
            u64 off = static_cast<u64>(r.host - r.alloc), left = r.size, guest = gpu_base + (r.addr - m.cpu_addr);
            for (u64 n; left; off += n, left -= n, guest += n) { // (one longer than a piece: in several, each of them in one piece)
                n = r.size > piece ? std::min(left, piece - off % piece) : left;
                if (!took_all_) { // the steps that are wanted, as long as they follow each other
                    const auto step_end = [&](u64 at) { return ((at >> kStep) + 1) << kStep; };
                    const bool want = wanted_.count(guest >> kStep) != 0;
                    u64 to = step_end(guest);
                    while (to < guest + n && (wanted_.count(to >> kStep) != 0) == want) to = step_end(to);
                    n = std::min(n, to - guest);
                    if (!want) continue;
                }
                parts.push_back({r.alloc, r.alloc_size, off, n, guest, r.owner ? r.owner : std::shared_ptr<const void>(m.memory), r.alloc_size <= kWhole});
            }
        }
    }
    if (!took_all_) { // more than the budget: the steps that were not asked for the longest go, a quarter more than they must
        u64 bytes = 0;
        for (const Part& p : parts) bytes += p.size;
        // (never what was asked for in the last two seconds: it would be asked for again, picture after picture)
        const u64 old = stays_.count() ? Since(stays_) : 0, recent = fixed_ ? op_ : Since(std::chrono::milliseconds(2000));
        const bool aged = old && std::any_of(wanted_.begin(), wanted_.end(), [old](const auto& w) { return w.second < old; });
        if (bytes > budget_ || aged) {
            std::unordered_map<u64, u64> of; // bytes of each step
            for (const Part& p : parts)
                for (u64 at = p.guest; at < p.guest + p.size;) {
                    const u64 to = std::min(((at >> kStep) + 1) << kStep, p.guest + p.size);
                    of[at >> kStep] += to - at;
                    at = to;
                }
            std::vector<std::pair<u64, u64>> age; // (last asked for, step)
            for (const auto& [step, op] : wanted_) if (op != op_ && (fixed_ || op < std::max(recent, old))) age.emplace_back(op, step);
            std::sort(age.begin(), age.end());
            const bool over = bytes > budget_;
            for (const auto& [op, step] : age) {
                if (over ? bytes <= budget_ / 4 * 3 && op >= old : op >= old) break;
                bytes -= std::min(bytes, of[step]);
                wanted_.erase(step);
                ++given_back_;
            }
            std::vector<Part> stay;
            for (const Part& p : parts)
                for (u64 at = p.guest; at < p.guest + p.size;) {
                    const bool is = wanted_.count(at >> kStep) != 0;
                    u64 to = ((at >> kStep) + 1) << kStep;
                    while (to < p.guest + p.size && (wanted_.count(to >> kStep) != 0) == is) to += u64{1} << kStep;
                    to = std::min(to, p.guest + p.size);
                    if (is) { Part q = p; q.off += at - p.guest; q.size = to - at; q.guest = at; stay.push_back(std::move(q)); }
                    at = to;
                }
            parts = std::move(stay);
            // pieces of which less than half stays go too, and what stays of them is taken in anew
            for (auto it = imports_.begin(); it != imports_.end();) {
                const auto& [alloc, start, size] = it->first;
                u64 stays = 0;
                for (const Part& p : parts) if (p.alloc == alloc) {
                    const u64 lo = std::max(p.off, start), hi = std::min(p.off + p.size, start + size);
                    if (lo < hi) stays += hi - lo;
                }
                if (stays && (size <= kWhole || stays * 2 >= size)) { ++it; continue; }
                leaving_.push_back(std::move(it->second));
                it = imports_.erase(it);
            }
        }
    }
    std::sort(parts.begin(), parts.end(), [](const Part& a, const Part& b) { return std::tie(a.alloc, a.off) < std::tie(b.alloc, b.off); });
    // Never much more than the budget, whatever one operation asks for: the rest reads zeros there, and is told.
    u64 held = 0;
    for (const auto& [key, imp] : imports_) held += imp.buf.size;
    const u64 limit = budget_ + budget_ / 2;
    bool cleared = false;
    // Only what is mapped is taken in, in steps of `grain_`: a driver keeps all that it takes in the computer's memory, used or not,
    // and most of a game's heap is not for the graphics card. Small allocations go whole (many blocks share one).
    const auto wanted = [&](const Part& p) {
        if (p.shared) return std::pair{u64{0}, p.alloc_size};
        const u64 from = p.off / grain_ * grain_;
        return std::pair{from, std::min((p.off + p.size + grain_ - 1) / grain_ * grain_, p.alloc_size) - from};
    };
    const auto holder = [&](const Part& p) { // the piece that has all of it
        for (auto it = imports_.upper_bound({p.alloc, p.off, ~u64{0}}); it != imports_.begin();) {
            --it;
            const auto& [alloc, start, size] = it->first;
            if (alloc != p.alloc) break;
            if (p.off + p.size <= start + size) return it;
        }
        return imports_.end();
    };
    for (size_t k = 0; k < parts.size();) {
        auto it = holder(parts[k]);
        if (it == imports_.end()) { // take it in, with those after it that touch and are not held either
            const Part& first = parts[k];
            auto [from, size] = wanted(first);
            if (size > piece) { // (the steps made a part of nearly a piece longer than one)
                from = first.off / kHostAllocationAlign * kHostAllocationAlign;
                size = HostAllocationSize(first.off + first.size) - from;
            }
            for (size_t n = k + 1; n < parts.size() && parts[n].alloc == first.alloc; ++n) {
                const auto [f, z] = wanted(parts[n]);
                if (f > from + size || f + z > from + piece || holder(parts[n]) != imports_.end()) break;
                size = std::max(size, f + z - from);
            }
            Import made;
            std::string why;
            if (held + size > limit && !cleared) { // (what no part is in any more does not count)
                cleared = true;
                for (const Part& p : parts) if (const auto h = holder(p); h != imports_.end()) h->second.used = true;
                ReleaseUnused();
                held = 0;
                for (const auto& [key, imp] : imports_) held += imp.buf.size;
            }
            if (held + size > limit) {
                refused += first.size;
                left_out = "the limit for a computer with this much memory";
                ++k;
                continue;
            }
            if (!dev_.ImportHost(const_cast<u8*>(first.alloc) + from, size, made.buf, why)) {
                if (imports_.empty()) return "global memory: importing guest memory: " + why;
                refused += first.size; // (the rest still works)
                left_out = why;
                ++k;
                continue;
            }
            held += size;
            made.owner = first.owner;
            it = imports_.emplace(std::tuple{first.alloc, from, size}, std::move(made)).first;
        }
        it->second.used = true;
        const Part& p = parts[k++];
        const Device::Buffer& b = it->second.buf;
        const u64 at = p.off - std::get<1>(it->first);
        entries.push_back({p.guest, p.size, b.address + at, b.buffer, at});
    }
    if (imports_.size() > kMostImports && grain_ < kWhole) { // (drivers often allow 4096 allocations in all)
        grain_ = kWhole;
        for (auto& [key, imp] : imports_) imp.used = false;
        ReleaseUnused();
        return BuildTable(as);
    }
    // Mappings that follow each other here and in the import are one range: a shorter table, and one buffer for what lies across them.
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.base < b.base; });
    size_t kept = 0;
    for (size_t k = 1; k < entries.size(); ++k) {
        Entry& e = entries[kept];
        const Entry& n = entries[k];
        if (n.base == e.base + e.size && n.buffer == e.buffer && n.offset == e.offset + e.size) e.size += n.size;
        else entries[++kept] = n;
    }
    if (!entries.empty()) entries.resize(kept + 1);
    if (refused) left_out = "global memory: programs read zeros in " + std::to_string(refused >> 20) + " MiB that the Vulkan device does not take in (" + left_out + "; " + std::to_string(imports_.size()) + " pieces it took)";
    pages_.Set(scratch_.address, RunsOf(entries));
    std::string why;
    if (table_.size < pages_.bytes()) {
        dev_.DestroyBuffer(table_);
        // the device's own memory: every access of every thread looks a page up there
        if (!dev_.CreateBuffer(pages_.bytes() + pages_.bytes() / 2, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false, table_, why)) return why;
        pages_.AllChanged();
    }
    if (const std::vector<PageTable::Part> parts = pages_.Changed(); !parts.empty()) {
        u64 bytes = 0;
        for (const PageTable::Part& p : parts) bytes += p.size;
        Device::Buffer staging;
        if (!dev_.Transient(bytes, 16, staging, why)) { pages_.AllChanged(); return why; }
        std::vector<VkBufferCopy> copies;
        u64 at = 0;
        for (const PageTable::Part& p : parts) {
            std::memcpy(static_cast<u8*>(staging.map) + at, pages_.data() + p.at, p.size);
            copies.push_back({staging.offset + at, p.at, p.size});
            at += p.size;
        }
        if (!dev_.As("the table of memory").Record([&](VkCommandBuffer cmd) {
                const Functions& f = dev_.fn(); // (programs that run still read the table as it was)
                f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 0, nullptr);
                f.vkCmdCopyBuffer(cmd, staging.buffer, table_.buffer, static_cast<u32>(copies.size()), copies.data());
                VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                f.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
            }, why)) { pages_.AllChanged(); return "global memory: " + why; }
    }
    ranges_ = entries.size();
    entries_ = std::move(entries);
    return {};
}

// ---- one operation ---------------------------------------------------------------------------

// A buffer can lie across mappings that follow each other (a large one that grew, or memory given in pages). (Only the first of them
// counted at first: what programs wrote into the others was neither waited for nor seen by the copies made of it.)
u64 GlobalWindows::Reached(const AddressSpace& as, u64 addr, u64 size) {
    u64 end = addr;
    while (end < addr + size) {
        u64 base = 0;
        const AddressSpace::Mapping* const m = as.Find(end, &base);
        if (!m) break;
        end = base + m->size;
    }
    return std::min(end - addr, size);
}
void GlobalWindows::AddRanges(const AddressSpace& as, u64 addr, u64 size) {
    for (u64 at = addr; at < addr + size;) {
        u64 base = 0;
        const AddressSpace::Mapping* const m = as.Find(at, &base);
        if (!m) break;
        ranges_.push_back({base, m->size, {}});
        at = base + m->size;
    }
}
static constexpr u64 kUnknownEnd = u64{4} << 20; // how far behind its pointer a buffer without a known end is taken to go, past its mapping

std::string GlobalWindows::Add(const shader::CompiledShader& sh, const ConstantBufferBinding* cbufs, AddressSpace& as) {
    if (!sh.uses_global) return {};
    used_ = true;
    writes_ |= sh.global_writes;
    if (view_ && !sh.global_unresolved.empty()) { reach_all_ = true; }
    if (view_ && sh.global_stores_anywhere) notify_all_ = true; // every mapping is told
    for (auto [slot, off] : sh.global_bases) {
        constexpr u32 kDescriptor = shader::GlobalBases::kDescriptor, kTable = shader::GlobalBases::kTable;
        if (slot < kDescriptor && slot >= kTable) { AddTable(sh, cbufs[slot - kTable], slot, off, as); continue; }
        const ConstantBufferBinding& cb = cbufs[slot % kDescriptor];
        u64 addr = 0, mbase = 0;
        const bool readable = cb.valid && u64{off} + 8 <= cb.size && cb.Read(as, off, &addr, 8);
        u32 bytes = 0; // that a descriptor covers
        if (slot >= kDescriptor) { bytes = static_cast<u32>(std::min<u64>(addr >> 45 << 4, 0x10000)); addr = (addr & ((u64{1} << 45) - 1)) << 4; }
        const AddressSpace::Mapping* m = readable ? as.Find(addr, &mbase) : nullptr;
        if (view_) { // only for the notification: any address works through the view
            const bool write = sh.global_written.count({slot, off}) != 0;
            if (!m) continue; // a buffer that the program names and the game left empty
            Reach r{mbase, std::max(m->size, addr - mbase + Reached(as, addr, kUnknownEnd)), write, true, addr};
            if (bytes && Reached(as, addr, bytes) == bytes) r = {addr, bytes, write};
            else if (u64 next = 0; (slot == 0 || slot == shader::kRootTableSlot) && off % 16 == 0 && u64{off} + 16 <= cb.size && cb.Read(as, off + 8, &next, 8)) {
                const u32 size = static_cast<u32>(next); // (or another pointer beside it, as the Switch 2's programs have them)
                if (size && Reached(as, addr, size) == size && (next >> 32 ? !as.Find(next, nullptr) : slot == 0 || size <= 256u << 20)) r = {addr, size, write};
            } else if (u32 size = 0; slot == 0 && off % 16 == 0 && u64{off} + 12 <= cb.size && cb.Read(as, off + 8, &size, 4) && size && Reached(as, addr, size) == size) r = {addr, size, write};
            if (write) AddRanges(as, r.address, r.size);
            r.sized = !r.rows;
            r.base = {slot, off};
            r.shader = &sh;
            reach_.push_back(r);
            continue;
        }
        if (!m) continue; // a buffer that the program names and the game left empty: what is read there goes to scratch memory of zeros
        AddRanges(as, mbase, m->size); // the whole mapping: accesses before and after the pointer (not the next one: copies of all of these are written back)
    }
    return {};
}

// An array of storage buffers in a constant buffer: all that its elements can be. What is no address with a size that is there is
// something else that lies in the same constant buffer.
void GlobalWindows::AddTable(const shader::CompiledShader& sh, const ConstantBufferBinding& cb, u32 slot, u32 off, AddressSpace& as) {
    const bool write = sh.global_written.count({slot, off}) != 0;
    std::vector<u8> words(cb.valid ? std::min<u64>(cb.size, 0x10000) : 0);
    if (words.empty() || !cb.Read(as, 0, words.data(), words.size())) return;
    std::set<std::pair<u64, u32>> once;
    for (u64 at = off & 15; at + 12 <= words.size(); at += 16) {
        u64 addr = 0;
        u32 size = 0;
        std::memcpy(&addr, &words[at], 8);
        std::memcpy(&size, &words[at + 8], 4);
        if (!addr || (addr & 3) || !size || addr >> 48 || !once.insert({addr, size}).second || !as.Find(addr)) continue;
        if (Reached(as, addr, size) != size) continue;
        Reach r{addr, size, write};
        r.sized = true;
        if (write) AddRanges(as, addr, size);
        reach_.push_back(r);
    }
}

std::string GlobalWindows::AddImages(const shader::CompiledShader& sh, const std::vector<u32>& records, AddressSpace& as) {
    for (u32 k : sh.global_images) {
        const u32* w = &records.at(size_t{k} * shader::ir::kImageWords);
        if (!w[shader::ir::ImgWidth]) continue; // no image
        const u64 addr = u64{w[shader::ir::ImgAddrLo]} | u64{w[shader::ir::ImgAddrHi]} << 32;
        u64 base = 0;
        const AddressSpace::Mapping* m = as.Find(addr, &base);
        if (!m) continue; // (as a buffer that is not there)
        const bool write = sh.global_images_written.count(k) != 0;
        u64 size = u64{w[shader::ir::ImgWidth]} * 16; // a buffer: at most 16 bytes an element
        if (w[shader::ir::ImgSliceBytes]) {
            const u64 slice = w[shader::ir::ImgSliceBytes], layers = std::max(w[shader::ir::ImgLayers], 1u);
            size = w[shader::ir::ImgLayerBytes] && layers > 1 ? std::max<u64>(w[shader::ir::ImgLayerBytes], slice) * layers : slice * layers;
        } else if (w[shader::ir::ImgStride]) {
            size = u64{w[shader::ir::ImgStride]} * w[shader::ir::ImgHeight];
        }
        size = Reached(as, addr, size);
        if (write || !view_) AddRanges(as, addr, size);
        reach_.push_back({addr, size, write});
    }
    return {};
}

std::string GlobalWindows::Create(AddressSpace& as) {
    if (!used_) return {};
    if (view_) {
        for (const Reach& r : reach_) { // (a pointer to something in a very large mapping: what is around it)
            constexpr u64 kAround = u64{192} << 20;
            if (!r.rows || r.size <= 2 * kAround) { view_->Want(as, r.address, r.size); continue; }
            const u64 lo = std::max(r.address, r.at - std::min(r.at, kAround / 4)), hi = std::min(r.address + r.size, r.at + kAround);
            view_->Want(as, lo, hi - lo);
        }
        if (notify_all_ && reach_all_) view_->WantAll(program_ ? program_ : 1);
        return view_->Prepare(as);
    }
    std::sort(ranges_.begin(), ranges_.end(), [](const Range& a, const Range& b) { return a.base < b.base; });
    std::vector<Range> merged; // mappings do not overlap: equal ones are merged
    for (const Range& r : ranges_)
        if (merged.empty() || r.base >= merged.back().base + merged.back().size) merged.push_back(r);
    ranges_.swap(merged);
    std::string why;
    const u64 max = dev_.caps().max_allocation;
    for (const Range& r : ranges_)
        if (max && r.size > max)
            return "global memory: the GPU mapping at " + Hex(r.base) + " is " + std::to_string(r.size) + " bytes, more than the device's maxMemoryAllocationSize (" +
                   std::to_string(max) + "), and the device cannot use guest memory in place (VK_EXT_external_memory_host)";
    if (!dev_.CreateBuffer(kScratchBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, true, scratch_, why)) return why;
    std::memset(scratch_.map, 0, scratch_.size);
    std::vector<Entry> entries;
    for (Range& r : ranges_) {
        if (!dev_.CreateBuffer(r.size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, true, r.buf, why, true))
            return "global memory: a copy of the " + std::to_string(r.size) + "-byte GPU mapping at " + Hex(r.base) + ": " + why;
        if (!as.Read(r.base, r.buf.map, r.size)) return "a global memory buffer is in unmapped GPU memory";
        entries.push_back({r.base, r.size, r.buf.address});
    }
    PageTable pages;
    pages.Set(scratch_.address, RunsOf(entries));
    if (!dev_.CreateBuffer(pages.bytes(), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true, table_, why)) return why;
    std::memcpy(table_.map, pages.data(), pages.bytes());
    return {};
}

std::string GlobalWindows::WriteBack(AddressSpace& as) const {
    if (!writes_) return {};
    if (view_) { // the data is in guest memory once the batch has run; observers (such as a code cache) are told then
        std::vector<std::tuple<std::shared_ptr<GuestMemory>, u64, u64>> told;
        auto tell = [&told](const AddressSpace::Mapping& m) { told.emplace_back(m.memory, m.cpu_addr, m.size); };
        if (notify_all_) {
            for (const auto& [base, m] : as.mappings()) tell(m);
        } else {
            for (const Range& r : ranges_)
                if (const AddressSpace::Mapping* m = as.Find(r.base)) tell(*m); // (each a mapping: AddRanges)
        }
        dev_.Defer([told = std::move(told)] { for (const auto& [mem, addr, n] : told) mem->NotifyDeviceWrite(addr, n); });
        return {};
    }
    std::string why; // the copies are read back: the recorded work must have run
    if (!dev_.Flush(why)) return "global memory: " + why;
    for (const Range& r : ranges_)
        if (!as.Write(r.base, r.buf.map, r.size)) return "a global memory buffer could not be written back";
    return {};
}

void GlobalWindows::Destroy() {
    dev_.DestroyBuffer(table_);
    dev_.DestroyBuffer(scratch_);
    for (Range& r : ranges_) dev_.DestroyBuffer(r.buf);
    ranges_.clear();
}

} // namespace nexus::gpu::vk
