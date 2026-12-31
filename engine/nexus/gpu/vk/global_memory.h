// SPDX-License-Identifier: GPL-3.0-or-later
// Guest global memory for shaders (LDG/STG/ATOM/RED). Original NEXUS code.
//
// Shaders translate a guest GPU address through a page table (gpu/vk/global_pages.h). Two ways to fill it:
//
// - GuestMemoryView (when the device has VK_EXT_external_memory_host): guest memory is used in
//   place. Every GPU mapping is resolved to the host allocations behind it (GuestMemory::HostRuns),
//   the parts of the allocations that are mapped are imported (in pieces up to maxMemoryAllocationSize), and the table lists
//   every host-backed run of every mapping. Nothing is copied: what shaders write is in guest
//   memory when the work finishes. Any address in any mapping works, whether or not the compiler
//   traced it to a base pointer, and accesses cross from one mapping or buffer into the next. The
//   table is rebuilt only when the GPU address space or a guest memory's mappings changed.
// - Copies (no host import): for each base pointer the compiler traced (gpu/shader/global_bases.h),
//   the whole GPU mapping that contains it is copied to a device buffer before the work and back
//   after work that stores. There is no fixed size cap; a mapping larger than the device's
//   maxMemoryAllocationSize is refused with both sizes named.
#pragma once

#include <chrono>
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/guest_memory.h"
#include "gpu/renderer.h"
#include "gpu/vk/device.h"
#include "gpu/vk/global_pages.h"

namespace nexus::gpu::vk {

class GuestMemoryView {
public:
    explicit GuestMemoryView(Device& dev) : dev_(dev), all_(!dev.caps().direct_images) { Measure(); } // (programs leave no addresses behind there)
    ~GuestMemoryView();
    GuestMemoryView(const GuestMemoryView&) = delete;
    GuestMemoryView& operator=(const GuestMemoryView&) = delete;

    bool available() const { return dev_.caps().host_import; }
    // Brings the table up to date with `as`. The scratch area is cleared every time.
    std::string Prepare(AddressSpace& as);
    // An operation starts. What Find gives, and the table, stay for all of it: Prepare looks at the mappings once.
    void BeginOperation();
    // Only what somebody asks for is taken in, in steps of 32 MiB: a driver keeps all that it takes in the computer's memory. The
    // rest is not in the table, and a program that gets there all the same (through a pointer that could not be traced) reads zeros
    // and leaves the address behind: that part is there from the next operation on.
    void Want(const AddressSpace& as, u64 gpu_addr, u64 size);
    // (a program that can write anywhere: everything, as long as that is within the budget)
    void WantAll(u64 program) { if (!all_) { all_ = changed_ = true; all_for_ = program; } }
    // How much may be taken in. What is taken in cannot be moved to the disk by the system, and takes room even where the game never
    // used it: a program that writes anywhere had all of a Switch 2 game's 7 GB taken in, and a computer with 16 GB stood still.
    // What was not asked for the longest goes first. The budget is a part of the computer's memory; when that runs out, what was not asked
    // for in the last seconds goes as well, but never what the pictures now being made use. (Ocarina of Time's world uses more than what was
    // left of the budget then, 400 MB: its parts were given back and taken in again 30 to 79 times in each picture, for 2 to 5 seconds.)
    u64 budget() const { return budget_; }
    void SetBudget(u64 bytes) { budget_ = bytes; fixed_ = true; changed_ = true; }
    // Tests: as if the computer had this much memory, and this much of it left (0: as it is).
    void Pretend(u64 installed, u64 left) { pretend_ = {installed, left}; measured_ = {}; }
    void PretendLater(std::chrono::seconds s) { later_ += s; measured_ = {}; }
    u64 given_back() const { return given_back_; } // steps that went for others
    // Find, after asking for it.
    u64 Reach(AddressSpace& as, u64 gpu_addr, u64 size);
    bool Reach(AddressSpace& as, u64 gpu_addr, u64 size, VkBuffer& buffer, VkDeviceSize& offset);
    struct Piece { VkBuffer buffer; VkDeviceSize offset, size, at; }; // `at`: bytes from the start of the range
    // In as many buffers as it takes: added to `out`, in order. What is not mapped is left out (memory of a texture or a heap that the
    // game fills as it goes has holes).
    bool Reach(AddressSpace& as, u64 gpu_addr, u64 size, std::vector<Piece>& out);
    u64 late() const { return late_; }       // parts that a program asked for itself
    u64 all_for() const { return all_for_; } // the program because of which everything is taken in (0: it is not)
    // The device's address of [gpu_addr, gpu_addr + size) when that is one piece for it (after Prepare); otherwise 0.
    u64 Find(u64 gpu_addr, u64 size) const;
    bool Find(u64 gpu_addr, u64 size, VkBuffer& buffer, VkDeviceSize& offset) const; // the same as a place in an imported buffer
    bool FindHost(u64 device_address, u64 size, VkBuffer& buffer, VkDeviceSize& offset) const; // by the device's address: false, it is no guest memory
    // GPU address, bytes, the device's address; the imported buffer and the place in it
    struct Entry { u64 base, size, host; VkBuffer buffer = VK_NULL_HANDLE; VkDeviceSize offset = 0; };
    VkDescriptorBufferInfo table() const { return {table_.buffer, 0, table_.size}; }

