// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS shim for libnx's switch/kernel/event.h: only the Event type that services/hid.h names.
// See ../../README.md.
#pragma once
#include "../types.h"
typedef struct { Handle revent, wevent; bool autoclear; } Event;
