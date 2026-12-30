// SPDX-License-Identifier: GPL-3.0-or-later
// The recorder's thread (gpu/vk/recorder.h) with a driver that only notes what it is asked: everything arrives, whole and in order,
// however the two threads run beside each other, and nobody sleeps for good.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <thread>
#include <vector>

#include "gpu/vk/recorder.h"

using namespace nexus;
using namespace nexus::gpu::vk;

namespace {
int checks = 0, failures = 0;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL " __VA_ARGS__); std::printf("\n"); } } while (0)

std::vector<u64> asked; // by the recorder's thread; looked at when it has handed over
VkCommandBuffer current;
std::atomic<u64> submissions{0};
bool refuse = false;
void Note(std::initializer_list<u64> v) { asked.insert(asked.end(), v); }
template <typename H> u64 Number(H h) { return reinterpret_cast<u64>(h); }
template <typename H> H Handle(u64 n) { return reinterpret_cast<H>(n); }

VKAPI_ATTR VkResult VKAPI_CALL Begin(VkCommandBuffer c, const VkCommandBufferBeginInfo*) { current = c; Note({1, Number(c)}); return VK_SUCCESS; }
VKAPI_ATTR VkResult VKAPI_CALL End(VkCommandBuffer c) { Note({2, Number(c)}); return VK_SUCCESS; }
VKAPI_ATTR VkResult VKAPI_CALL Queue(VkQueue, uint32_t n, const VkSubmitInfo* s, VkFence f) { Note({3, n, Number(s->pCommandBuffers[0]), Number(f), s->waitSemaphoreCount, s->signalSemaphoreCount}); ++submissions; return refuse ? VK_ERROR_DEVICE_LOST : VK_SUCCESS; }
VKAPI_ATTR void VKAPI_CALL Draw(VkCommandBuffer c, uint32_t a, uint32_t b, uint32_t d, uint32_t e) { Note({4, c == current, a, b, d, e}); }
VKAPI_ATTR void VKAPI_CALL Fill(VkCommandBuffer, VkBuffer b, VkDeviceSize o, VkDeviceSize n, uint32_t v) { Note({5, Number(b), o, n, v}); }
VKAPI_ATTR void VKAPI_CALL Push(VkCommandBuffer, VkPipelineLayout l, VkShaderStageFlags s, uint32_t o, uint32_t n, const void* v) { Note({6, Number(l), s, o, n}); for (u32 k = 0; k < n; ++k) Note({static_cast<const u8*>(v)[k]}); }
VKAPI_ATTR void VKAPI_CALL Barrier(VkCommandBuffer, VkPipelineStageFlags a, VkPipelineStageFlags b, VkDependencyFlags, uint32_t nm, const VkMemoryBarrier* m, uint32_t nb, const VkBufferMemoryBarrier* p, uint32_t ni, const VkImageMemoryBarrier* i) {
    Note({7, a, b, nm, nb, ni, nb ? 1u : u64{p == nullptr}});
    for (u32 k = 0; k < nm; ++k) Note({m[k].srcAccessMask, m[k].dstAccessMask});
    for (u32 k = 0; k < ni; ++k) Note({Number(i[k].image), static_cast<u64>(i[k].newLayout), i[k].subresourceRange.layerCount});
}
VKAPI_ATTR void VKAPI_CALL Copies(VkCommandBuffer, VkBuffer a, VkBuffer b, uint32_t n, const VkBufferCopy* v) { Note({8, Number(a), Number(b), n}); for (u32 k = 0; k < n; ++k) Note({v[k].srcOffset, v[k].dstOffset, v[k].size}); }
VKAPI_ATTR void VKAPI_CALL Sets(VkCommandBuffer, VkPipelineBindPoint p, VkPipelineLayout l, uint32_t first, uint32_t n, const VkDescriptorSet* s, uint32_t dn, const uint32_t* d) { Note({9, static_cast<u64>(p), Number(l), first, n, dn, u64{d == nullptr}}); for (u32 k = 0; k < n; ++k) Note({Number(s[k])}); }
VKAPI_ATTR void VKAPI_CALL Pass(VkCommandBuffer, const VkRenderPassBeginInfo* i, VkSubpassContents) { Note({10, Number(i->renderPass), i->renderArea.extent.width, i->clearValueCount}); for (u32 k = 0; k < i->clearValueCount; ++k) Note({i->pClearValues[k].color.uint32[2]}); }
VKAPI_ATTR void VKAPI_CALL Views(VkCommandBuffer, uint32_t first, uint32_t n, const VkViewport* v) { Note({11, first, n}); for (u32 k = 0; k < n; ++k) Note({static_cast<u64>(v[k].width)}); }

// The same calls, noted at once or through the recorder.
void Some(const Functions& f, VkCommandBuffer c, std::mt19937& rnd) {
    const auto n = [&](u32 most) { return static_cast<u32>(rnd() % most); };
    switch (n(9)) {
    case 0: case 1: { const u32 a = rnd(), b = rnd(), d = rnd(), e = rnd(); f.vkCmdDraw(c, a, b, d, e); break; }
    case 2: { const u64 a = rnd() + 1ull, b = u64{rnd()} << 20; f.vkCmdFillBuffer(c, Handle<VkBuffer>(a), b, 64, rnd()); break; }
    case 3: { u8 v[256]; const u32 k = n(256); for (u32 i = 0; i < k; ++i) v[i] = static_cast<u8>(rnd()); f.vkCmdPushConstants(c, Handle<VkPipelineLayout>(7), 1, 0, k, v); break; }
    case 4: {
        VkMemoryBarrier m[3]{}; VkImageMemoryBarrier i[40]{};
        const u32 nm = n(4), ni = n(41);
        for (u32 k = 0; k < nm; ++k) m[k].srcAccessMask = rnd();
        for (u32 k = 0; k < ni; ++k) { i[k].image = Handle<VkImage>(rnd()); i[k].subresourceRange.layerCount = rnd(); }
        f.vkCmdPipelineBarrier(c, 1, 2, 0, nm, m, 0, nullptr, ni, ni ? i : nullptr);
        break;
    }
    case 5: { std::vector<VkBufferCopy> v(n(8) ? n(20) : n(3000)); for (auto& k : v) k = {rnd(), rnd(), rnd()}; f.vkCmdCopyBuffer(c, Handle<VkBuffer>(1), Handle<VkBuffer>(2), static_cast<u32>(v.size()), v.data()); break; }
    case 6: { VkDescriptorSet s[2] = {Handle<VkDescriptorSet>(rnd()), Handle<VkDescriptorSet>(rnd())}; f.vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_COMPUTE, Handle<VkPipelineLayout>(3), 0, 1 + n(2), s, 0, nullptr); break; }
    case 7: { VkClearValue v[9]; for (auto& k : v) k.color.uint32[2] = rnd(); VkRenderPassBeginInfo i{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO}; i.renderPass = Handle<VkRenderPass>(5); i.renderArea.extent.width = rnd(); i.clearValueCount = n(10); i.pClearValues = v; f.vkCmdBeginRenderPass(c, &i, VK_SUBPASS_CONTENTS_INLINE); break; }
    default: { VkViewport v[16]{}; for (auto& k : v) k.width = static_cast<float>(rnd() % 4096); f.vkCmdSetViewport(c, 0, n(17), v); }
    }
}
} // namespace

