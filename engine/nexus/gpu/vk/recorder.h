// SPDX-License-Identifier: GPL-3.0-or-later
// The driver's part of recording, on a thread of its own. The renderer calls the functions of its table as ever; for vkCmd* functions the
// table has ones that only write down what they were asked, and this thread asks the driver, in the same order: the renderer goes on with
// the next draw meanwhile. Submissions go the same way. (In Final Fantasy Resonance's heavy pictures, 1106 draws in 72 ms with test build
// 32, the driver's part of recording and submitting was about 9 % of the thread that everything else waits for.)
//
// The command buffer that the renderer is given is not one of the driver's but this object: nobody but these functions may look at it.
// Original NEXUS code.
#pragma once

#include <atomic>
#include <cstring>
#include <type_traits>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>

#include "common/types.h"
#include "gpu/vk/vk.h"

namespace nexus::gpu::vk {

struct CommandExtensions { // of the driver, or null
    PFN_vkCmdSetCheckpointNV set_checkpoint = nullptr;
    PFN_vkCmdDrawMeshTasksEXT draw_mesh = nullptr;
    PFN_vkCmdSetDiscardRectangleEXT discard_rectangles = nullptr;
    PFN_vkCmdBindTransformFeedbackBuffersEXT bind_feedback = nullptr;
    PFN_vkCmdBeginTransformFeedbackEXT begin_feedback = nullptr;
    PFN_vkCmdEndTransformFeedbackEXT end_feedback = nullptr;
};

class Recorder {
public:
    // Changes the vkCmd* functions of both tables to ones that take cmd() and write down.
    Recorder(Functions& f, CommandExtensions& x, VkQueue queue, std::mutex& queue_lock);
    ~Recorder(); // (what was written down is done first)
    Recorder(const Recorder&) = delete;
    Recorder& operator=(const Recorder&) = delete;

    VkCommandBuffer cmd() { return reinterpret_cast<VkCommandBuffer>(this); }
    void Begin(VkCommandBuffer real); // the commands from here on go to this one, which has completed what it was submitted for
    struct Submission { VkFence fence = VK_NULL_HANDLE; VkSemaphore wait = VK_NULL_HANDLE; VkPipelineStageFlags stage = 0; VkSemaphore signal = VK_NULL_HANDLE; };
    void Submit(const Submission& s, u64 number); // ends it
    bool Submitted(u64 number) const { return submitted_.load(std::memory_order_acquire) >= number; }
    void WaitFor(u64 number);                     // until that submission was handed to the driver (or could not be)
    VkResult failed() const { return static_cast<VkResult>(failed_.load(std::memory_order_acquire)); } // the first submission that could not be
    u64 stalls() const { return stalls_; } // how often there was no room left to write

    // What is written down: a function, how many words follow, and those.
    struct Reader;
    template <typename T> static constexpr size_t Words(size_t n) { return (n * sizeof(T) + 7) / 8; }
    class Writer {
    public:
        Writer(Recorder& r, void (*run)(Recorder&, Reader&), size_t words) : r_(r), p_(r.Room(words + 2)) { p_[0] = reinterpret_cast<u64>(run); p_[1] = words + 2; at_ = p_ + 2; }
        ~Writer() { r_.Written(p_[1]); }
        template <typename T> void Put(const T& v) { static_assert(std::is_trivially_copyable_v<T>); std::memcpy(at_, &v, sizeof v); at_ += Words<T>(1); }
        template <typename T> void Put(const T* v, size_t n) { *at_++ = v != nullptr; if (v) { std::memcpy(at_, v, n * sizeof(T)); at_ += Words<T>(n); } }
    private:
        Recorder& r_;
        u64* p_;
        u64* at_;
    };
    template <typename T> static size_t Room(const T* v, size_t n) { return 1 + (v ? Words<T>(n) : 0); }
    struct Reader {
        const u64* at;
        template <typename T> T Get() { T v; std::memcpy(&v, at, sizeof v); at += Words<T>(1); return v; }
        template <typename T> const T* Get(size_t n) { if (!*at++) return nullptr; const T* const v = reinterpret_cast<const T*>(at); at += Words<T>(n); return v; }
    };
    const Functions& real() const { return real_; }
    const CommandExtensions& extensions() const { return more_; }
    VkCommandBuffer now() const { return now_; } // on the thread: the driver's

private:
    static constexpr size_t kWords = size_t{1} << 20; // 8 MiB
    u64* Room(size_t words);
    void Written(u64 words);
    void Work();
    void Wake();
    Functions real_;
    CommandExtensions more_;
    VkQueue queue_;
    std::mutex& queue_lock_;
    std::unique_ptr<u64[]> ring_;
    u64 head_ = 0;    // the renderer's: words written since the start, those left out at the end of the ring included
    u64 told_ = 0;    // of them, published
    u64 stalls_ = 0;
    alignas(64) std::atomic<u64> written_{0};
    alignas(64) std::atomic<u64> done_{0};
    std::atomic<u64> submitted_{0};
    std::atomic<i32> failed_{VK_SUCCESS};
    std::atomic<bool> asleep_{false}, stop_{false};
    std::mutex m_;
    std::condition_variable work_, news_;
    std::atomic<u32> waiting_{0};
    VkCommandBuffer now_ = VK_NULL_HANDLE;
    bool begun_ = false;
    std::thread thread_;
};

} // namespace nexus::gpu::vk
