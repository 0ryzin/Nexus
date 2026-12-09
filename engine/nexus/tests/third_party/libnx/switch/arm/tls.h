// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS shim: the "TLS" libnx writes messages into is a host buffer the test harness copies to and
// from the guest thread's real TLS (tests/test_ipc_harness.cpp). See ../../README.md.
#pragma once
#include "../types.h"
void* armGetTls(void);
