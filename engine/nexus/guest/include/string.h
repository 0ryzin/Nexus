// SPDX-License-Identifier: GPL-3.0-or-later
// What libnx's headers use of <string.h>, for freestanding guest programs (guest/crt0.S, svc.S).
#pragma once
#include <stddef.h>
void* memset(void* d, int c, size_t n);
void* memcpy(void* d, const void* s, size_t n);
void* memmove(void* d, const void* s, size_t n);
int memcmp(const void* a, const void* b, size_t n);
size_t strlen(const char* s);
char* strncpy(char* d, const char* s, size_t n);
