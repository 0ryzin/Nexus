// SPDX-License-Identifier: GPL-3.0-or-later
// newlib's lock type names, for libnx's headers on a host that has no newlib.
#pragma once
typedef int _LOCK_T;
typedef struct { int lock, owner, count; } _LOCK_RECURSIVE_T;
