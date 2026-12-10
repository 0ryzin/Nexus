// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS shim for libnx's switch/runtime/hosversion.h: the tests model a current system version, so
// no version check is "before". See ../../README.md.
#pragma once
#include "../types.h"
static inline bool hosversionBefore(u32 major, u32 minor, u32 micro) { (void)major; (void)minor; (void)micro; return false; }
static inline bool hosversionAtLeast(u32 major, u32 minor, u32 micro) { (void)major; (void)minor; (void)micro; return true; }
