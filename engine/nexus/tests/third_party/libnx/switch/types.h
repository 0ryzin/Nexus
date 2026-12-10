// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS shim for libnx's switch/types.h (only what the sf/ headers use). See ../README.md.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
typedef int8_t s8; typedef int16_t s16; typedef int32_t s32; typedef int64_t s64;
typedef u32 Result;
typedef u32 Handle;
#define INVALID_HANDLE ((Handle)0)
#define NX_INLINE __attribute__((always_inline)) static inline
#define NX_CONSTEXPR static inline
#define BIT(n) (1U << (n))
#define BITL(n) (1ULL << (n))
typedef struct { u8 uuid[0x10]; } Uuid;
typedef struct { float value[3]; } UtilFloat3;
