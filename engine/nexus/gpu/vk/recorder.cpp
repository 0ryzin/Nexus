// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu/vk/recorder.h"

#include <chrono>
#include <cstring>
#include <tuple>
#include <type_traits>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

#include "common/named_thread.h"

namespace nexus::gpu::vk {
namespace {

void Breath() {
#if defined(__x86_64__) || defined(_M_X64)
    _mm_pause();
#else
    std::this_thread::yield();
#endif
}
Recorder& Of(VkCommandBuffer c) { return *reinterpret_cast<Recorder*>(c); }
using R = Recorder::Reader;

// Functions without arrays: all of them the same way.
template <auto member, typename F> struct Plain;
template <auto member, typename... A> struct Plain<member, void(VKAPI_PTR*)(VkCommandBuffer, A...)> {
    static VKAPI_ATTR void VKAPI_CALL Write(VkCommandBuffer c, A... a) {
        Recorder::Writer w(Of(c), Run, (Recorder::Words<A>(1) + ... + 0));
        (w.Put(a), ...);
    }
    static void Run(Recorder& r, R& in) {
        std::tuple<A...> a{in.Get<A>()...}; // (in braces: from the left to the right)
        std::apply([&](A... v) {
            if constexpr (requires { r.real().*member; }) (r.real().*member)(r.now(), v...);
            else (r.extensions().*member)(r.now(), v...);
        }, a);
    }
};

VKAPI_ATTR void VKAPI_CALL BeginRenderPass(VkCommandBuffer c, const VkRenderPassBeginInfo* i, VkSubpassContents contents) { // (nothing chained to it is used)
    Recorder::Writer w(Of(c), [](Recorder& r, R& in) {
        VkRenderPassBeginInfo b = in.Get<VkRenderPassBeginInfo>();
        const VkSubpassContents s = in.Get<VkSubpassContents>();
        b.pNext = nullptr;
        b.pClearValues = in.Get<VkClearValue>(b.clearValueCount);
        r.real().vkCmdBeginRenderPass(r.now(), &b, s);
    }, Recorder::Words<VkRenderPassBeginInfo>(1) + 1 + Recorder::Room(i->pClearValues, i->clearValueCount));
    w.Put(*i); w.Put(contents); w.Put(i->pClearValues, i->clearValueCount);
}
VKAPI_ATTR void VKAPI_CALL BindDescriptorSets(VkCommandBuffer c, VkPipelineBindPoint point, VkPipelineLayout layout, uint32_t first, uint32_t n, const VkDescriptorSet* sets, uint32_t dn, const uint32_t* dynamic) {
    Recorder::Writer w(Of(c), [](Recorder& r, R& in) {
        const auto point = in.Get<VkPipelineBindPoint>();
        const auto layout = in.Get<VkPipelineLayout>();
        const auto first = in.Get<uint32_t>(), n = in.Get<uint32_t>(), dn = in.Get<uint32_t>();
        const auto* const sets = in.Get<VkDescriptorSet>(n);
        const auto* const dynamic = in.Get<uint32_t>(dn);
        r.real().vkCmdBindDescriptorSets(r.now(), point, layout, first, n, sets, dn, dynamic);
    }, 5 + Recorder::Room(sets, n) + Recorder::Room(dynamic, dn));
    w.Put(point); w.Put(layout); w.Put(first); w.Put(n); w.Put(dn); w.Put(sets, n); w.Put(dynamic, dn);
}
VKAPI_ATTR void VKAPI_CALL BindVertexBuffers(VkCommandBuffer c, uint32_t first, uint32_t n, const VkBuffer* b, const VkDeviceSize* o) {
    Recorder::Writer w(Of(c), [](Recorder& r, R& in) {
        const auto first = in.Get<uint32_t>(), n = in.Get<uint32_t>();
        const auto* const b = in.Get<VkBuffer>(n);
        const auto* const o = in.Get<VkDeviceSize>(n);
        r.real().vkCmdBindVertexBuffers(r.now(), first, n, b, o);
    }, 2 + Recorder::Room(b, n) + Recorder::Room(o, n));
    w.Put(first); w.Put(n); w.Put(b, n); w.Put(o, n);
}
// (first, count, array)
template <auto member, typename T> VKAPI_ATTR void VKAPI_CALL Several(VkCommandBuffer c, uint32_t first, uint32_t n, const T* v) {
    Recorder::Writer w(Of(c), [](Recorder& r, R& in) {
        const auto first = in.Get<uint32_t>(), n = in.Get<uint32_t>();
        const auto* const v = in.Get<T>(n);
        if constexpr (requires { r.real().*member; }) (r.real().*member)(r.now(), first, n, v);
        else (r.extensions().*member)(r.now(), first, n, v);
    }, 2 + Recorder::Room(v, n));
    w.Put(first); w.Put(n); w.Put(v, n);
}
VKAPI_ATTR void VKAPI_CALL SetBlendConstants(VkCommandBuffer c, const float v[4]) {
    Recorder::Writer w(Of(c), [](Recorder& r, R& in) { r.real().vkCmdSetBlendConstants(r.now(), in.Get<float>(4)); }, Recorder::Room(v, 4));
    w.Put(v, 4);
}
VKAPI_ATTR void VKAPI_CALL PushConstants(VkCommandBuffer c, VkPipelineLayout layout, VkShaderStageFlags stages, uint32_t offset, uint32_t size, const void* v) {
    Recorder::Writer w(Of(c), [](Recorder& r, R& in) {
        const auto layout = in.Get<VkPipelineLayout>();
        const auto stages = in.Get<VkShaderStageFlags>();
        const auto offset = in.Get<uint32_t>(), size = in.Get<uint32_t>();
        r.real().vkCmdPushConstants(r.now(), layout, stages, offset, size, in.Get<u8>(size));
    }, 4 + Recorder::Room(static_cast<const u8*>(v), size));
    w.Put(layout); w.Put(stages); w.Put(offset); w.Put(size); w.Put(static_cast<const u8*>(v), size);
}
VKAPI_ATTR void VKAPI_CALL PipelineBarrier(VkCommandBuffer c, VkPipelineStageFlags from, VkPipelineStageFlags to, VkDependencyFlags flags, uint32_t nm, const VkMemoryBarrier* m, uint32_t nb, const VkBufferMemoryBarrier* b,
                                           uint32_t ni, const VkImageMemoryBarrier* i) { // (nothing chained to them is used)
    Recorder::Writer w(Of(c), [](Recorder& r, R& in) {
        const auto from = in.Get<VkPipelineStageFlags>(), to = in.Get<VkPipelineStageFlags>();
        const auto flags = in.Get<VkDependencyFlags>();
        const auto nm = in.Get<uint32_t>(), nb = in.Get<uint32_t>(), ni = in.Get<uint32_t>();
        const auto* const m = in.Get<VkMemoryBarrier>(nm);
        const auto* const b = in.Get<VkBufferMemoryBarrier>(nb);
        const auto* const i = in.Get<VkImageMemoryBarrier>(ni);
        r.real().vkCmdPipelineBarrier(r.now(), from, to, flags, nm, m, nb, b, ni, i);
    }, 6 + Recorder::Room(m, nm) + Recorder::Room(b, nb) + Recorder::Room(i, ni));
    w.Put(from); w.Put(to); w.Put(flags); w.Put(nm); w.Put(nb); w.Put(ni); w.Put(m, nm); w.Put(b, nb); w.Put(i, ni);
}
VKAPI_ATTR void VKAPI_CALL CopyBufferToImage(VkCommandBuffer c, VkBuffer b, VkImage i, VkImageLayout l, uint32_t n, const VkBufferImageCopy* v) {
    Recorder::Writer w(Of(c), [](Recorder& r, R& in) {
        const auto b = in.Get<VkBuffer>(); const auto i = in.Get<VkImage>(); const auto l = in.Get<VkImageLayout>(); const auto n = in.Get<uint32_t>();
        r.real().vkCmdCopyBufferToImage(r.now(), b, i, l, n, in.Get<VkBufferImageCopy>(n));
    }, 4 + Recorder::Room(v, n));
    w.Put(b); w.Put(i); w.Put(l); w.Put(n); w.Put(v, n);
}
VKAPI_ATTR void VKAPI_CALL CopyImageToBuffer(VkCommandBuffer c, VkImage i, VkImageLayout l, VkBuffer b, uint32_t n, const VkBufferImageCopy* v) {
    Recorder::Writer w(Of(c), [](Recorder& r, R& in) {
        const auto b = in.Get<VkBuffer>(); const auto i = in.Get<VkImage>(); const auto l = in.Get<VkImageLayout>(); const auto n = in.Get<uint32_t>();
        r.real().vkCmdCopyImageToBuffer(r.now(), i, l, b, n, in.Get<VkBufferImageCopy>(n));
    }, 4 + Recorder::Room(v, n));
    w.Put(b); w.Put(i); w.Put(l); w.Put(n); w.Put(v, n);
}
VKAPI_ATTR void VKAPI_CALL CopyBuffer(VkCommandBuffer c, VkBuffer a, VkBuffer b, uint32_t n, const VkBufferCopy* v) {
    Recorder::Writer w(Of(c), [](Recorder& r, R& in) {
        const auto a = in.Get<VkBuffer>(), b = in.Get<VkBuffer>(); const auto n = in.Get<uint32_t>();
        r.real().vkCmdCopyBuffer(r.now(), a, b, n, in.Get<VkBufferCopy>(n));
    }, 3 + Recorder::Room(v, n));
    w.Put(a); w.Put(b); w.Put(n); w.Put(v, n);
}
struct Images { VkImage from; VkImageLayout from_layout; VkImage to; VkImageLayout to_layout; uint32_t n; };
template <auto member, typename T> VKAPI_ATTR void VKAPI_CALL Between(VkCommandBuffer c, VkImage a, VkImageLayout al, VkImage b, VkImageLayout bl, uint32_t n, const T* v) { // vkCmdCopyImage, vkCmdResolveImage
    Recorder::Writer w(Of(c), [](Recorder& r, R& in) { const Images i = in.Get<Images>(); (r.real().*member)(r.now(), i.from, i.from_layout, i.to, i.to_layout, i.n, in.Get<T>(i.n)); }, Recorder::Words<Images>(1) + Recorder::Room(v, n));
    w.Put(Images{a, al, b, bl, n}); w.Put(v, n);
}
VKAPI_ATTR void VKAPI_CALL BlitImage(VkCommandBuffer c, VkImage a, VkImageLayout al, VkImage b, VkImageLayout bl, uint32_t n, const VkImageBlit* v, VkFilter f) {
    Recorder::Writer w(Of(c), [](Recorder& r, R& in) {
        const Images i = in.Get<Images>();
        const auto f = in.Get<VkFilter>();
        r.real().vkCmdBlitImage(r.now(), i.from, i.from_layout, i.to, i.to_layout, i.n, in.Get<VkImageBlit>(i.n), f);
    }, Recorder::Words<Images>(1) + 1 + Recorder::Room(v, n));
    w.Put(Images{a, al, b, bl, n}); w.Put(f); w.Put(v, n);
}
VKAPI_ATTR void VKAPI_CALL ClearColorImage(VkCommandBuffer c, VkImage i, VkImageLayout l, const VkClearColorValue* colour, uint32_t n, const VkImageSubresourceRange* v) {
    Recorder::Writer w(Of(c), [](Recorder& r, R& in) {
        const auto i = in.Get<VkImage>(); const auto l = in.Get<VkImageLayout>(); const auto n = in.Get<uint32_t>();
        const auto* const colour = in.Get<VkClearColorValue>(1);
        r.real().vkCmdClearColorImage(r.now(), i, l, colour, n, in.Get<VkImageSubresourceRange>(n));
    }, 3 + Recorder::Room(colour, 1) + Recorder::Room(v, n));
    w.Put(i); w.Put(l); w.Put(n); w.Put(colour, 1); w.Put(v, n);
}
VKAPI_ATTR void VKAPI_CALL ClearAttachments(VkCommandBuffer c, uint32_t n, const VkClearAttachment* a, uint32_t rn, const VkClearRect* rects) {
    Recorder::Writer w(Of(c), [](Recorder& r, R& in) {
        const auto n = in.Get<uint32_t>(), rn = in.Get<uint32_t>();
        const auto* const a = in.Get<VkClearAttachment>(n);
        r.real().vkCmdClearAttachments(r.now(), n, a, rn, in.Get<VkClearRect>(rn));
    }, 2 + Recorder::Room(a, n) + Recorder::Room(rects, rn));
    w.Put(n); w.Put(rn); w.Put(a, n); w.Put(rects, rn);
}
VKAPI_ATTR void VKAPI_CALL BindFeedback(VkCommandBuffer c, uint32_t first, uint32_t n, const VkBuffer* b, const VkDeviceSize* o, const VkDeviceSize* s) {
    Recorder::Writer w(Of(c), [](Recorder& r, R& in) {
        const auto first = in.Get<uint32_t>(), n = in.Get<uint32_t>();
        const auto* const b = in.Get<VkBuffer>(n);
        const auto* const o = in.Get<VkDeviceSize>(n);
        r.extensions().bind_feedback(r.now(), first, n, b, o, in.Get<VkDeviceSize>(n));
    }, 2 + Recorder::Room(b, n) + Recorder::Room(o, n) + Recorder::Room(s, n));
    w.Put(first); w.Put(n); w.Put(b, n); w.Put(o, n); w.Put(s, n);
}
template <auto member> VKAPI_ATTR void VKAPI_CALL Feedback(VkCommandBuffer c, uint32_t first, uint32_t n, const VkBuffer* b, const VkDeviceSize* o) {
    Recorder::Writer w(Of(c), [](Recorder& r, R& in) {
        const auto first = in.Get<uint32_t>(), n = in.Get<uint32_t>();
        const auto* const b = in.Get<VkBuffer>(n);
        (r.extensions().*member)(r.now(), first, n, b, in.Get<VkDeviceSize>(n));
    }, 2 + Recorder::Room(b, n) + Recorder::Room(o, n));
    w.Put(first); w.Put(n); w.Put(b, n); w.Put(o, n);
}
} // namespace

Recorder::Recorder(Functions& f, CommandExtensions& x, VkQueue queue, std::mutex& queue_lock) : real_(f), more_(x), queue_(queue), queue_lock_(queue_lock), ring_(new u64[kWords]) {
#define P(name) f.name = Plain<&Functions::name, PFN_##name>::Write;
    P(vkCmdEndRenderPass) P(vkCmdBindPipeline) P(vkCmdBindIndexBuffer) P(vkCmdDraw) P(vkCmdDrawIndexed) P(vkCmdDrawIndirect) P(vkCmdDrawIndexedIndirect) P(vkCmdDispatch) P(vkCmdDispatchIndirect) P(vkCmdDispatchBase)
    P(vkCmdResetQueryPool) P(vkCmdWriteTimestamp) P(vkCmdBeginQuery) P(vkCmdEndQuery) P(vkCmdSetDepthBias) P(vkCmdSetLineWidth) P(vkCmdSetStencilCompareMask) P(vkCmdSetStencilWriteMask)
    P(vkCmdSetStencilReference) P(vkCmdSetDepthBounds) P(vkCmdFillBuffer)
#undef P
    f.vkCmdBeginRenderPass = BeginRenderPass;
    f.vkCmdBindDescriptorSets = BindDescriptorSets;
    f.vkCmdBindVertexBuffers = BindVertexBuffers;
    f.vkCmdSetViewport = Several<&Functions::vkCmdSetViewport, VkViewport>;
    f.vkCmdSetScissor = Several<&Functions::vkCmdSetScissor, VkRect2D>;
    f.vkCmdSetBlendConstants = SetBlendConstants;
    f.vkCmdPushConstants = PushConstants;
    f.vkCmdPipelineBarrier = PipelineBarrier;
    f.vkCmdCopyBufferToImage = CopyBufferToImage;
    f.vkCmdCopyImageToBuffer = CopyImageToBuffer;
    f.vkCmdCopyBuffer = CopyBuffer;
    f.vkCmdCopyImage = Between<&Functions::vkCmdCopyImage, VkImageCopy>;
    f.vkCmdResolveImage = Between<&Functions::vkCmdResolveImage, VkImageResolve>;
    f.vkCmdBlitImage = BlitImage;
    f.vkCmdClearColorImage = ClearColorImage;
    f.vkCmdClearAttachments = ClearAttachments;
    if (x.set_checkpoint) x.set_checkpoint = Plain<&CommandExtensions::set_checkpoint, PFN_vkCmdSetCheckpointNV>::Write;
    if (x.draw_mesh) x.draw_mesh = Plain<&CommandExtensions::draw_mesh, PFN_vkCmdDrawMeshTasksEXT>::Write;
    if (x.discard_rectangles) x.discard_rectangles = Several<&CommandExtensions::discard_rectangles, VkRect2D>;
    if (x.bind_feedback) x.bind_feedback = BindFeedback;
    if (x.begin_feedback) x.begin_feedback = Feedback<&CommandExtensions::begin_feedback>;
    if (x.end_feedback) x.end_feedback = Feedback<&CommandExtensions::end_feedback>;
    thread_ = std::thread([this] { Work(); });
}
Recorder::~Recorder() {
    written_.store(head_, std::memory_order_release);
    stop_ = true;
    Wake();
    thread_.join();
}

void Recorder::Wake() {
    { const std::lock_guard<std::mutex> g(m_); } // (it says itself when it is awake again: said here, for one that woke meanwhile and sleeps anew, nobody would wake that one)
    work_.notify_one();
}
u64* Recorder::Room(size_t words) {
    // A command lies in one piece: what is left at the end of the ring is passed over (a word 0 says so).
    const size_t at = head_ % kWords, skip = at + words > kWords ? kWords - at : 0;
    if (head_ + skip + words - done_.load(std::memory_order_acquire) > kWords) {
        ++stalls_;
        if (told_ != head_) { told_ = head_; written_.store(head_); }
        if (asleep_) Wake();
        while (head_ + skip + words - done_.load(std::memory_order_acquire) > kWords) std::this_thread::yield();
    }
    if (skip) { ring_[at] = 0; head_ += skip; }
    return &ring_[head_ % kWords];
}
void Recorder::Written(u64 words) {
    head_ += words;
    if (head_ - told_ < 256) return; // some draws at once
    told_ = head_;
    written_.store(head_); // (in one order with `asleep_`)
    if (asleep_) Wake();
}
void Recorder::Begin(VkCommandBuffer real) {
    Writer w(*this, [](Recorder& r, Reader& in) {
        r.now_ = in.Get<VkCommandBuffer>();
        VkCommandBufferBeginInfo b{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        b.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        const VkResult e = r.real_.vkBeginCommandBuffer(r.now_, &b); // (its pool lets it begin anew)
        if (e != VK_SUCCESS && r.failed_ == VK_SUCCESS) r.failed_ = e;
    }, 1);
    w.Put(real);
}
void Recorder::Submit(const Submission& s, u64 number) {
    {
        Writer w(*this, [](Recorder& r, Reader& in) {
            const Submission s = in.Get<Submission>();
            const u64 number = in.Get<u64>();
            VkResult e = r.real_.vkEndCommandBuffer(r.now_);
            if (e == VK_SUCCESS && r.failed_ == VK_SUCCESS) {
                VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
                si.commandBufferCount = 1;
                si.pCommandBuffers = &r.now_;
                if (s.wait) { si.waitSemaphoreCount = 1; si.pWaitSemaphores = &s.wait; si.pWaitDstStageMask = &s.stage; }
                if (s.signal) { si.signalSemaphoreCount = 1; si.pSignalSemaphores = &s.signal; }
                const std::lock_guard<std::mutex> g(r.queue_lock_);
                e = r.real_.vkQueueSubmit(r.queue_, 1, &si, s.fence);
            }
            if (e != VK_SUCCESS && r.failed_ == VK_SUCCESS) r.failed_ = e;
            r.submitted_.store(number);
            if (r.waiting_) { { const std::lock_guard<std::mutex> g(r.m_); } r.news_.notify_all(); }
        }, Words<Submission>(1) + 1);
        w.Put(s); w.Put(number);
    }
    told_ = head_;
    written_.store(head_);
    if (asleep_) Wake();
}
void Recorder::WaitFor(u64 number) {
    for (int k = 0; k < 2000; ++k) { if (submitted_.load(std::memory_order_acquire) >= number) return; Breath(); }
    std::unique_lock<std::mutex> g(m_);
    ++waiting_;
    news_.wait(g, [&] { return submitted_.load() >= number; });
    --waiting_;
}

void Recorder::Work() {
    const NamedThread named("recorder");
    u64 at = 0;
    for (;;) {
        u64 to = written_.load(std::memory_order_acquire);
        if (at == to) {
            const auto from = std::chrono::steady_clock::now();
            for (int k = 1; at == (to = written_.load(std::memory_order_acquire)) && !stop_; ++k) { // the next draw is mostly there in a moment
                Breath();
                if (k % 64 == 0 && std::chrono::steady_clock::now() - from > std::chrono::microseconds(60)) break;
            }
            if (at == to) {
                std::unique_lock<std::mutex> g(m_);
                asleep_ = true;
                work_.wait(g, [&] { return stop_ || written_.load() != at; });
                asleep_ = false;
                if (stop_ && written_.load() == at) return;
                continue;
            }
        }
        while (at != to) {
            const u64* const p = &ring_[at % kWords];
            if (!p[0]) { at += kWords - at % kWords; continue; } // the rest of the ring
            Reader in{p + 2};
            const u64 n = p[1];
            reinterpret_cast<void (*)(Recorder&, Reader&)>(p[0])(*this, in);
            at += n;
            done_.store(at, std::memory_order_release);
        }
        done_.store(at, std::memory_order_release);
    }
}

} // namespace nexus::gpu::vk
