// SPDX-License-Identifier: GPL-3.0-or-later
// libnx's sf/service.h uses static_assert only.
#pragma once
#define assert(x) ((void)0)
#ifndef static_assert
#define static_assert _Static_assert
#endif
