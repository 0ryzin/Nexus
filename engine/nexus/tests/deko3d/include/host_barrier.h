// SPDX-License-Identifier: GPL-3.0-or-later
// Force-included for deko3d's dk_variable.cpp, whose one inline-assembly statement is an AArch64
// store barrier: __asm__ __volatile__("dmb st" ::: "memory") becomes the host's barrier.
#pragma once
#include <deko3d.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <type_traits>
#include <switch.h>
#define __asm__
#define __volatile__(...) __sync_synchronize()
