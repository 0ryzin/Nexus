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
// Kernel (module 1) codes and names from https://switchbrew.org/wiki/Error_codes and the result
// lists on https://switchbrew.org/wiki/SVC (both read 2026-12-09).
constexpr Result OutOfSessions{kModuleKernel, 7};               // 0x0E01
constexpr Result NotImplemented{kModuleKernel, 33};             // 0x4201 (the console's own code; NEXUS never returns it for its own gaps)
constexpr Result TerminationRequested{kModuleKernel, 59};       // 0x7601
constexpr Result InvalidSize{kModuleKernel, 101};               // 0xCA01
constexpr Result InvalidAddress{kModuleKernel, 102};            // 0xCC01
constexpr Result OutOfResource{kModuleKernel, 103};             // 0xCE01
constexpr Result OutOfMemory{kModuleKernel, 104};               // 0xD001
constexpr Result OutOfHandles{kModuleKernel, 105};              // 0xD201
constexpr Result InvalidCurrentMemory{kModuleKernel, 106};      // 0xD401
constexpr Result InvalidNewMemoryPermission{kModuleKernel, 108};// 0xD801
constexpr Result InvalidMemoryRegion{kModuleKernel, 110};       // 0xDC01
constexpr Result InvalidPriority{kModuleKernel, 112};           // 0xE001
constexpr Result InvalidCoreId{kModuleKernel, 113};             // 0xE201
constexpr Result InvalidHandle{kModuleKernel, 114};             // 0xE401
constexpr Result InvalidPointer{kModuleKernel, 115};            // 0xE601
constexpr Result InvalidCombination{kModuleKernel, 116};        // 0xE801
constexpr Result TimedOut{kModuleKernel, 117};                  // 0xEA01
constexpr Result Cancelled{kModuleKernel, 118};                 // 0xEC01
constexpr Result OutOfRange{kModuleKernel, 119};                // 0xEE01
constexpr Result InvalidEnumValue{kModuleKernel, 120};          // 0xF001
constexpr Result Busy{kModuleKernel, 122};                      // 0xF401
constexpr Result NotFound{kModuleKernel, 121};                  // 0xF201
constexpr Result SessionClosed{kModuleKernel, 123};             // 0xF601
constexpr Result InvalidState{kModuleKernel, 125};              // 0xFA01
constexpr Result LimitReached{kModuleKernel, 132};              // 0x10801 (SetHeapSize: memory resource limit reached)
} // namespace result

} // namespace nexus::kernel
