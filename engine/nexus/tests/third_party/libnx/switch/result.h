// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS shim for libnx's switch/result.h (only what the sf/ headers use). See ../README.md.
#pragma once
#include "types.h"
#define R_SUCCEEDED(res) ((res) == 0)
#define R_FAILED(res) ((res) != 0)
#define MAKERESULT(module, description) ((((module) & 0x1FF)) | ((description) & 0x1FFF) << 9)
enum { Module_Libnx = 345 };
enum { LibnxError_InvalidCmifOutHeader = 15 };
// libnx's LibnxError values used by nvidia/ioctl/*.c (their numbers in libnx's enum)
enum { LibnxError_OutOfMemory = 2, LibnxError_BadInput = 11, LibnxError_IncompatSysVer = 37 };
