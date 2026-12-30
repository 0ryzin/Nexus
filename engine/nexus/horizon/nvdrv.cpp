// SPDX-License-Identifier: GPL-3.0-or-later
// "nvdrv" and "nvdrv:a" (nns::nvdrv::INvDrvServices): the Tegra X1 GPU driver interface. Original
// NEXUS code written from switchbrew's "NV services" page (commands, ioctl numbers, structure
// layouts, NvError codes, documented values) and checked against libnx's client code (nv.c and
// nvidia/ioctl/*.c, ISC) by tests/test_nv.c.
//
// Commands: 0 Open(path in an A buffer) -> (fd, NvError); 1 Ioctl(fd, request) with HipcAutoSelect
// in/out buffers -> NvError; 2 Close(fd); 3 Initialize(transfer memory size; process and transfer
// memory handles); 4 QueryEvent(fd, event id) -> event; 8 SetAruid(aruid, PID); 11 Ioctl2 (an extra
// input buffer); 12 Ioctl3 (an extra output buffer); 13 SetGraphicsFirmwareMemoryMarginEnabled.
//
// An ioctl request is nr (bits 7-0), type (15-8), size (29-16) and direction (31-30: 1 the client
// writes the argument, 2 it reads it back). Devices: /dev/nvmap (buffers of process memory),
// /dev/nvhost-as-gpu (GPU address spaces), /dev/nvhost-ctrl (syncpoints and their events),
// /dev/nvhost-ctrl-gpu (GPU information), /dev/nvhost-gpu (channels). Anything else, and any ioctl
// or behaviour switchbrew does not document, is a NEXUS gap: the client stops with it named.
//
// NEXUS choices where switchbrew gives no value (each is visible to the guest only as an opaque
// number or as the result of a misuse): file descriptors start at 1; nvmap handles start at 1 and an
// object's id is its handle; misuse with no documented result (an unknown fd or handle, a bad
// range) returns BadValue (11); the default GPU address-space layout is gpu.cpp's.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "gpu/gpu.h"
#include "horizon/services.h"
#include "horizon/table_service.h"
#include "kernel/kernel.h"
#include "video/host1x.h"

namespace nexus::horizon {

namespace {

using kernel::CmifContext;
using kernel::HandlerStatus;

enum NvError : u32 {
    NvSuccess = 0, NvNotImplemented = 1, NvNotSupported = 2, NvNotInitialized = 3, NvBadParameter = 4, NvTimeout = 5, NvConfigVarNotFound = 0x30006,
    NvInsufficientMemory = 6, NvInvalidState = 8, NvInvalidAddress = 9, NvInvalidSize = 10, NvBadValue = 11,
    NvAlreadyAllocated = 13, NvBusy = 14, NvSharedMemoryTooSmall = 0x1000,
};

using gpu::NvMapObject;

constexpr u32 kEventSlots = 64; // nvhost-ctrl event slots 0x00-0x3F (switchbrew)

struct CtrlEvent {
    bool registered = false;
    std::shared_ptr<kernel::ReadableEvent> event;
    bool armed = false;
    u32 syncpoint = 0, threshold = 0;
};

using CtrlEvents = std::array<CtrlEvent, kEventSlots>;

// State one application's nvdrv sessions share.
struct NvState {
    std::shared_ptr<gpu::Gpu> gpu;
    bool thread = false; // the GPU's work runs on a thread of its own (HostConfig::gpu_thread)
    kernel::Kernel* kernel = nullptr;
    // The slots of each open /dev/nvhost-ctrl. A program opens it more than once (the graphics library, a film
    // player), and each counts its slots from 0: shared, one takes the slot in which the other waits.
    std::vector<std::weak_ptr<CtrlEvents>> events;
    bool initialized = false;
    bool firmware_margin = false;
    struct Zbc { u32 color_ds[4], color_l2[4], depth, format, type; };
    std::vector<Zbc> zbc;
    std::shared_ptr<video::Host1x> host1x; // the video engines, once a channel of theirs is open
};

// One ioctl as a device sees it.
struct Io {
    CmifContext& c;
    u32 nr, type, size, dir;
    std::vector<u8> arg;       // the argument (size bytes): read from the client, written back
    std::vector<u8> extra_in;  // Ioctl2's extra input
    std::vector<u8> extra_out; // Ioctl3's extra output (size the client gave)
    std::string gap;
    template <typename T> T Get(size_t off) const { T v{}; if (off + sizeof(T) <= arg.size()) std::memcpy(&v, arg.data() + off, sizeof(T)); return v; }
    template <typename T> void Put(size_t off, T v) { if (off + sizeof(T) <= arg.size()) std::memcpy(arg.data() + off, &v, sizeof(T)); }
    bool Need(size_t n) const { return arg.size() >= n; }
};
// An ioctl result: an NvError, or a NEXUS gap (gap text in Io).
constexpr u32 kGap = 0xFFFFFFFFu;
u32 Gap(Io& io, std::string what) { io.gap = std::move(what); return kGap; }

// The GPU's lock for one ioctl. The graphics thread can have it for long (a pipeline is made, the card is waited for), and to wait for
// that with the kernel's lock stopped every core: up to 1.7 s, 4.4 s in three minutes of a game. So the wait is outside of it. Nothing
// is held on the way back in: another core that has the kernel's lock may want the GPU's.
class Turn {
public:
    Turn(gpu::Gpu& g, CmifContext& c) : l_(g.LockOfThread()) {
        if (!l_ || l_->Try()) return;
        l_->Ask();
        for (int n = 0;; ++n) {
            if (n == 20) { l_->Take(); break; }
            c.kernel.Outside(c.client_thread, [this] { l_->Take(); l_->Give(); });
            if (l_->Try()) break;
        }
        l_->Unask();
    }
    ~Turn() { if (l_) l_->Give(); }
    Turn(const Turn&) = delete;
    Turn& operator=(const Turn&) = delete;

private:
    gpu::WorkLock* l_;
};

class Device {
public:
    virtual ~Device() = default;
    virtual const char* Path() const = 0;
    virtual u32 Ioctl(Io& io) = 0;
    // QueryEvent for this device; null with a gap when the event id is not one NEXUS implements.
    virtual std::shared_ptr<kernel::ReadableEvent> Event(u32 id, u32& error, std::string& gap) {
        (void)id; (void)error;
        gap = std::string("QueryEvent on ") + Path();
        return nullptr;
    }
};
using DevicePtr = std::shared_ptr<Device>;

std::string IoName(const Io& io) {
    char b[64];
    std::snprintf(b, sizeof b, "ioctl 0x%08X (type 0x%02X nr 0x%02X)", (io.dir << 30) | (io.size << 16) | (io.type << 8) | io.nr, io.type, io.nr);
    return b;
}

// ---------------- /dev/nvmap ----------------
class NvMap final : public Device {
public:
    explicit NvMap(std::shared_ptr<NvState> s) : s_(std::move(s)) {}
    const char* Path() const override { return "/dev/nvmap"; }
    u32 Ioctl(Io& io) override {
        if (io.type != 0x01) return Gap(io, std::string(Path()) + " " + IoName(io));
        switch (io.nr) {
        case 0x01: { // CREATE {in size, out handle}
            if (!io.Need(8)) return NvInvalidSize;
            const u32 size = io.Get<u32>(0);
            if (size == 0) return NvBadValue;
            const u32 h = s_->gpu->nvmap.next_handle++;
            s_->gpu->nvmap.objects[h].size = size;
            io.Put<u32>(4, h);
            return NvSuccess;
        }
        case 0x03: { // FROM_ID {in id, out handle}
            if (!io.Need(8)) return NvInvalidSize;
            auto it = s_->gpu->nvmap.objects.find(io.Get<u32>(0));
            if (it == s_->gpu->nvmap.objects.end()) return NvBadValue;
            ++it->second.refs;
            io.Put<u32>(4, it->first);
            return NvSuccess;
        }
        case 0x04: { // ALLOC {handle, heapmask, flags, align (inout), kind u8, pad[7], addr u64}
            if (!io.Need(0x20)) return NvInvalidSize;
            auto it = s_->gpu->nvmap.objects.find(io.Get<u32>(0));
            if (it == s_->gpu->nvmap.objects.end()) return NvBadValue;
            NvMapObject& o = it->second;
            if (o.allocated) return NvAlreadyAllocated;
            u32 align = io.Get<u32>(0xC);
            if (align < 0x1000) align = 0x1000;
            if (align & (align - 1)) return NvBadValue;
            const u64 addr = io.Get<u64>(0x18);
            if (addr == 0) return Gap(io, "nvmap ALLOC without a CPU address (memory from the transfer memory)");
            if (addr & 0xFFF) return NvBadValue; // (the alignment asked for is the device's, not this address's: libnx's frame buffer gives a page's)
            o.heap = io.Get<u32>(4);
            o.flags = io.Get<u32>(8);
            o.align = align;
            o.kind = io.Get<u8>(0x10);
            o.addr = addr;
            o.memory = io.c.client.memory;
            o.allocated = true;
            io.Put<u32>(0xC, align);
            return NvSuccess;
        }
        case 0x05: { // FREE {in handle, pad; out address u64 (0 if not freed yet), size, flags}
            if (!io.Need(0x18)) return NvInvalidSize;
            auto it = s_->gpu->nvmap.objects.find(io.Get<u32>(0));
            if (it == s_->gpu->nvmap.objects.end()) return NvBadValue;
            NvMapObject& o = it->second;
            io.Put<u32>(0x10, o.size);
            io.Put<u32>(0x14, 0); // flags: WAS_UNCACHED is not tracked separately; NEXUS has no CPU cache model
            if (--o.refs == 0) {
                io.Put<u64>(8, o.addr);
                s_->gpu->nvmap.objects.erase(it);
            } else {
                io.Put<u64>(8, 0);
            }
            return NvSuccess;
        }
        case 0x09: { // PARAM {handle, param, out result}
            if (!io.Need(12)) return NvInvalidSize;
            auto it = s_->gpu->nvmap.objects.find(io.Get<u32>(0));
            if (it == s_->gpu->nvmap.objects.end()) return NvBadValue;
            const u32 param = io.Get<u32>(4);
            u32 r = 0;
            switch (param) {
            case 1: r = it->second.size; break;
            case 2: r = it->second.align; break;
            case 4: r = 0x40000000; break; // HEAP: always 0x40000000 (switchbrew)
            case 5: r = it->second.kind; break;
            default: return Gap(io, "nvmap PARAM " + std::to_string(param));
            }
            io.Put<u32>(8, r);
            return NvSuccess;
        }
        case 0x0E: { // GET_ID {out id, in handle}
            if (!io.Need(8)) return NvInvalidSize;
            const u32 h = io.Get<u32>(4);
            if (!s_->gpu->nvmap.objects.count(h)) return NvBadValue;
            io.Put<u32>(0, h);
            return NvSuccess;
        }
        default: return Gap(io, std::string(Path()) + " " + IoName(io));
        }
    }

private:
    std::shared_ptr<NvState> s_;
};

// ---------------- /dev/nvhost-gpu (channel) ----------------
class ChannelDevice final : public Device {
public:
    ChannelDevice(std::shared_ptr<NvState> s, bool switch2) : s_(std::move(s)) { ch.ampere = switch2; s_->gpu->AddChannel(&ch); }
    ~ChannelDevice() override {
        s_->gpu->RemoveChannel(&ch);
        { const gpu::Gpu::Guard guard(*s_->gpu); ch.address_space.reset(); }
        if (ch.syncpoint) s_->gpu->syncpoints.Free(ch.syncpoint);
    }
    const char* Path() const override { return "/dev/nvhost-gpu"; }
    gpu::Channel ch;
    u32 nvmap_fd = 0;

