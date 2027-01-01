// SPDX-License-Identifier: GPL-3.0-or-later
// The GPU's work on a thread of its own (docs/stage2/THREADS.md). Original NEXUS code.
#include "gpu/gpu.h"

#include <algorithm>

#include <optional>

#include "common/named_thread.h"
#include "common/work.h"

namespace nexus::gpu {

bool Gpu::Submit(Channel& ch, const std::vector<GpfifoEntry>& entries, u32 increments, std::string& gap, Fence wait) {
    std::vector<WorkItem> items;
    items.reserve(entries.size() + 2);
    if (Syncpoints::Valid(wait.id)) { WorkItem w; w.wait = wait; items.push_back(w); }
    for (const GpfifoEntry& e : entries) { WorkItem w; w.entry = e; items.push_back(w); }
    for (u32 n = 0; n < increments; ++n) { WorkItem w; w.increment_syncpoint = ch.syncpoint; items.push_back(w); }
    if (ch.stopped) { // a stopped channel runs nothing more (on the console it would be in error)
        std::lock_guard<std::mutex> g(queue_lock_);
        if (!Told(gap)) gap = "submission to a GPU channel that stopped earlier: " + ch.error;
        return false;
    }
    if (threaded()) {
        std::lock_guard<std::mutex> g(queue_lock_);
        if (Told(gap)) return false;
        if (idle_) { idle_ = false; if (busy_) busy_(true); }
        queue_.push_back({&ch, std::move(items), {}});
        wake_.notify_one();
        return true;
    }
    ch.queue.insert(ch.queue.end(), items.begin(), items.end());
    return RunQueued(gap);
}

bool Gpu::Run(std::string& gap) {
    if (!threaded()) return RunQueued(gap);
    std::lock_guard<std::mutex> g(queue_lock_);
    if (Told(gap)) return false;
    // (a semaphore that the CPU wrote may let a channel go on)
    again_ = true;
    if (idle_) { idle_ = false; if (busy_) busy_(true); }
    wake_.notify_one();
    return true;
}

bool Gpu::WaitFor(u32 id, u32 threshold, bool& reached, std::string& gap) {
    if (!Run(gap)) return false;
    if (threaded()) {
        std::unique_lock<std::mutex> l(queue_lock_);
        while (!syncpoints.Reached(id, threshold) && !idle_ && gap_.empty()) progress_.wait_for(l, std::chrono::milliseconds(1));
        if (Told(gap)) return false;
    }
    reached = syncpoints.Reached(id, threshold);
    return true;
}

bool Gpu::Idle() {
    if (other_work.load()) return false;
    std::lock_guard<std::mutex> g(queue_lock_);
    return idle_;
}

void Gpu::Do(std::function<void()> job) {
    if (!threaded()) { job(); return; }
    std::lock_guard<std::mutex> g(queue_lock_);
    if (idle_) { idle_ = false; if (busy_) busy_(true); }
    queue_.push_back({nullptr, {}, std::move(job)});
    wake_.notify_one();
}

void Gpu::EditChannels(const std::function<void()>& edit) {
    if (!threaded()) { edit(); return; }
    interrupt_.fetch_add(1);
    for (;;) {
        Guard g(*this);
        if (in_run_) continue; // it is in the middle of a channel, and leaves it at the next method
        edit();
        break;
    }
    interrupt_.fetch_sub(1);
    std::lock_guard<std::mutex> g(queue_lock_); // what it left goes on (or it sees that there is nothing)
    again_ = true;
    if (idle_) { idle_ = false; if (busy_) busy_(true); }
    wake_.notify_one();
}

void Gpu::RemoveChannel(Channel* ch) {
    {
        std::lock_guard<std::mutex> g(queue_lock_);
        std::erase_if(queue_, [ch](const Queued& q) { return q.ch == ch; }); // what was not started is dropped
    }
    EditChannels([&] { std::erase(channels_, ch); });
}

void Gpu::StartThread(std::function<void(std::function<void()>)> post, std::function<void(bool)> busy) {
    if (threaded()) return;
    post_ = std::move(post);
    busy_ = std::move(busy);
    stop_ = false;
    idle_ = true;
    if (renderer) renderer->SetConcurrent(true);
    if (auto direct = std::move(syncpoints.on_increment)) // events belong to the kernel's thread
        syncpoints.on_increment = [post = post_, direct](u32 id, u32 value) { post([direct, id, value] { direct(id, value); }); };
    threaded_ = true;
    thread_ = std::thread([this] { Work(); });
}

void Gpu::StopThread() {
    if (!threaded()) return;
    {
        std::lock_guard<std::mutex> g(queue_lock_);
        stop_ = true;
    }
    interrupt_.fetch_add(1);
    wake_.notify_all();
    thread_.join();
    threaded_ = false;
    if (renderer) while (renderer->Poll(~u64{0} >> 1)) {}
    interrupt_.fetch_sub(1);
    queue_.clear();
    if (!idle_ && busy_) busy_(false);
    idle_ = true;
    if (renderer) renderer->SetConcurrent(false);
}

bool Gpu::Yield() {
    if (interrupt_.load(std::memory_order_relaxed)) return false;
    if (Lock().Wanted()) {
        Lock().Give();
        for (int n = 0; Lock().Wanted() && n < 1000; ++n) std::this_thread::yield();
        Lock().Take();
    }
    return !interrupt_.load(std::memory_order_relaxed);
}

std::string Gpu::Waits() {
    std::string out;
    {
        std::lock_guard<std::mutex> g(queue_lock_);
        out = "the graphics thread " + std::string(idle_ ? "has nothing to do" : "works") + ", " + std::to_string(queue_.size()) + " submissions wait";
    }
    for (const Channel* ch : channels_) { // (a look from another thread: only for reading)
        if (ch->waiting.on) out += "; a channel waits for " + std::to_string(ch->waiting.want) + " at address " + std::to_string(ch->waiting.address);
        if (ch->stopped) out += "; a channel has stopped";
    }
    return out;
}

void Gpu::Work() {
    const NamedThread mine("graphics");
    std::unique_lock<std::mutex> l(queue_lock_);
    bool pending = false; // signals that wait for the device
    for (;;) {
        const auto ready = [this] { return stop_ || ((!queue_.empty() || again_) && !interrupt_.load()); };
        std::optional<Work::Timer> idle;
        if (!ready()) idle.emplace(Work::Idle);
        if (pending && !ready()) { // nothing else to do: wait for it, a little at a time (a core may want its pages)
            l.unlock();
            Lock().Take();
            pending = renderer->Poll(500'000);
            Lock().Give();
            l.lock();
            again_ = true; // (a channel may have waited for that)
            progress_.notify_all();
        }
        if (!polls_) wake_.wait(l, ready);
        else if (!wake_.wait_for(l, std::chrono::microseconds(100), ready)) { // a word that the CPU writes: nobody tells
            if (interrupt_.load()) continue;
            if (idle_) { idle_ = false; if (busy_) busy_(true); }
        }
        idle.reset();
        if (stop_) return;
        again_ = false;
        Queued q;
        if (!queue_.empty()) { q = std::move(queue_.front()); queue_.pop_front(); }
        l.unlock();
        std::string gap;
        Lock().Take();
        if (q.job) q.job();
        else {
            if (q.ch && std::find(channels_.begin(), channels_.end(), q.ch) != channels_.end()) q.ch->queue.insert(q.ch->queue.end(), q.items.begin(), q.items.end());
            RunQueued(gap);
        }
        pending = renderer && renderer->Poll(0);
        Lock().Give();
        l.lock();
        if (gap_.empty()) gap_ = gap;
        if (queue_.empty() && !again_ && !pending && !interrupt_.load()) { idle_ = true; if (busy_) busy_(false); }
        progress_.notify_all();
    }
}

} // namespace nexus::gpu
