// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS kernel (Stage 2): Horizon result codes. Original NEXUS code.
//
// A Horizon Result is a u32: bits 8-0 are the module, bits 21-9 the description, 0 is success. SVCs
// return it in W0. Only codes whose meaning is documented publicly are named here; each says where
// its meaning comes from. A code NEXUS is not sure about is not invented: the kernel must not return
// a plausible-looking result it cannot justify.
#pragma once
#include "common/types.h"

namespace nexus::kernel {

class Result {
public:
    constexpr Result() = default;
    constexpr explicit Result(u32 raw) : raw_(raw) {}
    constexpr Result(u32 module, u32 description) : raw_((module & 0x1FF) | ((description & 0x1FFF) << 9)) {}
    constexpr u32 raw() const { return raw_; }
    constexpr u32 module() const { return raw_ & 0x1FF; }
    constexpr u32 description() const { return (raw_ >> 9) & 0x1FFF; }
    constexpr bool ok() const { return raw_ == 0; }
    constexpr bool operator==(const Result&) const = default;

private:
    u32 raw_ = 0;
};

constexpr u32 kModuleKernel = 1;

namespace result {
constexpr Result Success{};
// Meanings from the result-code lists on https://switchbrew.org/wiki/SVC (checked 2026-12-09).
constexpr Result TerminationRequested{kModuleKernel, 59};  // 0x7601: thread termination requested
constexpr Result InvalidSize{kModuleKernel, 101};          // 0xCA01
constexpr Result InvalidAddress{kModuleKernel, 102};       // 0xCC01: unaligned address
constexpr Result InvalidMemoryRegion{kModuleKernel, 110};  // 0xDC01: invalid memory range
constexpr Result InvalidHandle{kModuleKernel, 114};        // 0xE401: no such handle, or wrong object type
constexpr Result InvalidPointer{kModuleKernel, 115};       // 0xE601: invalid (user) address
constexpr Result TimedOut{kModuleKernel, 117};             // 0xEA01
constexpr Result Cancelled{kModuleKernel, 118};            // 0xEC01: CancelSynchronization
constexpr Result OutOfRange{kModuleKernel, 119};           // 0xEE01: e.g. more than 0x40 handles to wait on
constexpr Result NotFound{kModuleKernel, 121};             // 0xF201: e.g. no session waiting to be accepted
constexpr Result SessionClosed{kModuleKernel, 123};        // 0xF601: port/session remote dead
constexpr Result InvalidState{kModuleKernel, 125};         // 0xFA01
// UNVERIFIED (recalled, not yet found in a source): handle table full.
constexpr Result OutOfHandles{kModuleKernel, 105};         // 0xD201
} // namespace result

} // namespace nexus::kernel