    struct Stats {
        u64 rebuilds = 0;       // times the table was built
        u64 ranges = 0;         // ranges in the current table
        u64 imports = 0;        // imported pieces of host allocations held now
        u64 imported_bytes = 0; // their total size (host memory, not copies)
    };
    Stats stats() const;
    // What the device would not take in when the table was last built (empty: nothing). Programs read zeros there.
    std::string left_out;
    // Drops every import and the table (the next Prepare starts again).
    void Reset();

private:
    struct Import {
        Device::Buffer buf;
        std::shared_ptr<const void> owner; // keeps the host allocation alive while it is imported
        bool used = false;
    };
    std::string Rebuild(AddressSpace& as);
    std::string BuildTable(AddressSpace& as);
    void ReleaseUnused();
    const Entry* At(u64 gpu_addr, u64 size) const;
    void LookForMisses(const AddressSpace& as);
    static constexpr u32 kStep = 25; // log2 of the steps
    std::unordered_map<u64, u64> wanted_; // GPU addresses >> kStep, of as_ -> the operation that last asked for it
    void Touch(u64 gpu_addr, u64 size);
    void Measure();                  // the budget, and how long a part stays that nobody asks for, by the memory that the computer has left
    std::chrono::steady_clock::time_point Now() const { return std::chrono::steady_clock::now() + later_; }
    std::pair<u64, u64> pretend_{};
    std::chrono::seconds later_{0};
    std::deque<std::pair<std::chrono::steady_clock::time_point, u64>> when_; // which operation it was then
    u64 Since(std::chrono::milliseconds ago) const;                          // the first operation of the last `ago`
    std::chrono::milliseconds stays_{0};                                     // 0: until the budget is full
    u64 op_ = 1, touched_ = ~u64{0}, touched_op_ = 0;
    u64 budget_ = 0, takes_all_ = 0, given_back_ = 0; // `takes_all_`: up to this much everything is taken in when a program can reach anything
    bool fixed_ = false, took_all_ = false;
    std::chrono::steady_clock::time_point measured_{};
    std::vector<Import> leaving_;    // not used any more; the operation that goes on can still name them
    bool changed_ = false;
    u64 all_for_ = 0, late_ = 0;
    const AddressSpace* prepared_ = nullptr;
    std::vector<Entry> entries_; // of the table
    std::string failed_; // why there is no table for this state of the address space