int main() {
    Functions fake;
    fake.vkBeginCommandBuffer = Begin; fake.vkEndCommandBuffer = End; fake.vkQueueSubmit = Queue; fake.vkCmdDraw = Draw; fake.vkCmdFillBuffer = Fill; fake.vkCmdPushConstants = Push;
    fake.vkCmdPipelineBarrier = Barrier; fake.vkCmdCopyBuffer = Copies; fake.vkCmdBindDescriptorSets = Sets; fake.vkCmdBeginRenderPass = Pass; fake.vkCmdSetViewport = Views;
    std::mutex queue_lock;
    std::thread([] { std::this_thread::sleep_for(std::chrono::seconds(240)); std::printf("FAIL the recorder and its user wait for each other\n"); std::fflush(stdout); std::_Exit(1); }).detach();
    u64 calls = 0;
    for (u32 seed = 1; seed <= 12; ++seed) {
        std::mt19937 rnd(seed);
        std::vector<u64> want;
        asked.clear();
        { // what is to come out: the same calls, asked at once
            std::mt19937 r = rnd;
            for (u32 batch = 1; batch <= 400; ++batch) {
                Begin(Handle<VkCommandBuffer>(100 + batch % 7), nullptr);
                for (u32 k = r() % 200; k; --k) { Some(fake, current, r); (void)r(); }
                End(current);
                const VkSubmitInfo s{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, batch % 3 == 0, nullptr, nullptr, 1, &current, batch % 5 == 0, nullptr};
                Queue(VK_NULL_HANDLE, 1, &s, Handle<VkFence>(batch));
            }
            want.swap(asked);
        }
        Functions f = fake;
        CommandExtensions x;
        Recorder rec(f, x, VK_NULL_HANDLE, queue_lock);
        std::mt19937 pause(seed * 77);
        for (u32 batch = 1; batch <= 400; ++batch) {
            rec.Begin(Handle<VkCommandBuffer>(100 + batch % 7));
            for (u32 k = rnd() % 200; k; --k) {
                Some(f, rec.cmd(), rnd);
                ++calls;
                const u32 p = rnd();
                if (seed % 3 && p % 97 == 0) { // about as long as the other thread looks before it sleeps
                    const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(pause() % 130);
                    while (std::chrono::steady_clock::now() < until) {}
                }
            }
            rec.Submit({Handle<VkFence>(batch), batch % 3 == 0 ? Handle<VkSemaphore>(1) : VK_NULL_HANDLE, 1, batch % 5 == 0 ? Handle<VkSemaphore>(2) : VK_NULL_HANDLE}, batch);
            if (pause() % 4 == 0) rec.WaitFor(batch - pause() % std::min(batch, 3u));
        }
        rec.WaitFor(400);
        CHECK(asked == want, "seed %u: %zu words of %zu, or others", seed, asked.size(), want.size());
        CHECK(rec.failed() == VK_SUCCESS, "seed %u: failed", seed);
    }
    { // very small pieces of work, each waited for, at the moment when the other thread goes to sleep, on a busy computer (one that woke
      // and slept again while it was being woken stayed asleep once)
        Functions f = fake;
        CommandExtensions x;
        Recorder rec(f, x, VK_NULL_HANDLE, queue_lock);
        std::atomic<bool> over{false};
        std::vector<std::thread> busy;
        for (u32 k = 0; k < 2 * std::max(2u, std::thread::hardware_concurrency()); ++k) busy.emplace_back([&over] { while (!over) for (volatile int i = 0; i < 1000;) i = i + 1; });
        std::mt19937 rnd(5);
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(8);
        u64 n = 0;
        while (std::chrono::steady_clock::now() < end) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(50 + rnd() % 25);
            while (std::chrono::steady_clock::now() < until) {}
            rec.Begin(Handle<VkCommandBuffer>(9));
            for (u32 k = rnd() % 60; k; --k) f.vkCmdDraw(rec.cmd(), 1, 2, 3, 4);
            rec.Submit({}, ++n);
            if (rnd() % 2) rec.WaitFor(n);
            if (n % 8192 == 0) { rec.WaitFor(n); asked.clear(); }
        }
        rec.WaitFor(n);
        over = true;
        for (auto& t : busy) t.join();
        CHECK(submissions >= n, "%llu of %llu", static_cast<unsigned long long>(submissions.load()), static_cast<unsigned long long>(n));
        calls += n;
    }
    { // a driver that takes nothing any more: told, and nobody waits for it
        Functions f = fake;
        CommandExtensions x;
        refuse = true;
        Recorder rec(f, x, VK_NULL_HANDLE, queue_lock);
        for (u64 n = 1; n <= 3; ++n) { rec.Begin(Handle<VkCommandBuffer>(9)); f.vkCmdDraw(rec.cmd(), 1, 2, 3, 4); rec.Submit({}, n); }
        const u64 before = submissions;
        rec.WaitFor(3);
        CHECK(rec.failed() == VK_ERROR_DEVICE_LOST, "a refused submission is told");
        CHECK(submissions <= before + 1, "nothing more is submitted after it");
    }
    std::printf("recorder: %d checks, %d failures; %llu calls\n", checks, failures, static_cast<unsigned long long>(calls));
    std::fflush(stdout);
    std::_Exit(failures != 0);
}
