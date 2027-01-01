// SPDX-License-Identifier: GPL-3.0-or-later
// What the engine did besides running the game, counted all the time: the performance log tells what a slow frame was made of.
// Original NEXUS code.
#pragma once

#include <array>
#include <atomic>
#include <chrono>

#include "common/types.h"

namespace nexus {

struct Work {
    enum Kind : unsigned {
        CoreWaits,    // the graphics thread waited for the emulated cores to let go of memory (GuestCore::WaitForAll)
        Tables,       // tables of guest memory for programs made (GuestMemoryView::BuildTable)
        Textures,     // textures read from guest memory
        Programs,     // shader programs translated
        Pipelines,    // pipelines the frame waited for
        CardWaits,    // waits for the graphics card
        Files,        // reads of the game's data that a thread waited for
        BackToMemory, // render targets written back through the processor
        Buffers,      // buffers of programs copied into the graphics card's memory
        Maps,         // changes of memory mappings
        Films,        // pictures of films decoded
        Code,         // pieces of the game's code looked up or translated for the first time by a core
        Idle,         // the graphics thread had nothing to do
        kKinds
    };
    struct One { u64 times = 0, ns = 0, bytes = 0; };
    using All = std::array<One, kKinds>;
    static const char* Name(unsigned k) {
        static constexpr const char* kNames[kKinds] = {"waits for the cores", "tables of memory", "textures read", "programs", "pipelines", "waits for the graphics card", "files", "targets written back", "buffers copied to the card", "mappings changed", "film pictures decoded", "game code translated", "the graphics thread without work"};
        return kNames[k];
    }
    static void Did(Kind k, u64 ns, u64 bytes = 0) {
        Cell& c = Cells()[k];
        c.times.fetch_add(1, std::memory_order_relaxed);
        c.ns.fetch_add(ns, std::memory_order_relaxed);
        if (bytes) c.bytes.fetch_add(bytes, std::memory_order_relaxed);
    }
    static void Took(Kind k, u64 ns) { Cells()[k].ns.fetch_add(ns, std::memory_order_relaxed); } // the time of what is counted elsewhere
    static All Now() {
        All a;
        for (unsigned k = 0; k < kKinds; ++k) { const Cell& c = Cells()[k]; a[k] = {c.times.load(std::memory_order_relaxed), c.ns.load(std::memory_order_relaxed), c.bytes.load(std::memory_order_relaxed)}; }
        return a;
    }
    struct Timer { // counts from here to the end of its scope
        Kind k;
        u64 bytes = 0;
        std::chrono::steady_clock::time_point from = std::chrono::steady_clock::now();
        explicit Timer(Kind kind, u64 b = 0) : k(kind), bytes(b) {}
        ~Timer() { Did(k, static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - from).count()), bytes); }
        Timer(const Timer&) = delete;
        Timer& operator=(const Timer&) = delete;
    };

private:
    struct alignas(64) Cell { std::atomic<u64> times{0}, ns{0}, bytes{0}; };
    static std::array<Cell, kKinds>& Cells() { static std::array<Cell, kKinds> c; return c; }
};

} // namespace nexus
