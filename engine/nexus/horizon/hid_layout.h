// SPDX-License-Identifier: GPL-3.0-or-later
// The parts of the HID shared memory NEXUS writes (switchbrew "HID Shared Memory"). Every value
// here is checked against libnx's struct definitions by tests/test_hid_layout.c. Original NEXUS code.
#pragma once
#include "common/types.h"

namespace nexus::horizon::hidlayout {

constexpr u64 kSize = 0x40000;
constexpr u64 kTouch = 0x400;            // the touch screen's lifo: 17 x {sampling number, state of 16 touches}
constexpr u64 kTouchStateSize = 0x298;
constexpr u64 kNpad = 0x9A00;           // 10 npad entries: No1-No8, Handheld, Other
constexpr u64 kNpadEntrySize = 0x5000;
// within an npad entry
constexpr u64 kStyleSet = 0x0;
constexpr u64 kJoyAssignmentMode = 0x4;
constexpr u64 kFullKeyColor = 0x8;      // attribute, body, buttons
constexpr u64 kJoyColor = 0x14;         // attribute, left body/buttons, right body/buttons
constexpr u64 kFullKeyLifo = 0x28;
constexpr u64 kHandheldLifo = 0x378;
constexpr u64 kJoyDualLifo = 0x6C8;
constexpr u64 kJoyLeftLifo = 0xA18;
constexpr u64 kJoyRightLifo = 0xD68;
constexpr u64 kPalmaLifo = 0x10B8;
constexpr u64 kSystemExtLifo = 0x1408;
constexpr u64 kSixAxisLifos = 0x1758;   // FullKey, Handheld, JoyDual left, JoyDual right, JoyLeft, JoyRight
constexpr u64 kSixAxisLifoSize = 0x708;
constexpr u64 kSixAxisStateSize = 0x68; // sampling number + 0x60-byte state
constexpr u64 kDeviceType = 0x4188;
constexpr u64 kSystemProperties = 0x4190;
constexpr u64 kBatteryLevel = 0x419C;
// a lifo: header {unused, buffer_count, tail, count} then 17 x {sampling_number, state}
constexpr u64 kLifoHeaderSize = 0x20;
constexpr u64 kAtomicStateSize = 0x30;  // sampling number + 0x28-byte state
constexpr u64 kLifoEntries = 17;
// values
constexpr u32 kStyleFullKey = 1u << 0;
constexpr u32 kStyleHandheld = 1u << 1;
constexpr u32 kStyleJoyDual = 1u << 2;
constexpr u32 kStyleJoyLeft = 1u << 3;
constexpr u32 kStyleJoyRight = 1u << 4;
constexpr u32 kDeviceFullKey = 1u << 0;
constexpr u32 kDeviceHandheldLeft = 1u << 2;
constexpr u32 kDeviceHandheldRight = 1u << 3;
constexpr u32 kDeviceJoyLeft = 1u << 4;
constexpr u32 kDeviceJoyRight = 1u << 5;

} // namespace nexus::horizon::hidlayout
