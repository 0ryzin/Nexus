// SPDX-License-Identifier: GPL-3.0-or-later
// The libnx nvidia driver calls deko3d makes (libnx nx/source/nvidia, whose interfaces these are),
// carried out on NEXUS's GPU model: nvmap objects over this process's memory, GPU address spaces,
// channels whose GPFIFO entries go to the command processor, and syncpoint fences. A host test
// harness: the guest path (nvdrv ioctls from guest code) is tested by test_ipc. Original NEXUS code.
#include "host_nv.h"

#include <algorithm>
#include <switch.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <vector>

using nexus::GuestMemory;
using nexus::HostRun;
using nexus::MemFault;
namespace ng = nexus::gpu;

namespace {
// Guest addresses are host addresses, inside one allocation.
class Arena final : public GuestMemory {
public:
    explicit Arena(size_t n) : size_(nexus::HostAllocationSize(n)), bytes_(nexus::AllocateHost(n)), base_(reinterpret_cast<u64>(bytes_.get())) {}
    MemFault Read(u64 a, void* d, size_t n, nexus::Access) override {
        if (!In(a, n)) return MemFault::Unmapped;
        std::memcpy(d, reinterpret_cast<const void*>(a), n);
        return MemFault::None;
    }
    MemFault Write(u64 a, const void* s, size_t n) override {
        if (!In(a, n)) return MemFault::Unmapped;
        std::memcpy(reinterpret_cast<void*>(a), s, n);
        return MemFault::None;
    }
    bool HostRuns(u64 a, u64 n, std::vector<HostRun>& out) override {
        const u64 lo = std::max(a, base_), hi = std::min(a + n, base_ + size_);
        if (lo < hi) out.push_back({lo, hi - lo, reinterpret_cast<nexus::u8*>(lo), bytes_.get(), size_, nullptr});
        return true;
    }
    u64 MapGeneration() const override { return generation_; }
    void* Take(size_t n, size_t align) {
        used_ = (used_ + align - 1) & ~(align - 1);
        if (used_ + n > size_) return nullptr;
        void* p = bytes_.get() + used_;
        used_ += n;
        return p;
    }

private:
    bool In(u64 a, size_t n) const { return a >= base_ && n <= size_ && a - base_ <= size_ - n; }
    size_t size_;
    nexus::HostAllocation bytes_;
    u64 base_;
    size_t used_ = 0;
    u64 generation_ = nexus::NextMapGeneration();
};

struct State {
    ng::Gpu* gpu = nullptr;
    std::shared_ptr<Arena> arena;
    std::map<u32, std::shared_ptr<ng::AddressSpace>> spaces;
    struct Map { void* p; u32 size; };
    std::map<u32, Map> maps;
    std::vector<std::unique_ptr<ng::Channel>> channels;
    u32 next = 1;
} g;

constexpr Result kFail = MAKERESULT(Module_LibnxNvidia, LibnxNvidiaError_Unknown);
constexpr Result kTimeout = MAKERESULT(Module_LibnxNvidia, LibnxNvidiaError_Timeout);
} // namespace

namespace host_nv {
void Start(ng::Gpu& gpu, size_t bytes) {
    g = State{};
    g.gpu = &gpu;
    g.arena = std::make_shared<Arena>(bytes);
}
void* Allocate(size_t size, size_t align) { return g.arena->Take(size, align ? align : 16); }
void Stop() { g = State{}; }
} // namespace host_nv

extern "C" {
u32 __nx_applet_exit_mode;
void mutexLock(Mutex*) {}   // the test is single threaded
void mutexUnlock(Mutex*) {}
u64 armGetSystemTick(void) { return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); }
u64 armTicksToNs(u64 t) { return t; }
void armDCacheFlush(void*, size_t) {}
void diagAbortWithResult(Result r) { std::printf("deko3d aborted: result 0x%X\n", r); std::fflush(stdout); std::abort(); }

Result nvInitialize(void) { return 0; }
void nvExit(void) {}
Result nvGpuInit(void) { return 0; }
void nvGpuExit(void) {}
Result nvFenceInit(void) { return 0; }
void nvFenceExit(void) {}
Result nvMapInit(void) { return 0; }
void nvMapExit(void) {}

const nvioctl_gpu_characteristics* nvGpuGetCharacteristics(void) {
    static const nvioctl_gpu_characteristics c = [] { // the values in libnx's ioctl.h comments
        nvioctl_gpu_characteristics x{};
        x.arch = 0x120; x.impl = 0xB; x.rev = 0xA1; x.num_gpc = 1; x.num_tpc_per_gpc = 2;
        x.big_page_size = 0x20000; x.sm_arch_sm_version = x.sm_arch_spa_version = 0x503; x.sm_arch_warp_count = 0x80;
        return x;
    }();
    return &c;
}
u32 nvGpuGetZcullCtxSize(void) { return 0x1000; }
const nvioctl_zcull_info* nvGpuGetZcullInfo(void) {
    static const nvioctl_zcull_info z{0x20, 0x20, 0x400, 0x800, 0x20, 0x20, 0xC0, 0x20, 0x40, 0x10};
    return &z;
}
Result nvGpuGetTimestamp(u64* ts) { *ts = g.gpu->clock_ns ? g.gpu->clock_ns() : 0; return 0; }

Result nvMapCreate(NvMap* m, void* cpu, u32 size, u32, NvKind kind, bool cached) {
    *m = {};
    m->handle = m->id = g.next++;
    m->size = size;
    m->cpu_addr = cpu;
    m->kind = kind;
    m->has_init = true;
    m->is_cpu_cacheable = cached;
    g.maps[m->handle] = {cpu, size};
    return 0;
}
void nvMapClose(NvMap* m) { g.maps.erase(m->handle); *m = {}; }

