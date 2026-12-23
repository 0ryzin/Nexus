// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS guest test runtime, AArch32: NRO start (ARM state). Offset 0 is the RocrtHeader (a branch,
// then the MOD0 offset), 0x10..0x80 is the NRO header that mknro.py fills in. Entry registers
// (Horizon application entry): R0 = 0, R1 = the main thread's handle.
    .syntax unified
    .arm
    .section .text.crt0, "ax"
    .global _start
_start:
    b       1f
    .word   __nx_mod0 - _start
    .word   0
    .word   0
    .space  0x70                    @ NRO header (mknro.py)
1:
    cmp     r0, #0                  @ the kernel comes here again when the program faults: R0 the kind, R1 the record
    bne     nx_exception_entry
    mov     r4, r1                  @ main thread handle
    adr     r5, _start              @ load base
    mov     r0, r5
    ldr     r1, 4f
    add     r1, r1, r5              @ _DYNAMIC
    bl      nx_relocate
    ldr     r0, 5f
    add     r0, r0, r5              @ __bss_start
    ldr     r1, 6f
    add     r1, r1, r5              @ __bss_end
    mov     r2, #0
2:  cmp     r0, r1
    bhs     3f
    str     r2, [r0], #4
    b       2b
3:  mcr     p15, 0, r4, c13, c0, 2  @ this runtime keeps each thread's own handle in TPIDRURW
    mov     r0, r4
    bl      nx_main
    svc     0x7                     @ ExitProcess
4:  .word   _DYNAMIC - _start       @ link-time offsets: no relocation needed to find them
5:  .word   __bss_start - _start
6:  .word   __bss_end - _start

nx_exception_entry:
    push    {r8, r12}               @ (the kernel keeps R0..R7, LR, SP and PC)
    bl      nx_exception            @ Result nx_exception(kind, record), ARM or Thumb
    pop     {r8, r12}
    svc     0x28                    @ ReturnFromException
@ A program that has no handler of its own: "not handled".
    .weak   nx_exception
    .type   nx_exception, %function
nx_exception:
    movw    r0, #0xF801
    bx      lr

    .balign 4
__nx_mod0:
    .ascii  "MOD0"
    .word   _DYNAMIC - __nx_mod0
    .word   __bss_start - __nx_mod0
    .word   __bss_end - __nx_mod0
    .word   0
    .word   0
    .word   0