    u32 Ioctl(Io& io) override {
        if (io.type == 0x47 && io.nr == 0x14) { // SET_USER_DATA {u64}
            if (!io.Need(8)) return NvInvalidSize;
            ch.user_data = io.Get<u64>(0);
            return NvSuccess;
        }
        if (io.type == 0x47 && io.nr == 0x15) { // GET_USER_DATA {out u64}
            if (!io.Need(8)) return NvInvalidSize;
            io.Put<u64>(0, ch.user_data);
            return NvSuccess;
        }
        if (io.type == 0x00 && io.nr == 0x03) { // GET_WAITBASE {module, out id}: none
            if (!io.Need(8)) return NvInvalidSize;
            io.Put<u32>(4, 0);
            return NvSuccess;
        }
        if (io.type != 0x48) return Gap(io, std::string(Path()) + " " + IoName(io));
        if (io.nr == 0x08) return Submit(io, false); // SUBMIT_GPFIFO
        if (io.nr == 0x1B) return Submit(io, true);  // KICKOFF_PB (entries in Ioctl2's extra buffer)
        const Turn turn(*s_->gpu, io.c);
        switch (io.nr) {
        case 0x01: // SET_NVMAP_FD {fd}: checked by the session (it knows the fds)
            return NvSuccess;
        case 0x03: // SET_TIMEOUT {timeout}
            if (!io.Need(4)) return NvInvalidSize;
            ch.timeout = io.Get<u32>(0);
            return NvSuccess;
        case 0x09: { // ALLOC_OBJ_CTX {class_num, flags, out obj_id u64}
            if (!io.Need(16)) return NvInvalidSize;
            const u32 cls = io.Get<u32>(0);
            static const u32 kClasses[] = {0x902D, 0xB197, 0xB1C0, 0xA140, 0xB0B5, 0xB06F}, kClasses2[] = {0xC797, 0xC7C0, 0xC7B5, 0xC56F, 0x902D, 0xA140};
            bool known = false;
            if (io.c.client.switch2) { for (u32 k : kClasses2) known |= k == cls; }
            else for (u32 k : kClasses) known |= k == cls;
            if (!known) return NvBadValue;
            // "an address space must be bound first" (switchbrew); the error for it is not documented
            if (!ch.address_space) return Gap(io, "ALLOC_OBJ_CTX before an address space is bound to the channel");
            if (ch.classes.count(cls)) return NvAlreadyAllocated;
            ch.classes.insert(cls);
            io.Put<u64>(8, 0); // obj_id: ignored by clients, freeing is not supported (switchbrew)
            return NvSuccess;
        }
        case 0x0B: // ZCULL_BIND {gpu_va u64, mode, pad}
            if (!io.Need(16)) return NvInvalidSize;
            ch.zcull_va = io.Get<u64>(0);
            ch.zcull_mode = io.Get<u32>(8);
            return NvSuccess;
        case 0x0C: // SET_ERROR_NOTIFIER {offset, size (ignored), mem (enable), reserved}
            if (!io.Need(0x14)) return NvInvalidSize;
            ch.error_notifier = io.Get<u32>(0x10) != 0;
            return NvSuccess;
        case 0x0D: // SET_PRIORITY {priority}
            if (!io.Need(4)) return NvInvalidSize;
            ch.priority = io.Get<u32>(0);
            return NvSuccess;
        case 0x17: // GET_ERROR_NOTIFICATION {timestamp, info32, info16, status}: no error has happened
            if (!io.Need(16)) return NvInvalidSize;
            io.Put<u64>(0, s_->kernel ? s_->kernel->Ticks() : 0);
            io.Put<u32>(8, 0);
            io.Put<u16>(12, 0);
            io.Put<u16>(14, 0xFFFF); // status: always 0xFFFF (switchbrew)
            return NvSuccess;
        case 0x1F: // (Switch 2) what it sets up is not known; it gives back what it was given
        case 0x20: // (Switch 2) likewise
            if (!io.c.client.switch2) return Gap(io, std::string(Path()) + " " + IoName(io));
            return NvSuccess;
        case 0x1D: // SET_TIMESLICE {timeslice}: how long the channel may keep the GPU
            return io.Need(4) ? NvSuccess : NvInvalidSize;
        case 0x18:   // ALLOC_GPFIFO_EX, the same for the first development kits
        case 0x1A: { // ALLOC_GPFIFO_EX2 {num_entries, num_jobs, flags, out fence {id, value}, reserved[3]}
            if (!io.Need(0x20)) return NvInvalidSize;
            if (ch.gpfifo_entries) return NvAlreadyAllocated;
            const u32 n = io.Get<u32>(0);
            if (n == 0) return NvBadValue;
            if (!ch.syncpoint) ch.syncpoint = s_->gpu->syncpoints.Allocate();
            if (!ch.syncpoint) return Gap(io, "no free syncpoint for a new channel");
            ch.gpfifo_entries = n;
            io.Put<u32>(0xC, ch.syncpoint);
            io.Put<u32>(0x10, s_->gpu->syncpoints.Max(ch.syncpoint));
            return NvSuccess;
        }
        default: return Gap(io, std::string(Path()) + " " + IoName(io));
        }
    }
    std::shared_ptr<kernel::ReadableEvent> Event(u32 id, u32& error, std::string& gap) override {
        // 1 SmException_BptIntReport, 2 SmException_BptPauseReport, 3 ErrorNotifierEvent (switchbrew).
        // NEXUS raises none of these yet: the events exist and stay clear.
        (void)gap;
        if (id < 1 || id > 7) { error = NvBadValue; return nullptr; } // (7: the Switch 2's driver waits for it with others)
        auto& e = events_[id];
        if (!e) e = std::make_shared<kernel::ReadableEvent>();
        return e;
    }

private:
    // {gpfifo u64 (ignored), num_entries, flags (bit0 fence_wait, bit1 fence_get, bit2 hw_format,
    //  bit3 sync_fence, bit4 suppress_wfi, bit5 skip_buffer_refcounting,
    //  bit8: the commands raise the syncpoint themselves, fence.value times), fence {id, value} inout,
    //  entries[] (SUBMIT_GPFIFO) }
    u32 Submit(Io& io, bool kickoff) {
        if (!io.Need(0x18)) return NvInvalidSize;
        const u32 n = io.Get<u32>(8), flags = io.Get<u32>(0xC);
        const std::vector<u8>& src = kickoff ? io.extra_in : io.arg;
        const size_t off = kickoff ? 0 : 0x18;
        if (src.size() < off + size_t{8} * n) return NvInvalidSize;
        if (!ch.gpfifo_entries || !ch.address_space) return Gap(io, "GPFIFO submission on a channel without a GPFIFO or address space");
        if (flags & ~0x13Fu) return Gap(io, "SUBMIT_GPFIFO flags " + std::to_string(flags));
        if (flags & (1u << 3)) return Gap(io, "SUBMIT_GPFIFO with sync_fence (fence file descriptors)");
        gpu::Fence wait;
        if ((flags & 0x101u) == 0x101u) return NvBadParameter; // (the fence would be both)
        if (flags & 1u) { // fence_wait: the work waits for the fence first
            const u32 id = io.Get<u32>(0x10), value = io.Get<u32>(0x14);
            if (!s_->gpu->syncpoints.Valid(id)) return NvBadValue;
            wait = {id, value};
        }
        std::vector<gpu::GpfifoEntry> entries(n);
        for (u32 i = 0; i < n; ++i) std::memcpy(&entries[i].raw, src.data() + off + 8 * i, 8);
        // fence_get: the driver appends one increment of the channel's syncpoint after the work; the
        // fence is the value that increment leaves.
        const bool fence = flags & 2u;
        const u32 own = flags & 0x100u ? io.Get<u32>(0x14) : 0;
        const u32 fence_value = s_->gpu->syncpoints.ReserveIncrements(ch.syncpoint, own + fence);
        std::string gap;
        // (the Switch 2's commands raise no syncpoint: its driver does that after them, as often as it was told)
        if (!s_->gpu->Submit(ch, entries, u32{fence} + (io.c.client.switch2 ? own : 0), gap, wait)) return Gap(io, gap);
        io.Put<u32>(0x10, ch.syncpoint);
        io.Put<u32>(0x14, fence_value);
        return NvSuccess;
    }
    std::shared_ptr<NvState> s_;
    std::shared_ptr<kernel::ReadableEvent> events_[8];
};

// ---------------- /dev/nvhost-tsg-gpu ----------------
// The Switch 2's driver puts its channels into groups. What a group decides (time slices, preemption, subcontexts) changes no
// result here, so the calls are taken and give back what they were given; facts from Lichii's log and its stub of the device.
class ChannelGroup final : public Device {
public:
    explicit ChannelGroup(std::shared_ptr<NvState> s) : s_(std::move(s)) {}
    const char* Path() const override { return "/dev/nvhost-tsg-gpu"; }
    u32 Ioctl(Io& io) override {
        if (io.type != 0x54) return Gap(io, std::string(Path()) + " " + IoName(io));
        switch (io.nr) {
        case 0x01: case 0x02: case 0x08: case 0x0B: case 0x0C: case 0x03: case 0x04: case 0x05: case 0x07: case 0x09: case 0x0A: return NvSuccess;
        default: return Gap(io, std::string(Path()) + " " + IoName(io));
        }
    }
    std::shared_ptr<kernel::ReadableEvent> Event(u32 id, u32&, std::string&) override { auto& e = events_[id]; if (!e) e = std::make_shared<kernel::ReadableEvent>(); return e; }
private:
    std::shared_ptr<NvState> s_;
    std::map<u32, std::shared_ptr<kernel::ReadableEvent>> events_;
};

// A page of the Switch 2's GPU addresses that is the syncpoints: a word each, reading gives the value, writing raises it.
class SyncpointPage final : public GuestMemory {
public:
    explicit SyncpointPage(gpu::Syncpoints& s) : s_(s) {}
    bool Registers() const override { return true; }
    MemFault Read(u64 addr, void* dst, size_t n, Access) override {
        if (n > 0x1000 || addr > 0x1000 - n) return MemFault::Unmapped;
        u8 all[0x1000] = {};
        for (u32 id = static_cast<u32>(addr / 4); id < gpu::kSyncpointCount && id * 4 < addr + n; ++id) { const u32 v = s_.Value(id); std::memcpy(all + 4 * id, &v, 4); }
        std::memcpy(dst, all + addr, n);
        return MemFault::None;
    }
    MemFault Write(u64 addr, const void*, size_t n) override {
        if (n > 0x1000 || addr > 0x1000 - n) return MemFault::Unmapped;
        for (u32 id = static_cast<u32>(addr / 4); id * 4 < addr + n; ++id) s_.Increment(id);
        return MemFault::None;
    }
private:
    gpu::Syncpoints& s_;
};

// ---------------- /dev/nvhost-as-gpu ----------------
class AsGpu final : public Device {
public:
    explicit AsGpu(std::shared_ptr<NvState> s) : s_(std::move(s)), as_(std::make_shared<gpu::AddressSpace>()) {}
    ~AsGpu() override { const gpu::Gpu::Guard guard(*s_->gpu); as_.reset(); }
    const char* Path() const override { return "/dev/nvhost-as-gpu"; }
    std::function<ChannelDevice*(u32 fd)> find_channel;

