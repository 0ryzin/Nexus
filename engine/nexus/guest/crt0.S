// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS guest test runtime: NRO start. Offset 0 is the RocrtHeader (a branch, then the MOD0 offset),
// 0x10..0x80 is the NRO header that mknro.py fills in. Entry registers (Horizon application entry):
// X0 = 0, X1 = the main thread's handle.
    .section .text.crt0, "ax"
    .global _start
_start:
    b       1f
    .word   __nx_mod0 - _start
    .word   0
    .word   0
    .space  0x70                    // NRO header (mknro.py)
1:
    mov     x20, x1                 // main thread handle
    adr     x0, _start              // load base
    adrp    x1, _DYNAMIC
    add     x1, x1, :lo12:_DYNAMIC
    bl      nx_relocate
    adrp    x0, __bss_start
    add     x0, x0, :lo12:__bss_start
    adrp    x1, __bss_end
    add     x1, x1, :lo12:__bss_end
2:  cmp     x0, x1
    b.hs    3f
    str     xzr, [x0], #8
    b       2b
3:  msr     tpidr_el0, x20          // this runtime keeps each thread's own handle in TPIDR_EL0
    mov     x0, x20
    bl      nx_main
    svc     0x7                     // ExitProcess

    .balign 4
__nx_mod0:
    .ascii  "MOD0"
    .word   _DYNAMIC - __nx_mod0
    .word   __bss_start - __nx_mod0
    .word   __bss_end - __nx_mod0
    .word   0
    .word   0
    .word   0