    Device& dev_;
    bool all_;
    std::map<std::tuple<const u8*, u64, u64>, Import> imports_; // (allocation, where the piece begins in it, its size)
    static constexpr u64 kWhole = u64{32} << 20; // allocations up to this size are taken in whole
    static constexpr size_t kMostImports = 1500;
    u64 grain_ = u64{2} << 20; // the steps in which larger ones are taken in
    const AddressSpace* as_ = nullptr;
    u64 as_generation_ = 0;
    std::vector<std::pair<const nexus::GuestMemory*, u64>> memory_generations_;
    Device::Buffer table_, scratch_;
    PageTable pages_; // what is in table_
    u64 ranges_ = 0, rebuilds_ = 0;
};

// The global memory of one operation (a draw or a compute launch), through the view when it is
// available, otherwise through copies.
class GlobalWindows {
public:
    GlobalWindows(Device& dev, GuestMemoryView* view) : dev_(dev), view_(view && view->available() ? view : nullptr) {}
    ~GlobalWindows() { Destroy(); }
    GlobalWindows(const GlobalWindows&) = delete;
    GlobalWindows& operator=(const GlobalWindows&) = delete;

    // Adds the base pointers of one program, read from its bound constant buffers.
    std::string Add(const shader::CompiledShader& sh, const ConstantBufferBinding* cbufs, AddressSpace& as);
    // The memory of the program's storage images: `records` as ImageRecords gives them.
    std::string AddImages(const shader::CompiledShader& sh, const std::vector<u32>& records, AddressSpace& as);
    // The view: brings it up to date. Copies: copies the mappings into host-visible buffers.
    std::string Create(AddressSpace& as);
    void set_program(u64 p) { program_ = p; } // for the reasons
    // After the work: copies back (copies), or tells the guest memories' observers which mappings
    // may have changed (the view). Only when writes().
    std::string WriteBack(AddressSpace& as) const;
    void Destroy();

    // What the programs can reach in place: GPU ranges, or `all` when a pointer was not traced. A pointer
    // at a 16-byte slot of constant buffer 0 is taken as a storage buffer's descriptor { address, size }
    // (deko3d and NVN keep them there): its size bounds it; other pointers reach their whole mapping.
    // `rows`: such a whole mapping (InPlaceWrites::Add).
    struct Reach {
        u64 address = 0, size = 0;
        bool write = false, rows = false;
        u64 at = 0;                        // where the pointer of `rows` points
        std::pair<u32, u32> base{~0u, 0};  // of `shader`: the pointer (CompiledShader::global_bases)
        const shader::CompiledShader* shader = nullptr;
        bool sized = false;                // `address` and `size` are the buffer's own
        u64 device = 0;                    // it is in the graphics card's memory for this operation, there (not in place)
    };
    static u64 Reached(const AddressSpace& as, u64 addr, u64 size); // how much of it is mapped without a hole
    const std::vector<Reach>& reach() const { return reach_; }
    std::vector<Reach>& reach() { return reach_; }
    bool reach_all() const { return reach_all_; }
    bool writes_anywhere() const { return notify_all_; } // a store that was not traced

    bool in_place() const { return view_ != nullptr; }
    bool empty() const { return !used_; }
    bool writes() const { return writes_; }
    VkDescriptorBufferInfo table() const { return view_ ? view_->table() : VkDescriptorBufferInfo{table_.buffer, 0, table_.size}; }

private:
    struct Range { u64 base = 0, size = 0; Device::Buffer buf; };
    Device& dev_;
    GuestMemoryView* view_;
    std::vector<Range> ranges_;  // copies: mappings to copy; view: mappings to notify
    void AddRanges(const AddressSpace& as, u64 addr, u64 size);
    void AddTable(const shader::CompiledShader& sh, const ConstantBufferBinding& cb, u32 slot, u32 off, AddressSpace& as);
    std::vector<Reach> reach_;
    bool reach_all_ = false;     // view: an access through a pointer that was not traced
    bool notify_all_ = false;    // view: a store through a pointer that was not traced
    u64 program_ = 0;
    Device::Buffer table_, scratch_;
    bool used_ = false, writes_ = false;
};

} // namespace nexus::gpu::vk
