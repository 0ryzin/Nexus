/* SPDX-License-Identifier: GPL-3.0-or-later
   The first bytes of the test plug-in for jit:u: room for the NRO header (mknro.py) and the module header. */
.section .text.crt0, "ax"
.global _start
_start:
    b _start
    .word mod0 - _start
    .word 0, 0
    .space 0x70
mod0:
    .ascii "MOD0"
    .word _DYNAMIC - mod0
    .word __bss_start - mod0, __bss_end - mod0, 0, 0, 0