    u32 Ioctl(Io& io) override {
        if (io.type != 0x41) return Gap(io, std::string(Path()) + " " + IoName(io));
        const Turn turn(*s_->gpu, io.c);
        switch (io.nr) {
        case 0x01: { // BIND_CHANNEL {fd}
            if (!io.Need(4)) return NvInvalidSize;
            ChannelDevice* ch = find_channel ? find_channel(io.Get<u32>(0)) : nullptr;
            if (!ch) return NvBadValue;
            ch->ch.address_space = as_;
            return NvSuccess;
        }
        case 0x02: { // ALLOC_SPACE {pages, page_size, flags (bit0 fixed, bit1 sparse), pad, offset/align u64}
            if (!io.Need(0x18)) return NvInvalidSize;
            if (!Init()) return NvNotInitialized;
            const u32 pages = io.Get<u32>(0), page_size = io.Get<u32>(4), flags = io.Get<u32>(8);
            if (flags & ~3u) return Gap(io, "ALLOC_SPACE flags " + std::to_string(flags));
            const u64 at = as_->Reserve(u64{pages} * page_size, page_size, io.Get<u64>(0x10), flags & 1, io.Get<u64>(0x10), flags & 2);
            if (!at) return NvBadValue;
            io.Put<u64>(0x10, at);
            return NvSuccess;
        }
        case 0x03: { // FREE_SPACE {offset u64, pages, page_size}
            if (!io.Need(16)) return NvInvalidSize;
            return as_->Unreserve(io.Get<u64>(0), u64{io.Get<u32>(8)} * io.Get<u32>(12)) ? NvSuccess : NvBadValue;
        }
        case 0x05: // UNMAP_BUFFER {offset u64}
            if (!io.Need(8)) return NvInvalidSize;
            as_->Unmap(io.Get<u64>(0)); // (nothing there: no error, as with the driver)
            return NvSuccess;
        case 0x06: return MapBufferEx(io);
        case 0x14: { // REMAP: entries of {flags u16, kind u16, nvmap handle (0: nothing), offset in it, place, count}, in big pages
            if (!Init()) return NvNotInitialized;
            const u64 big = as_->big_page_size();
            for (size_t at = 0; at + 20 <= io.arg.size(); at += 20) {
                const u32 handle = io.Get<u32>(at + 4);
                const u64 from = io.Get<u32>(at + 8) * big, to = io.Get<u32>(at + 12) * big, size = io.Get<u32>(at + 16) * big;
                std::shared_ptr<GuestMemory> memory;
                u64 cpu = 0;
                if (handle) {
                    const auto it = s_->gpu->nvmap.objects.find(handle);
                    if (it == s_->gpu->nvmap.objects.end() || !it->second.allocated || from + size > it->second.Extent()) return NvBadValue;
                    memory = it->second.memory;
                    cpu = it->second.addr + from;
                }
                if (!as_->Remap(to, size, std::move(memory), cpu, io.Get<u16>(at + 2))) return NvBadValue;
            }
            return NvSuccess;
        }
        case 0x08: { // GET_VA_REGIONS {not_used u64, bufsize (inout), pad, regions[2] {offset u64, page_size, pad, pages u64}}
            if (!io.Need(0x40)) return NvInvalidSize;
            if (!Init()) return NvNotInitialized;
            io.Put<u32>(8, 0x30); // forced to 2 * sizeof(va_region)
            const gpu::AddressSpace::Region* r[2] = {&as_->small(), &as_->big()};
            for (int i = 0; i < 2; ++i) {
                io.Put<u64>(0x10 + 0x18 * i, r[i]->base);
                io.Put<u32>(0x18 + 0x18 * i, r[i]->page_size);
                io.Put<u32>(0x1C + 0x18 * i, 0);
                io.Put<u64>(0x20 + 0x18 * i, r[i]->size / r[i]->page_size);
            }
            // Ioctl3 clients take the regions from the extra output buffer
            if (!io.extra_out.empty()) std::memcpy(io.extra_out.data(), io.arg.data() + 0x10, std::min<size_t>(io.extra_out.size(), 0x30));
            return NvSuccess;
        }
        case 0x09: { // ALLOC_AS_EX / INITIALIZE_EX
            // switchbrew: {big_page_size, as_fd (ignored), flags, reserved, va_range_start, va_range_end,
            // va_range_split}. libnx's layout puts flags (1) first and the big page size third; both are
            // accepted: the first valid big page size of the two words is used, 0 means the default.
            if (!io.Need(0x28)) return NvInvalidSize;
            if (as_->initialized()) return NvAlreadyAllocated;
            const u32 w0 = io.Get<u32>(0), w2 = io.Get<u32>(8);
            auto valid = [](u32 v) { return v == 0x10000 || v == 0x20000; };
            u32 big = valid(w0) ? w0 : ((w0 <= 1 || io.c.client.switch2) && (valid(w2) || w2 == 0)) ? w2 : ~0u;
            if (big == ~0u) return NvBadValue;
            if (big == 0) big = 0x20000;
            u64 start = io.Get<u64>(0x10), end = io.Get<u64>(0x18), split = io.Get<u64>(0x20);
            bool ok;
            if (io.c.client.switch2 && start && !split) { // small pages up to the end; the big ones, which nobody asks for, after it
                split = end;
                end += u64{4} << 30;
            }
            if (start == 0 && end == 0 && split == 0) ok = as_->Configure(big, as_->small().base, as_->big().base, as_->big().base + as_->big().size);
            else ok = as_->Configure(big, start, split, end);
            if (ok && io.c.client.switch2) s_->gpu->AddUnifiedSpace(as_);
            return ok ? NvSuccess : NvBadValue;
        }
        case 0x0B: { // (Switch 2) where the syncpoints are: {out address u64, bytes for each u32, how many u32}
            if (!io.c.client.switch2) return Gap(io, std::string(Path()) + " " + IoName(io));
            if (!io.Need(16)) return NvInvalidSize;
            if (!Init()) return NvNotInitialized;
            const u64 at = as_->big().base + as_->big().size - 0x1000;
            as_->MapOver(at, 0x1000, std::make_shared<SyncpointPage>(s_->gpu->syncpoints), 0, 0);
            io.Put<u64>(0, at);
            io.Put<u32>(8, 4);
            io.Put<u32>(12, gpu::kSyncpointCount);
            return NvSuccess;
        }
        default: return Gap(io, std::string(Path()) + " " + IoName(io));
        }
    }

private:
    bool Init() { return as_->initialized(); }
    // {flags (bit0 fixed offset, bit2 cacheable, bit8 modify), kind (-1 default), nvmap handle,
    //  page_size (inout, 0 = don't care), buffer_offset u64, mapping_size u64, offset u64 (inout)}
    u32 MapBufferEx(Io& io) {
        if (!io.Need(0x28)) return NvInvalidSize;
        if (!Init()) return NvNotInitialized;
        const u32 flags = io.Get<u32>(0), kind = io.Get<u32>(4), handle = io.Get<u32>(8);
        u32 page_size = io.Get<u32>(0xC);
        const u64 buffer_offset = io.Get<u64>(0x10);
        u64 size = io.Get<u64>(0x18);
        if (flags & 0x100) return as_->SetKind(io.Get<u64>(0x20), buffer_offset, size, kind) ? NvSuccess : NvBadValue; // a part of the mapping at `offset`
        if (flags & ~0x105u) return Gap(io, "MAP_BUFFER_EX flags " + std::to_string(flags));
        auto it = s_->gpu->nvmap.objects.find(handle);
        if (it == s_->gpu->nvmap.objects.end() || !it->second.allocated) return NvBadValue;
        const NvMapObject& o = it->second;
        const u64 extent = o.Extent(), whole = (u64{o.size} + 0xFFF) & ~u64{0xFFF};
        if (size == 0) size = whole > buffer_offset ? whole - buffer_offset : 0;
        if (size == 0 || buffer_offset + size > extent || buffer_offset + size < buffer_offset) return NvBadValue;
        if (size & 0xFFF) return Gap(io, "MAP_BUFFER_EX of an unaligned size (the console panics, switchbrew)");
        if (page_size == 0) page_size = (size % as_->big_page_size()) == 0 ? as_->big_page_size() : 0x1000;
        if (page_size == 0x10000 || page_size == 0x20000) page_size = as_->big_page_size(); // (the space has one size of big pages)
        if (page_size != 0x1000 && page_size != as_->big_page_size()) return NvBadValue;
        const u64 at = as_->Map(o.memory, o.addr + buffer_offset, size, page_size, kind == 0xFFFFFFFFu ? o.kind : kind, flags & 1, io.Get<u64>(0x20));
        if (!at) return NvBadValue;
        io.Put<u32>(0xC, page_size);
        io.Put<u64>(0x20, at);
        return NvSuccess;
    }
    std::shared_ptr<NvState> s_;
    std::shared_ptr<gpu::AddressSpace> as_;
};

// ---------------- /dev/nvhost-nvdec, /dev/nvhost-vic ----------------
// Channels of the video engines (video/host1x.h): ioctls of type 0, by libnx's structures.
class VideoChannel final : public Device {
public:
    VideoChannel(std::shared_ptr<NvState> s, const char* path, u32 cls) : s_(std::move(s)), path_(path), class_(cls) { syncpoint_ = s_->gpu->syncpoints.Allocate(); }
    ~VideoChannel() override {
        for (const u32 h : mapped_) s_->host1x->io.Unmap(h);
        if (syncpoint_) { // what was submitted ends first
            s_->host1x->WaitFor(syncpoint_, s_->gpu->syncpoints.Max(syncpoint_));
            s_->gpu->syncpoints.Free(syncpoint_);
        }
    }
    const char* Path() const override { return path_; }
    u32 Ioctl(Io& io) override {
        if (io.type == 0x48 && io.nr == 0x01) return NvSuccess; // SET_NVMAP_FD: checked by the session
        if (io.type != 0) return Gap(io, std::string(Path()) + " " + IoName(io));
        switch (io.nr) {
        case 0x01: return Submit(io);
        case 0x02: // GET_SYNCPOINT {module, out id}
            if (!io.Need(8)) return NvInvalidSize;
            if (!syncpoint_) return Gap(io, "no free syncpoint for a new channel");
            io.Put<u32>(4, syncpoint_);
            return NvSuccess;
        case 0x03: // GET_WAITBASE {module, out id}: none
            if (!io.Need(8)) return NvInvalidSize;
            io.Put<u32>(4, 0);
            return NvSuccess;
        case 0x07: return NvSuccess; // SET_SUBMIT_TIMEOUT {timeout}
        case 0x08: // SET_CLK_RATE {rate, module}: kept, for whoever asks
            if (!io.Need(8)) return NvInvalidSize;
            rate_ = io.Get<u32>(0);
            return NvSuccess;
        case 0x14:
        case 0x23: // GET_CLK_RATE {out rate, module}
            if (!io.Need(8)) return NvInvalidSize;
            io.Put<u32>(0, rate_);
            return NvSuccess;
        case 0x09:   // MAP_BUFFER {count, reserved, compressed u8, pad, {handle, out address}[]}
        case 0x0A: { // UNMAP_BUFFER
            if (!io.Need(12)) return NvInvalidSize;
            const u32 n = io.Get<u32>(0);
            if (io.arg.size() < 12 + size_t{8} * n) return NvInvalidSize;
            for (u32 i = 0; i < n; ++i) {
                const u32 h = io.Get<u32>(12 + 8 * i);
                if (io.nr == 0x0A) {
                    const auto it = std::find(mapped_.begin(), mapped_.end(), h);
                    if (it == mapped_.end()) continue;
                    s_->host1x->WaitFor(syncpoint_, s_->gpu->syncpoints.Max(syncpoint_)); // (work that uses it)
                    s_->host1x->io.Unmap(h);
                    mapped_.erase(it);
                    io.Put<u32>(12 + 8 * i + 4, 0);
                    continue;
                }
                const gpu::NvMapObject* o = s_->gpu->nvmap.Find(h);
                if (!o || !o->allocated) return NvBadValue;
                const u32 at = s_->host1x->io.Map(h, *o);
                if (!at) return NvInsufficientMemory;
                mapped_.push_back(h);
                io.Put<u32>(12 + 8 * i + 4, at);
            }
            return NvSuccess;
        }
        default: return Gap(io, std::string(Path()) + " " + IoName(io));
        }
    }

private:
    // {command buffers, relocations, syncpoint increments, fences (counts); {handle, offset, words}[];
    //  relocations {16 bytes}[], shifts {4}[]; {syncpoint, increments, wait base, next, prev}[]; out threshold[]}
    u32 Submit(Io& io) {
        if (!io.Need(16)) return NvInvalidSize;
        const u32 n = io.Get<u32>(0), relocs = io.Get<u32>(4), incrs = io.Get<u32>(8), fences = io.Get<u32>(12);
        if (n > 0x400 || relocs > 0x400 || incrs > 0x100 || fences > 0x100) return NvBadValue;
        const size_t reloc_at = 16 + size_t{12} * n, incr_at = reloc_at + size_t{20} * relocs, fence_at = incr_at + size_t{20} * incrs;
        if (!io.Need(fence_at + size_t{4} * fences)) return NvInvalidSize;
        const auto word = [&](u32 handle, u64 offset, size_t bytes, auto&& f) {
            const gpu::NvMapObject* o = s_->gpu->nvmap.Find(handle);
            if (!o || !o->allocated || offset + bytes > o->size) return false;
            return f(*o->memory, o->addr + offset);
        };
        for (u32 i = 0; i < relocs; ++i) { // an address that the program left out: {command buffer, offset, target buffer, offset}, shift
            const size_t at = reloc_at + size_t{16} * i;
            const gpu::NvMapObject* o = s_->gpu->nvmap.Find(io.Get<u32>(at + 8));
            if (!o || !o->allocated) return NvBadValue;
            const u32 base = s_->host1x->io.Map(io.Get<u32>(at + 8), *o);
            if (!base) return NvInsufficientMemory;
            mapped_.push_back(io.Get<u32>(at + 8));
            const u32 v = (base + io.Get<u32>(at + 12)) >> (io.Get<u32>(reloc_at + size_t{16} * relocs + size_t{4} * i) & 31);
            if (!word(io.Get<u32>(at), io.Get<u32>(at + 4), 4, [&](GuestMemory& m, u64 a) { return m.Write(a, &v, 4) == MemFault::None; })) return NvBadValue;
        }
        std::vector<std::vector<u32>> gathers(n);
        for (u32 i = 0; i < n; ++i) {
            const u32 words = io.Get<u32>(16 + 12 * i + 8);
            if (words > 0x40000) return NvBadValue;
            gathers[i].resize(words);
            if (words && !word(io.Get<u32>(16 + 12 * i), io.Get<u32>(16 + 12 * i + 4), size_t{4} * words, [&](GuestMemory& m, u64 a) { return m.Read(a, gathers[i].data(), size_t{4} * words) == MemFault::None; })) return NvBadValue;
        }
        std::vector<video::Host1x::Increment> increments(incrs);
        for (u32 i = 0; i < incrs; ++i) {
            increments[i] = {io.Get<u32>(incr_at + 20 * i), io.Get<u32>(incr_at + 20 * i + 4)};
            if (!gpu::Syncpoints::Valid(increments[i].id) || increments[i].count > 0x1000) return NvBadValue;
            const u32 value = s_->gpu->syncpoints.ReserveIncrements(increments[i].id, increments[i].count);
            if (i < fences) io.Put<u32>(fence_at + 4 * i, value);
        }
        s_->host1x->Submit(class_, std::move(gathers), std::move(increments));
        return NvSuccess;
    }
    std::shared_ptr<NvState> s_;
    const char* path_;
    u32 class_, syncpoint_ = 0, rate_ = 0;
    std::vector<u32> mapped_;
};

// ---------------- /dev/nvhost-ctrl ----------------
class Ctrl final : public Device {
public:
    explicit Ctrl(std::shared_ptr<NvState> s) : s_(std::move(s)) {
        std::erase_if(s_->events, [](const auto& w) { return w.expired(); });
        s_->events.push_back(events_);
    }
    const char* Path() const override { return "/dev/nvhost-ctrl"; }
    u32 Ioctl(Io& io) override {
        if (io.type != 0x00) return Gap(io, std::string(Path()) + " " + IoName(io));
        gpu::Syncpoints& sp = s_->gpu->syncpoints;
        switch (io.nr) {
        case 0x14: // SYNCPT_READ {id, out value}
            if (!io.Need(8)) return NvInvalidSize;
            if (!sp.Valid(io.Get<u32>(0))) return NvBadValue;
            io.Put<u32>(4, sp.Value(io.Get<u32>(0)));
            return NvSuccess;
        case 0x15: // SYNCPT_INCR {id}
            if (!io.Need(4)) return NvInvalidSize;
            if (!sp.Valid(io.Get<u32>(0))) return NvBadValue;
            sp.Increment(io.Get<u32>(0));
            return NvSuccess;
        case 0x16: { // SYNCPT_WAIT {id, thresh, timeout}
            if (!io.Need(12)) return NvInvalidSize;
            const u32 id = io.Get<u32>(0), th = io.Get<u32>(4);
            if (!sp.Valid(id)) return NvBadValue;
            if (sp.Reached(id, th)) return NvSuccess;
            if (io.Get<u32>(8) == 0) return NvTimeout;
            return WouldBlock(io, id, th);
        }
        case 0x1B: return NvConfigVarNotFound; // GET_CONFIG {domain[0x41], name[0x41], out value[0x101]}: a console sold to players has no settings here
        case 0x1C: { // EVENT_SIGNAL {event id}: the wait is given up; whoever waits for the event goes on
            if (!io.Need(4)) return NvInvalidSize;
            const u32 slot = Slot(io.Get<u32>(0));
            if (slot >= kEventSlots || !(*events_)[slot].registered) return NvBadValue;
            (*events_)[slot].armed = false;
            s_->kernel->SignalEvent(*(*events_)[slot].event);
            return NvSuccess;
        }
        // Waits do not block here: they fail with Timeout, and the client waits for the kernel event (QueryEvent) of the
        // slot that was armed, as libnx does for both. EVENT_WAIT finds a slot by itself and gives its id:
        // slot | syncpoint << 16 | 1 << 28; EVENT_WAIT_ASYNC is given one, and answers slot | syncpoint << 4.
        case 0x1D:   // EVENT_WAIT {syncpt id, thresh, timeout (s32), out value}
        case 0x1E: { // EVENT_WAIT_ASYNC {syncpt id, thresh, timeout, event slot (inout)}
            if (!io.Need(16)) return NvInvalidSize;
            const u32 id = io.Get<u32>(0), th = io.Get<u32>(4);
            const bool find = io.nr == 0x1D;
            if (!sp.Valid(id)) return NvBadValue;
            if (sp.Reached(id, th)) {
                io.Put<u32>(12, sp.Value(id));
                return NvSuccess;
            }
            const u32 slot = find ? FreeSlot(id) : io.Get<u32>(12) & 0xFF;
            if (slot >= kEventSlots) return NvBadParameter;
            if (io.Get<i32>(8) == 0) { if (find) io.Put<u32>(12, 0); return NvTimeout; } // only asked
            CtrlEvent& e = (*events_)[slot];
            if (!e.registered || e.armed) return NvBadParameter;
            e.armed = true;
            e.event->signaled = false; // (of the wait before: nobody waits for this one yet)
            e.syncpoint = id;
            e.threshold = th;
            io.Put<u32>(12, find ? slot | (id & 0xFFF) << 16 | 1u << 28 : slot | id << 4);
            return NvTimeout;
        }
        case 0x1F: { // EVENT_REGISTER {slot}: again: a new event
            if (!io.Need(4)) return NvInvalidSize;
            const u32 slot = io.Get<u32>(0);
            if (slot >= kEventSlots) return NvBadParameter;
            if (const u32 r = Free(slot); r != NvSuccess) return r;
            Register(slot);
            return NvSuccess;
        }
        case 0x20: // EVENT_UNREGISTER {slot}
            if (!io.Need(4)) return NvInvalidSize;
            return Free(io.Get<u32>(0) & 0xFF);
        case 0x21: { // EVENT_UNREGISTER_BATCH {u64 mask of slots}
            if (!io.Need(8)) return NvInvalidSize;
            for (u64 mask = io.Get<u64>(0); mask; mask &= mask - 1)
                if (const u32 r = Free(static_cast<u32>(std::countr_zero(mask))); r != NvSuccess) return r;
            return NvSuccess;
        }
        default: return Gap(io, std::string(Path()) + " " + IoName(io));
        }
    }
    std::shared_ptr<kernel::ReadableEvent> Event(u32 id, u32& error, std::string& gap) override { // QueryEvent
        (void)gap;
        const u32 slot = Slot(id);
        if (slot >= kEventSlots || !(*events_)[slot].registered) { error = NvBadValue; return nullptr; }
        return (*events_)[slot].event;
    }

private:
    static u32 Slot(u32 id) { return id >> 28 & 1 ? id & 0xFFFF : id & 0xF; } // (both kinds of event id, above)
    void Register(u32 slot) {
        (*events_)[slot] = CtrlEvent{};
        (*events_)[slot].registered = true;
        (*events_)[slot].event = std::make_shared<kernel::ReadableEvent>();
    }
    u32 Free(u32 slot) {
        if (slot >= kEventSlots) return NvBadParameter;
        if ((*events_)[slot].armed) return NvBusy;
        (*events_)[slot] = CtrlEvent{};
        return NvSuccess;
    }
    u32 FreeSlot(u32 syncpoint) { // one that waited for the syncpoint before, a new one, any that is not in use
        u32 any = kEventSlots, fresh = kEventSlots;
        for (u32 k = 0; k < kEventSlots; ++k) {
            const CtrlEvent& e = (*events_)[k];
            if (!e.registered) fresh = std::min(fresh, k);
            else if (!e.armed) { any = k; if (e.syncpoint == syncpoint) return k; }
        }
        if (fresh < kEventSlots) { Register(fresh); return fresh; }
        return any;
    }
    u32 WouldBlock(Io& io, u32 id, u32 th) {
        for (int round = 0; round < 3; ++round) { // (the GPU's work may wait for the video engines', and the other way round)
            std::string gap; // queued GPU work that can run now may get the syncpoint there
            bool reached = false;
            if (!s_->gpu->WaitFor(id, th, reached, gap)) return Gap(io, gap);
            if (reached || (s_->host1x && s_->host1x->WaitFor(id, th))) return NvSuccess;
            if (!s_->host1x) break;
        }
        return Gap(io, "a blocking wait for syncpoint " + std::to_string(id) + " to reach " + std::to_string(th) + " (at " +
                           std::to_string(s_->gpu->syncpoints.Value(id)) + "): no queued GPU work can get it there");
    }
    std::shared_ptr<NvState> s_;
    std::shared_ptr<CtrlEvents> events_ = std::make_shared<CtrlEvents>();
};

// ---------------- /dev/nvhost-ctrl-gpu ----------------
class CtrlGpu final : public Device {
public:
    explicit CtrlGpu(std::shared_ptr<NvState> s) : s_(std::move(s)) {}
    const char* Path() const override { return "/dev/nvhost-ctrl-gpu"; }
    u32 Ioctl(Io& io) override {
        if (io.type != 0x47) return Gap(io, std::string(Path()) + " " + IoName(io));
        switch (io.nr) {
        case 0x01: // ZCULL_GET_CTX_SIZE {out size}: a context NEXUS never reads (it has no Z-cull); not the console's number
            if (!io.Need(4)) return NvInvalidSize;
            io.Put<u32>(0, 1);
            return NvSuccess;
        case 0x07: return NvSuccess; // FLUSH_L2 {flush}: memory is coherent
        case 0x14: // ZBC_GET_ACTIVE_SLOT_MASK {out slot: always 7, out mask: always 1 (switchbrew)}
            if (!io.Need(8)) return NvInvalidSize;
            io.Put<u32>(0, 7);
            io.Put<u32>(4, 1);
            return NvSuccess;
        case 0x02: { // ZCULL_GET_INFO: the values switchbrew and libnx document for the console
            if (!io.Need(40)) return NvInvalidSize;
            const u32 v[10] = {0x20, 0x20, 0x400, 0x800, 0x20, 0x20, 0xC0, 0x20, 0x40, 0x10};
            for (int i = 0; i < 10; ++i) io.Put<u32>(4 * i, v[i]);
            return NvSuccess;
        }
        case 0x03: { // ZBC_SET_TABLE {color_ds[4], color_l2[4], depth, format, type}: kept for the renderer
            if (!io.Need(44)) return NvInvalidSize;
            NvState::Zbc z{};
            std::memcpy(&z, io.arg.data(), sizeof z);
            if (z.type != 1 && z.type != 2) return NvBadValue;
            s_->zbc.push_back(z);
            return NvSuccess;
        }
        case 0x05: { // GET_CHARACTERISTICS {buf_size u64 (inout, set to 0xA0), buf_addr u64, characteristics}
            if (!io.Need(0x10 + 0xA0)) return NvInvalidSize;
            if (io.c.client.switch2 && io.Get<u64>(0) >= 0xD0) return Characteristics2(io);
            io.Put<u64>(0, 0xA0);
            u8* g = io.arg.data() + 0x10;
            std::memset(g, 0, 0xA0);
            auto w32 = [&](size_t o, u32 v) { std::memcpy(g + o, &v, 4); };
            auto w64 = [&](size_t o, u64 v) { std::memcpy(g + o, &v, 8); };
            // GM20B values as documented on switchbrew (NVGPU_GPU_IOCTL_GET_CHARACTERISTICS)
            w32(0x00, 0x120); w32(0x04, 0xB); w32(0x08, 0xA1); w32(0x0C, 1);
            w64(0x10, 0x40000); w64(0x18, 0);
            w32(0x20, 2); w32(0x24, 0x20); w32(0x28, 0x20000); w32(0x2C, 0x20000); w32(0x30, 0x1B); w32(0x34, 0x30000);
            w32(0x38, 1); w32(0x3C, 0x503); w32(0x40, 0x503); w32(0x44, 0x80); w32(0x48, 0x28); w32(0x4C, 0);
            w64(0x50, 0x55);
            w32(0x58, 0x902D); w32(0x5C, 0xB197); w32(0x60, 0xB1C0); w32(0x64, 0xB06F); w32(0x68, 0xA140); w32(0x6C, 0xB0B5);
            w32(0x70, 1); w32(0x74, 0); w32(0x78, 2); w32(0x7C, 1); w32(0x80, 0); w32(0x84, 1); w32(0x88, 0x21D70); w32(0x8C, 0);
            w64(0x90, 0x6230326D67ull); w64(0x98, 0);
            if (!io.extra_out.empty()) std::memcpy(io.extra_out.data(), g, std::min<size_t>(io.extra_out.size(), 0xA0));
            return NvSuccess;
        }
        case 0x12: // NUM_VSMS {out how many shader processors, reserved}
            if (!io.Need(8)) return NvInvalidSize;
            io.Put<u32>(0, io.c.client.switch2 ? 12 : 2);
            io.Put<u32>(4, 0);
            return NvSuccess;
        case 0x13: { // VSMS_MAPPING {address}: {u8 GPC, u8 TPC} for each shader processor (one a TPC; the Switch 2: two)
            if (!io.Need(8) || io.extra_out.size() < 2) return NvInvalidSize;
            const u32 each = io.c.client.switch2 ? 2 : 1, tpcs = io.c.client.switch2 ? 6 : 2;
            for (size_t k = 0; k + 1 < io.extra_out.size(); k += 2) {
                io.extra_out[k] = 0;
                io.extra_out[k + 1] = static_cast<u8>(std::min<size_t>(k / 2 / each, tpcs - 1));
            }
            return NvSuccess;
        }
        case 0x1F: // GET_ENGINE_INFO (Switch 2)
            if (!io.c.client.switch2) return Gap(io, std::string(Path()) + " " + IoName(io));
            return EngineInfo(io);
        case 0x06: { // GET_TPC_MASKS {mask_buf_size, reserved[3], out mask_buf u64: one u32 TPC mask per GPC}
            if (!io.Need(0x18)) return NvInvalidSize;
            // One GPC with two TPCs (num_gpc 1, num_tpc_per_gpc 2 in the characteristics).
            io.Put<u32>(0x10, 0x3);
            io.Put<u32>(0x14, 0);
            if (io.extra_out.size() >= 4) { const u32 m = 0x3; std::memcpy(io.extra_out.data(), &m, 4); }
            return NvSuccess;
        }
        case 0x04: { // ZBC_QUERY_TABLE {color_ds[4], color_l2[4], depth, ref_count, format, type, index (in: 0: how many)}
            if (!io.Need(52)) return NvInvalidSize;
            const u32 index = io.Get<u32>(48), type = io.Get<u32>(44);
            if (type == 0) { io.Put<u32>(48, 15); return NvSuccess; } // (the size of the table)
            if (!index || index > s_->zbc.size()) return NvBadValue;
            const NvState::Zbc& z = s_->zbc[index - 1];
            for (u32 k = 0; k < 4; ++k) { io.Put<u32>(4 * k, z.color_ds[k]); io.Put<u32>(16 + 4 * k, z.color_l2[k]); }
            io.Put<u32>(32, z.depth); io.Put<u32>(36, 1); io.Put<u32>(40, z.format);
            return NvSuccess;
        }
        case 0x15: // PMU_GET_GPU_LOAD {out load}
            if (!io.Need(4)) return NvInvalidSize;
            io.Put<u32>(0, 500);
            return NvSuccess;
        case 0x1C: { // GET_GPU_TIME {out timestamp (PTIMER: 1 tick = 1.625 ns, switchbrew), reserved}
            if (!io.Need(16)) return NvInvalidSize;
            // 19.2 MHz system ticks -> ns (x 625/12) -> PTIMER ticks (/ 1.625): x 1250/39
            const u64 t = s_->kernel->Ticks();
            io.Put<u64>(0, t / 39 * 1250 + (t % 39) * 1250 / 39);
            io.Put<u64>(8, 0);
            return NvSuccess;
        }
        default: return Gap(io, std::string(Path()) + " " + IoName(io));
        }
    }
    // 1: the graphics chip has had an error; 2: not known (switchbrew). Nothing here raises them.
    std::shared_ptr<kernel::ReadableEvent> Event(u32 id, u32& error, std::string&) override {
        if (id != 1 && id != 2) { error = NvBadValue; return nullptr; }
        auto& e = events_[id - 1];
        if (!e) e = std::make_shared<kernel::ReadableEvent>();
        return e;
    }

private:
    std::shared_ptr<kernel::ReadableEvent> events_[2];
    // The Switch 2's graphics chip, a GA10F: what its driver accepts and what it switches on, from Lichii (nvhost_ctrl_gpu.cpp).
    // The driver asks for 0xD0 bytes; the first 0xA0 are laid out as the Switch's but for nine version numbers at 0x70.
    u32 Characteristics2(Io& io) {
        u8 g[0xD0] = {};
        auto w32 = [&](size_t o, u32 v) { std::memcpy(g + o, &v, 4); };
        auto w64 = [&](size_t o, u64 v) { std::memcpy(g + o, &v, 8); };
        w32(0x00, 0x170); w32(0x04, 0xE); w32(0x08, 0xA1); w32(0x0C, 1);
        w64(0x10, 0x40000); w64(0x18, 0);
        w32(0x20, 6); w32(0x24, 0x20); w32(0x28, 0x20000); w32(0x2C, 0x20000); w32(0x30, 0x1B); w32(0x34, 0x30000);
        w32(0x38, 1); w32(0x3C, 0x808); w32(0x40, 0x808); w32(0x44, 0x80); w32(0x48, 0x28); w32(0x4C, 0);
        // flags: channel groups (8), subcontexts (22), the syncpoints' page (26), a mapping's kind can be changed (34), sparse
        // mappings (35), and the engines there are (40 to 44)
        w64(0x50, 0x55 | u64{1} << 8 | u64{1} << 22 | u64{1} << 26 | u64{1} << 34 | u64{1} << 35 | u64{0x1F} << 40);
        w32(0x58, 0x902D); w32(0x5C, 0xC797); w32(0x60, 0xC7C0); w32(0x64, 0xC56F); w32(0x68, 0xA140); w32(0x6C, 0xC7B5);
        for (size_t o = 0x70; o <= 0x80; o += 2) { const u16 v = 0x40; std::memcpy(g + o, &v, 2); }
        w32(0x84, 1); w32(0x88, 0x21D70); w32(0x8C, 0);
        w64(0x90, 0x6631306167ull); w64(0x98, 0); // "ga10f"
        w32(0xB4, 64); w32(0xB8, 3); w32(0xBC, 7); // subcontexts of a group; how graphics and compute can be interrupted
        io.Put<u64>(0, 0xD0);
        std::memcpy(io.arg.data() + 0x10, g, std::min<size_t>(io.arg.size() - 0x10, sizeof g));
        if (!io.extra_out.empty()) std::memcpy(io.extra_out.data(), g, std::min(io.extra_out.size(), sizeof g));
        return NvSuccess;
    }
    // GET_ENGINE_INFO {u32 bytes (inout), u32 pad, u64 address}: {engine, instance, run list, 0} each: graphics on 0, copies on 1
    u32 EngineInfo(Io& io) {
        const u32 items[8] = {0, 0, 0, 0, 2, 0, 1, 0};
        if (io.Get<u32>(0) >= sizeof items && io.extra_out.size() >= sizeof items) std::memcpy(io.extra_out.data(), items, sizeof items);
        io.Put<u32>(0, sizeof items);
        return NvSuccess;
    }
    std::shared_ptr<NvState> s_;
};

// ---------------- the service ----------------
class NvDrv final : public kernel::ServiceObject {
public:
    NvDrv(std::string name, std::shared_ptr<NvState> s) : name_(std::move(name)), s_(std::move(s)) {}
    const char* Name() const override { return name_.c_str(); }

