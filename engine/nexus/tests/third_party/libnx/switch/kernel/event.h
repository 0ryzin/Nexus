// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS shim for libnx's switch/kernel/event.h: the Event type (services/hid.h) and
// eventLoadRemote (display/binder.c).
// See ../../README.md.
#pragma once
#include "../types.h"
typedef struct { Handle revent, wevent; bool autoclear; } Event;
static inline void eventLoadRemote(Event* t, Handle handle, bool autoclear) { t->revent = handle; t->wevent = 0; t->autoclear = autoclear; }
