// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS shim: the two SVCs libnx's sf/ headers call, implemented by tests/test_ipc_harness.cpp on
// NEXUS's kernel. See ../../README.md.
#pragma once
#include "../types.h"
Result svcSendSyncRequest(Handle session);
Result svcCloseHandle(Handle handle);