    HandlerStatus Dispatch(CmifContext& c) override {
        if (!s_->kernel) {
            s_->kernel = &c.kernel;
            std::weak_ptr<NvState> w = s_;
            kernel::Kernel* k = &c.kernel;
            s_->gpu->clock_ns = [k] { const u64 t = k->SharedTicks(); return t / 12 * 625 + t % 12 * 625 / 12; }; // 19.2 MHz ticks -> ns
            s_->gpu->syncpoints.on_increment = [w](u32 id, u32 value) {
                auto s = w.lock();
                if (!s) return;
                for (const auto& f : s->gpu->syncpoints.listeners) f(id, value);
                for (const auto& file : s->events) if (const auto slots = file.lock()) for (CtrlEvent& e : *slots)
                    if (e.armed && e.syncpoint == id && gpu::Syncpoints::ValueReached(value, e.threshold)) {
                        e.armed = false;
                        s->kernel->SignalEvent(*e.event);
                    }
            };
            const auto tell = [k, thread = s_->thread](const std::string& what) {
                if (thread) k->Post([k, what] { k->Notice(what); });
                else k->Notice(what);
            };
            s_->gpu->on_unknown = tell;
            // (for a Switch 2 game always: that support is young, and one draw left out - and named in the report - says more than a stop)
            if (k->keep_going() || c.client.switch2) s_->gpu->on_refusal = [tell, last = std::string()](const std::string& what) mutable { // (often the same one, draw after draw)
                if (last != what) tell(last = what);
                return true;
            };
            if (!s_->thread && c.client.switch2) // (with a thread of its own the GPU looks itself)
                k->AddHostTimer(1920, [w, k] { if (const auto s = w.lock(); s && s->gpu->polls()) if (std::string gap; !s->gpu->Run(gap)) k->Notice(gap); });
            k->gpu_waits = [w] { const auto s = w.lock(); return s ? s->gpu->Waits() : std::string("no graphics processor"); };
            if (s_->thread) {
                s_->gpu->StartThread([k](std::function<void()> f) { k->Post(std::move(f)); }, [k](bool on) { k->host_work += on ? 1 : -1; });
                k->AtShutdown([g = s_->gpu] { g->StopThread(); });
            }
        }
        switch (c.command) {
        case 0: return Open(c);
        case 1: return DoIoctl(c, 0);
        case 11: return DoIoctl(c, 2);
        case 12: return DoIoctl(c, 3);
        case 2: { // Close(fd) -> error
            u32 fd = 0;
            if (!c.In(0, fd)) return c.Gap("nvdrv Close without an fd");
            c.Out<u32>(fds_.erase(fd) ? NvSuccess : NvBadValue);
            return HandlerStatus::Replied;
        }
        case 3: { // Initialize(transfer memory size) + process and transfer memory handles
            u32 size = 0;
            if (!c.In(0, size) || c.in_copy.size() != 2) return c.Gap("nvdrv Initialize without its size and two handles");
            auto tm = std::dynamic_pointer_cast<kernel::TransferMemory>(c.in_copy[1]);
            if (!tm || c.in_copy[0]->type() != kernel::ObjectType::Process) return c.Gap("nvdrv Initialize: handles are not a process and a transfer memory");
            if (tm->size < size) return c.Gap("nvdrv Initialize: transfer memory smaller than the size given");
            lent_ = tm; // until the program closes its sessions: libnx waits for that before it goes on
            s_->initialized = true;
            c.Out<u32>(NvSuccess);
            return HandlerStatus::Replied;
        }
        case 4: { // QueryEvent(fd, event id) -> copy handle, error
            u32 fd = 0, id = 0;
            if (!c.In(0, fd) || !c.In(4, id)) return c.Gap("nvdrv QueryEvent arguments");
            auto it = fds_.find(fd);
            if (it == fds_.end()) { c.Out<u32>(NvBadValue); return HandlerStatus::Replied; }
            u32 error = NvSuccess;
            std::string gap;
            auto ev = it->second->Event(id, error, gap);
            if (!ev && !gap.empty()) return c.Gap(gap);
            if (ev) c.out_copy.push_back(ev);
            c.Out<u32>(error);
            return HandlerStatus::Replied;
        }
        case 8: // SetAruid(aruid) with the client's PID
            if (!c.request.send_pid) return c.Gap("nvdrv SetAruid without a PID descriptor");
            c.Out<u32>(NvSuccess);
            return HandlerStatus::Replied;
        case 13: { // SetGraphicsFirmwareMemoryMarginEnabled(bool)
            u8 v = 0;
            if (!c.In(0, v)) return c.Gap("SetGraphicsFirmwareMemoryMarginEnabled argument");
            s_->firmware_margin = v != 0;
            return HandlerStatus::Replied;
        }
        default: return HandlerStatus::NotImplemented;
        }
    }

private:
    void VideoEngines(kernel::Kernel& k) {
        if (s_->host1x) return;
        s_->host1x = std::make_shared<video::Host1x>(s_->gpu);
        if (!s_->thread) { s_->host1x->report = [&k](const std::string& m) { k.Notice(m); }; return; }
        s_->host1x->report = [&k](const std::string& m) { k.Post([&k, m] { k.Notice(m); }); };
        s_->host1x->Start([&k](bool on) { k.host_work += on ? 1 : -1; });
        k.AtShutdown([h = std::weak_ptr<video::Host1x>(s_->host1x)] { if (auto p = h.lock()) p->Stop(); });
    }
    HandlerStatus Open(CmifContext& c) {
        std::vector<u8> b;
        if (!c.ReadInBuffer(0, b, true)) return c.Gap("nvdrv Open: the path buffer is not readable");
        const std::string path(reinterpret_cast<const char*>(b.data()), strnlen(reinterpret_cast<const char*>(b.data()), b.size()));
        // switchbrew documents no result for Open before Initialize, so NEXUS reports it. (The Switch 2 hands the session out ready.)
        if (!s_->initialized && !c.client.switch2) return c.Gap("nvdrv Open(\"" + path + "\") before Initialize");
        DevicePtr d;
        if (path == "/dev/nvmap") d = std::make_shared<NvMap>(s_);
        else if (path == "/dev/nvhost-ctrl") d = std::make_shared<Ctrl>(s_);
        else if (path == "/dev/nvhost-ctrl-gpu") d = std::make_shared<CtrlGpu>(s_);
        else if (path == "/dev/nvhost-gpu") d = std::make_shared<ChannelDevice>(s_, c.client.switch2);
        else if (path == "/dev/nvhost-tsg-gpu" && c.client.switch2) d = std::make_shared<ChannelGroup>(s_);
        else if (path == "/dev/nvhost-nvdec" || path == "/dev/nvhost-vic" || path == "/dev/nvhost-nvjpg") { // (nvjpg: opened by some games; its work is told, not done)
            VideoEngines(c.kernel);
            const bool vic = path == "/dev/nvhost-vic";
            d = path == "/dev/nvhost-nvjpg" ? std::make_shared<VideoChannel>(s_, "/dev/nvhost-nvjpg", 0xC0) : std::make_shared<VideoChannel>(s_, vic ? "/dev/nvhost-vic" : "/dev/nvhost-nvdec", vic ? 0x5D : 0xF0);
        } else if (path == "/dev/nvhost-as-gpu") {
            auto as = std::make_shared<AsGpu>(s_);
            as->find_channel = [this](u32 fd) -> ChannelDevice* {
                auto it = fds_.find(fd);
                return it == fds_.end() ? nullptr : dynamic_cast<ChannelDevice*>(it->second.get());
            };
            d = as;
        } else {
            return c.Gap("nvdrv device \"" + path + "\" is not implemented in NEXUS");
        }
        const u32 fd = next_fd_++;
        fds_[fd] = d;
        c.Out<u32>(fd);
        c.Out<u32>(NvSuccess);
        c.kernel.Trace("nvdrv: opened " + path + " as fd " + std::to_string(fd));
        return HandlerStatus::Replied;
    }

