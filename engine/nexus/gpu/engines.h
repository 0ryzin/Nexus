// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS GPU engines (Stage 2): the classes a channel's subchannels are bound to with SET_OBJECT.
// Original NEXUS code written from NVIDIA's open-gpu-doc class headers (method offsets and fields,
// gpu/third_party/open-gpu-doc) and envytools' documentation of the macro processor and surfaces.
//
// Each engine receives method writes (byte offset, 32-bit value). State methods are recorded in the
// engine's register file, which is what the hardware does with them. Methods with an effect are
// carried out (memory copies, inline data, semaphores, syncpoint increments, constant-buffer loads,
// macros) or, where NEXUS does not implement the effect yet (drawing, compute launches, firmware
// calls), the channel stops with a NEXUS gap naming the method. Nothing is dropped.
#pragma once
#include <array>
#include <memory>
#include <string>
#include <vector>

#include "common/types.h"

namespace nexus::gpu {

class Gpu;
struct Channel;
class AddressSpace;

enum class Exec : u8 {
    Done,    // the method was carried out
    Blocked, // it waits for something (a semaphore or syncpoint); the same write is retried later
    Stop,    // a NEXUS gap or a channel error: Ctx::stop says which
};

struct Ctx {
    Gpu& gpu;
    Channel& ch;
    AddressSpace& as;
    std::string stop;
    bool left_out = false; // the last Gap was told, and the work goes on without it
    Exec Gap(std::string what); // engines.cpp
};

struct MethodName { u32 offset, stride; const char* name; };
// The class's name for a method byte offset ("?" if the header has none).
const char* MethodNameOf(u32 cls, u32 method);

class Engine {
public:
    virtual ~Engine() = default;
    virtual u32 Class() const = 0;
    virtual Exec Write(u32 method, u32 value, Ctx& ctx) = 0;
    // The end of a pushbuffer segment (a GPFIFO entry): an engine that gathers arguments across
    // writes (a macro call) finishes what it has.
    virtual Exec EndOfSegment(Ctx&) { return Exec::Done; }
    // The last `words` parameters of the macro called with `method` are at `address`, where the graphics card has just put them or
    // still will: false, they must be read (for which the processor waits). True: done without (`r` says how).
    virtual bool TakeFromCard(u32 method, u64 address, u32 words, Ctx& ctx, Exec& r) { (void)method; (void)address; (void)words; (void)ctx; (void)r; return false; }
    // The same for all the data of an inline-to-memory transfer.
    virtual bool TakeInline(u64 address, u32 words, Ctx& ctx, Exec& r) { (void)address; (void)words; (void)ctx; (void)r; return false; }
    u32 Reg(u32 method) const { return method / 4 < regs_.size() ? regs_[method / 4] : 0; }

protected:
    std::array<u32, 0x1000> regs_{}; // the class's method space, 0x0000-0x3FFC
};

std::unique_ptr<Engine> MakeEngine(u32 cls); // null for a class NEXUS does not have

// Shared by the 3D and inline-to-memory classes: LINE_LENGTH_IN .. LOAD_INLINE_DATA (0x180-0x1B4).
class InlineToMemory {
public:
    // Returns true if `method` belongs to the inline-to-memory block (handled here).
    bool Handles(u32 method) const { return method >= 0x180 && method <= 0x1B4; }
    Exec Write(u32 method, u32 value, const std::array<u32, 0x1000>& regs, Ctx& ctx);
    // All of the transfer that has begun is where the graphics card writes it: it copies it itself.
    bool Take(u64 address, u32 words, const std::array<u32, 0x1000>& regs, Ctx& ctx, Exec& r);

private:
    Exec Flush(const std::array<u32, 0x1000>& regs, Ctx& ctx);
    Exec Finish(const std::array<u32, 0x1000>& regs, Ctx& ctx); // what is done when the bytes are there
    std::vector<u8> data_;
    u64 expected_ = 0;
    bool active_ = false;
};

// Semaphore helpers shared by the host class and the engines.
namespace semaphore {
// Atomic reduction on a 32-bit word in GPU memory. op: 0 min, 1 max, 2 xor, 3 and, 4 or, 5 add,
// 6 inc (wrapping at payload), 7 dec (wrapping at payload); is_signed for min/max.
bool Reduce(Gpu& gpu, AddressSpace& as, u64 addr, u32 payload, u32 op, bool is_signed);
// Writes the payload (one word) or the four-word form {payload, 0, timestamp low, timestamp high}.
bool Release(Gpu& gpu, AddressSpace& as, u64 addr, u32 payload, bool four_words);
bool Release64(Gpu& gpu, AddressSpace& as, u64 addr, u64 payload, bool timestamp); // two words, and the time after them
// Whether the word at `addr` lets a wait for `payload` end. False: unmapped.
enum AcquireTest : u32 { AcqEqual, AcqStrictGeq, AcqCircularGeq, AcqAnd, AcqNor };
bool Acquire(Gpu& gpu, AddressSpace& as, u64 addr, u32 payload, u32 test, bool& met);
// The channel waits until the word (or two) at `addr` meets `want`: Done, or Blocked and the method comes again later.
Exec Await(Ctx& c, u64 addr, u64 want, u32 test, bool wide);
} // namespace semaphore

} // namespace nexus::gpu