Result nvAddressSpaceCreate(NvAddressSpace* a, u32 page_size) {
    a->fd = g.next++;
    a->page_size = page_size;
    a->has_init = true;
    auto as = std::make_shared<ng::AddressSpace>();
    if (!as->Configure(page_size, 0x4000000, u64{1} << 34, u64{1} << 40)) return kFail;
    g.spaces[a->fd] = as;
    return 0;
}
void nvAddressSpaceClose(NvAddressSpace* a) { if (a->has_init) g.spaces.erase(a->fd); a->has_init = false; }
Result nvAddressSpaceAlloc(NvAddressSpace* a, bool, u64 size, iova_t* out) {
    // (the segment deko3d reserves for code is aligned to its own size, 4 GiB, as libnx's caller expects)
    *out = g.spaces.at(a->fd)->Reserve(size, a->page_size, size, false, 0);
    return *out ? 0 : kFail;
}
Result nvAddressSpaceFree(NvAddressSpace* a, iova_t at, u64 size) { return g.spaces.at(a->fd)->Unreserve(at, size) ? 0 : kFail; }
Result nvAddressSpaceMap(NvAddressSpace* a, u32 handle, bool, NvKind kind, iova_t* out) {
    const auto& m = g.maps.at(handle);
    *out = g.spaces.at(a->fd)->Map(g.arena, reinterpret_cast<u64>(m.p), m.size, a->page_size, kind, false, 0);
    return *out ? 0 : kFail;
}
Result nvAddressSpaceMapFixed(NvAddressSpace* a, u32 handle, bool, NvKind kind, iova_t at) {
    const auto& m = g.maps.at(handle);
    return g.spaces.at(a->fd)->Map(g.arena, reinterpret_cast<u64>(m.p), m.size, a->page_size, kind, true, at) ? 0 : kFail;
}
Result nvAddressSpaceModify(NvAddressSpace*, iova_t, u64, u64, NvKind) { return 0; } // the kind selects compression, which NEXUS has no model of
Result nvAddressSpaceUnmap(NvAddressSpace* a, iova_t at) { return g.spaces.at(a->fd)->Unmap(at) ? 0 : kFail; }

Result nvGpuChannelCreate(NvGpuChannel* c, NvAddressSpace* as, NvChannelPriority) {
    std::memset(c, 0, sizeof *c);
    auto ch = std::make_unique<ng::Channel>();
    ch->address_space = g.spaces.at(as->fd);
    ch->classes = {0xB197, 0xB1C0, 0xB06F, 0x902D, 0xA140, 0xB0B5};
    ch->syncpoint = g.gpu->syncpoints.Allocate();
    ch->gpfifo_entries = GPFIFO_QUEUE_SIZE;
    g.gpu->AddChannel(ch.get());
    c->host = ch.get();
    c->fence.id = ch->syncpoint;
    c->fence.value = g.gpu->syncpoints.Value(ch->syncpoint);
    g.channels.push_back(std::move(ch));
    return 0;
}
void nvGpuChannelClose(NvGpuChannel* c) {
    for (auto it = g.channels.begin(); it != g.channels.end(); ++it)
        if (it->get() == c->host) { g.gpu->RemoveChannel(it->get()); g.gpu->syncpoints.Free((*it)->syncpoint); g.channels.erase(it); break; }
    c->host = nullptr;
}
Result nvGpuChannelZcullBind(NvGpuChannel*, iova_t) { return 0; }
Result nvGpuChannelAppendEntry(NvGpuChannel* c, iova_t start, size_t num_cmds, u32 flags, u32 threshold) {
    if (c->num_entries >= GPFIFO_QUEUE_SIZE - threshold)
        if (const Result r = nvGpuChannelKickoff(c); R_FAILED(r)) return r;
    nvioctl_gpfifo_entry& e = c->entries[c->num_entries++];
    e.desc = start;
    e.desc32[1] |= flags | static_cast<u32>(num_cmds << 10);
    return 0;
}
Result nvGpuChannelKickoff(NvGpuChannel* c) {
    if (!c->num_entries) return 0;
    std::vector<ng::GpfifoEntry> v(c->num_entries);
    for (u32 i = 0; i < c->num_entries; ++i) v[i].raw = c->entries[i].desc;
    c->num_entries = 0;
    c->fence.value += c->fence_incr;
    g.gpu->syncpoints.ReserveIncrements(c->fence.id, c->fence_incr);
    c->fence_incr = 0;
    std::string gap;
    const bool ok = g.gpu->Submit(*static_cast<ng::Channel*>(c->host), v, false, gap) && g.gpu->Run(gap);
    if (!ok || !gap.empty()) {
        if (gap.empty()) gap = "submission failed";
        // the channel is stopped for good, and deko3d would wait on it
        std::printf("FAIL NEXUS stopped the channel: %s\n", gap.c_str());
        std::fflush(stdout);
        std::_Exit(1);
    }
    return 0; // as on the console, errors reach the caller through the error notifier
}
Result nvGpuChannelGetErrorNotification(NvGpuChannel* c, NvNotification* n) {
    *n = {};
    if (static_cast<ng::Channel*>(c->host)->error.empty()) return kFail;
    n->status = 0xFFFF;
    return 0;
}
Result nvGpuChannelGetErrorInfo(NvGpuChannel*, NvError*) { return kFail; }

Result nvFenceWait(NvFence* f, s32) {
    return g.gpu->syncpoints.FenceReached({f->id, f->value}) ? 0 : kTimeout; // work runs at submission
}
Result nvMultiFenceWait(NvMultiFence* f, s32 t) {
    for (u32 i = 0; i < f->num_fences; ++i)
        if (const Result r = nvFenceWait(&f->fences[i], t); R_FAILED(r)) return r;
    return 0;
}
}