    // form 0: Ioctl (in, out); 2: Ioctl2 (in, extra in, out); 3: Ioctl3 (in, out, extra out)
    HandlerStatus DoIoctl(CmifContext& c, int form) {
        u32 fd = 0, request = 0;
        if (!c.In(0, fd) || !c.In(4, request)) return c.Gap("nvdrv Ioctl arguments");
        Io io{c, request & 0xFF, (request >> 8) & 0xFF, (request >> 16) & 0x3FFF, request >> 30, {}, {}, {}, {}};
        auto it = fds_.find(fd);
        if (it == fds_.end()) { c.Out<u32>(NvBadValue); return HandlerStatus::Replied; }
        io.arg.assign(io.size, 0);
        if (io.dir & 1) {
            std::vector<u8> in;
            if (!c.ReadAutoBuffer(0, in)) return c.Gap("nvdrv Ioctl input buffer not readable");
            std::memcpy(io.arg.data(), in.data(), std::min(in.size(), io.arg.size()));
        }
        if (form == 2 && !c.ReadAutoBuffer(1, io.extra_in)) return c.Gap("nvdrv Ioctl2 extra buffer not readable");
        if (form == 3) io.extra_out.assign(static_cast<size_t>(std::min<u64>(c.AutoBufferSize(1, true), 1u << 20)), 0);
        // Ioctl via the cloned session (libnx routes some requests there) reaches the same object
        if (io.type == 0x48 && io.nr == 0x01) { // SET_NVMAP_FD: the fd must be an nvmap
            const u32 nfd = io.Get<u32>(0);
            auto n = fds_.find(nfd);
            if (n == fds_.end() || !dynamic_cast<NvMap*>(n->second.get())) { c.Out<u32>(NvBadValue); return HandlerStatus::Replied; }
            if (auto* ch = dynamic_cast<ChannelDevice*>(it->second.get())) ch->nvmap_fd = nfd;
        }
        const std::vector<u8> asked = io.arg;
        const u32 err = it->second->Ioctl(io);
        if (c.kernel.on_trace) Note(c.kernel, *it->second, io, asked, err);
        if (err == kGap) return c.Gap(std::string(it->second->Path()) + ": " + io.gap);
        if (err == NvSuccess) {
            size_t n = 0;
            if ((io.dir & 2) && !c.WriteAutoBuffer(0, io.arg.data(), io.arg.size(), &n)) return c.Gap("nvdrv Ioctl output buffer not writable");
            if (form == 3 && !io.extra_out.empty() && !c.WriteAutoBuffer(1, io.extra_out.data(), io.extra_out.size(), &n))
                return c.Gap("nvdrv Ioctl3 extra output buffer not writable");
        } else if ((io.dir & 2) && io.nr == 0x1D && io.type == 0) {
            size_t n = 0; // EVENT_WAIT's failure value goes back to the client
            c.WriteAutoBuffer(0, io.arg.data(), io.arg.size(), &n);
        }
        c.Out<u32>(err);
        return HandlerStatus::Replied;
    }

    // The driver's answers, for the report: each refusal, and what each kind of call was given and answered the first times
    void Note(kernel::Kernel& k, const Device& d, const Io& io, const std::vector<u8>& asked, u32 err) {
        const u32 key = (io.type << 8) | io.nr;
        u32& times = noted_[{d.Path(), key}];
        if (err == NvTimeout) return; // (the answer to a wait that has begun)
        if (err == NvSuccess ? times >= 24 : refused_ >= 200) return;
        ++(err == NvSuccess ? times : refused_);
        const auto words = [](const std::vector<u8>& v) {
            std::string t;
            for (size_t at = 0; at + 4 <= std::min<size_t>(v.size(), 0x30); at += 4) { u32 w; std::memcpy(&w, v.data() + at, 4); char b[12]; std::snprintf(b, sizeof b, " %x", w); t += b; }
            return t;
        };
        k.Trace(std::string("nvdrv: ") + (d.Path() + 5) + " " + IoName(io).substr(17) + (err == NvSuccess ? "" : err == kGap ? " NOT KNOWN" : " REFUSED with " + std::to_string(err)) + ":" + words(asked) + " ->" + words(io.arg));
    }
    std::map<std::pair<std::string, u32>, u32> noted_;
    u32 refused_ = 0;

    std::string name_;
    std::shared_ptr<NvState> s_;
    std::map<u32, DevicePtr> fds_;
    std::shared_ptr<kernel::TransferMemory> lent_; // (NEXUS needs no memory of the program's for this)
    u32 next_fd_ = 1;
};

} // namespace

std::shared_ptr<void> MakeNvState(std::shared_ptr<gpu::Gpu> gpu, bool thread) {
    auto s = std::make_shared<NvState>();
    s->gpu = std::move(gpu);
    s->thread = thread;
    return s;
}
std::shared_ptr<kernel::ServiceObject> MakeNvdrv(const std::string& name, std::shared_ptr<void> state) {
    return std::make_shared<NvDrv>(name, std::static_pointer_cast<NvState>(state));
}

} // namespace nexus::horizon
