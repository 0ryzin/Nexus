#!/usr/bin/env python3
# Assembles the A32 test programs (tests/test_a32_prog.cpp) with llvm-mc into a32_programs.inc.
import os, subprocess, tempfile, textwrap
here = os.path.dirname(os.path.abspath(__file__))
progs = {}
progs["loadstore"] = """
    movw r9, #0x2000
    movw r1, #0x5678
    movt r1, #0x1234
    str r1, [r9]
    ldrb r2, [r9, #1]
    ldrh r3, [r9, #2]
    ldrsb r4, [r9, #3]
    mvn r5, #0
    strh r5, [r9, #8]
    ldrsh r6, [r9, #8]
    str r1, [r9, #16]!
    ldr r7, [r9], #-16
    mov r10, #4
    ldr r8, [r9, r10, lsl #2]
    ldrd r0, r1, [r9]
    svc #1
"""
progs["block"] = """
    movw sp, #0x3000
    mov r0, #1
    mov r1, #2
    mov r2, #3
    mov r3, #4
    push {r0-r3}
    pop {r4, r5}
    pop {r6, r7}
    movw r9, #0x2000
    stmia r9!, {r0, r1, r2}
    stmdb r9!, {r3}
    sub r8, r9, #8
    ldmib r8, {r10, r11}
    ldmda r9, {r12}
    svc #2
"""
progs["calls"] = """
    movw sp, #0x3000
    mov r0, #0
    mov r1, #10
1:  add r0, r0, r1
    subs r1, r1, #1
    bne 1b
    bl 2f
    push {lr}
    adr r3, 3f
    blx r3
    pop {lr}
    svc #3
2:  add r0, r0, #100
    bx lr
3:  add r0, r0, #1000
    bx lr
"""
progs["ldmpc"] = """
    movw sp, #0x3000
    adr r0, 1f
    push {r0}
    pop {pc}
    mov r1, #99
1:  mov r1, #7
    svc #4
"""
progs["exclusive"] = """
    movw r9, #0x2000
    mov r1, #5
    str r1, [r9]
    ldrex r2, [r9]
    add r2, r2, #1
    strex r3, r2, [r9]
    strex r4, r2, [r9]
    ldr r5, [r9]
    mov r6, #0
    mov r7, #9
    ldrexd r0, r1, [r9]
    strexd r8, r6, r7, [r9]
    ldrd r10, r11, [r9]
    ldaex r0, [r9]
    clrex
    stlex r12, r6, [r9]
    stl r7, [r9]
    lda r1, [r9]
    svc #5
"""
progs["sysregs"] = """
    mrc p15, 0, r0, c13, c0, 3
    mrc p15, 0, r1, c13, c0, 2
    movw r2, #0xBEEF
    mcr p15, 0, r2, c13, c0, 2
    mrc p15, 0, r3, c13, c0, 2
    mrrc p15, 1, r4, r5, c14
    mrc p15, 0, r6, c14, c0, 0
    svc #6
"""
progs["faults"] = """
    movw r1, #0x9000
    ldr r0, [r1]
    movw r1, #0x2002
    ldrd r2, r3, [r1]
    bkpt #0x12
    udf #0
"""
progs["thumbswitch"] = """
    blx tgt
    .thumb
    .type tgt, %function
    .thumb_func
tgt: movs r0, #42
    svc #9
"""
# T32 programs: entered from ARM state with BLX (immediate)
T32 = """
    blx tstart
    .thumb
    .type tstart, %function
    .thumb_func
tstart:
"""
progs["t_basic"] = T32 + """
    movs r0, #5
    movs r1, #3
    adds r2, r0, r1
    subs r3, r1, r0
    cmp r0, r1
    ite gt
    movgt r4, #1
    movle r4, #2
    itt eq
    moveq r5, #7
    addeq r5, #1
    lsls r6, r0, #4
    mvns r7, r1
    muls r0, r1, r0
    mov r8, r6
    add r8, r7
    negs r9, r1
    asrs r9, r9, #1
    svc #10
"""
progs["t_wide"] = T32 + """
    movw r0, #0x1234
    movt r0, #0xabcd
    mov.w r1, #0xff00ff00
    and.w r2, r0, r1
    orn r3, r2, #0xff
    ubfx r4, r0, #8, #8
    sbfx r5, r0, #28, #4
    movs r6, #0
    bfi r6, r0, #4, #8
    rev r7, r0
    clz r8, r2
    add.w r9, r0, r0, lsl #1
    movs r11, #3
    sdiv r10, r5, r11
    udiv r12, r0, r11
    svc #11
"""
progs["t_mul"] = T32 + """
    movw r0, #0xfffe
    movt r0, #0xffff
    movs r1, #7
    umull r2, r3, r0, r1
    smull r4, r5, r0, r1
    mls r6, r1, r1, r0
    smulbb r7, r0, r1
    usat r8, #8, r0
    ssat r9, #4, r1
    uxtb r10, r0
    sxth r11, r0
    qadd r12, r1, r1
    svc #12
"""
progs["t_mem"] = T32 + """
    ldr r1, lit
    movw r2, #0x3000
    mov sp, r2
    movs r4, #1
    movs r5, #2
    push {r4, r5}
    pop {r6, r7}
    movw r0, #0x2000
    strd r4, r5, [r0, #8]!
    ldrd r2, r3, [r0], #-8
    stm r0!, {r4, r5, r6}
    ldmdb r0!, {r8, r9, r10}
    str r1, [r0, #12]
    ldrb.w r11, [r0, #15]
    ldrsh r12, [r0, #14]
    movs r3, #2
    tbb [pc, r3]
tbl:
    .byte (c0 - tbl) / 2
    .byte (c1 - tbl) / 2
    .byte (c2 - tbl) / 2
    .byte 0
c0: movs r5, #10
    b.n done
c1: movs r5, #11
    b.n done
c2: movs r5, #12
done:
    cbnz r6, skip
    movs r7, #99
skip:
    bl func
    blx armpart
    .align 2
lit: .word 0xdeadbeef
    .type func, %function
    .thumb_func
func:
    adds r6, #5
    bx lr
    .arm
    .align 2
armpart:
    svc #13
"""
progs["t_itcond"] = T32 + """
    movw r0, #0x2000
    movs r1, #0
    movs r2, #7
    cmp r1, #0
    itete ne
    strne r2, [r0]
    addeq.w r1, r1, #0x100
    movne r3, #1
    moveq r3, #2
    ldr r4, [r0]
    it eq
    addeq r1, r1, #1
    adds r5, r1, #0
    svc #14
"""

progs["t_mem2"] = T32 + """
    movw r0, #0x2000
    movw r1, #0x1234
    movt r1, #0x5678
    movs r2, #7
    strd r1, r2, [r0, #0x3f0]
    ldrd r3, r4, [r0, #0x3f0]
    strh.w r1, [r0, #0x802]
    ldrh.w r5, [r0, #0x802]
    ldrsb.w r6, [r0, #0x3f3]
    add.w r7, r0, #0x100
    ldrex r8, [r7, #16]
    strex r9, r2, [r7, #16]
    ldr r10, [r7, #16]
    strt r1, [r0, #4]
    ldrbt r11, [r0, #7]
    ldrht r12, [r0, #4]
    svc #15
"""
progs["t_branch"] = T32 + """
    movw r0, #0x3000
    mov sp, r0
    movs r0, #0
    movs r1, #3
loop:
    adds r0, r0, r1
    subs r1, #1
    bne loop
    cmp r0, #6
    beq.w far1
    movs r0, #99
far1:
    b.w far2
    movs r0, #98
far2:
    movs r2, #1
    tbh [pc, r2, lsl #1]
htab:
    .short (h0 - htab) / 2
    .short (h1 - htab) / 2
h0: movs r3, #10
    b.n hdone
h1: movs r3, #11
hdone:
    adr r4, armfn
    blx r4
    ldr r6, =tfn
    blx r6
    ldr r7, =after
    push {r7}
    pop {pc}
    movs r0, #97
    .type after, %function
    .thumb_func
after:
    svc #16
    .ltorg
    .type tfn, %function
    .thumb_func
tfn:
    push {lr}
    adds r5, #1
    pop {pc}
    .arm
    .align 2
armfn:
    add r5, r3, #100
    bx lr
"""

XFER = """
    movw r9, #0x2000
    movw r0, #0x0000
    movt r0, #0x3fc0
    vmov s0, r0
    vmov.f32 s1, #2.0
    vadd.f32 s2, s0, s1
    vmov r1, s2
    vstr s2, [r9]
    vldr s3, [r9]
    vmov r2, s3
    vmov r3, r4, d1
    movw r5, #0x5678
    movt r5, #0x1234
    vmov d5, r5, r9
    vmov.32 r6, d5[1]
    vmov.u8 r7, d5[0]
    vmov.s16 r8, d5[0]
    vdup.8 d6, r5
    vmov r10, r11, d6
    vcmp.f32 s0, s1
    vmrs APSR_nzcv, fpscr
"""
progs["vfp_xfer"] = XFER + """
    movlt r12, #1
    movge r12, #2
    vmrs r0, fpscr
    svc #20
"""
progs["t_vfp"] = T32 + XFER + """
    ite lt
    movlt r12, #1
    movge r12, #2
    vmrs r0, fpscr
    vselgt.f32 s5, s0, s1
    vmov r1, s5
    vcvta.s32.f32 s6, s0
    vmov r2, s6
    mrc p15, 0, r3, c13, c0, 3
    svc #22
"""
progs["vfp_mem"] = """
    movw sp, #0x3000
    vmov.f64 d0, #1.0
    vmov.f64 d1, #-2.0
    vpush {d0, d1}
    vpop {d2, d3}
    vmov r12, lr, d3
    movw r9, #0x2000
    vstmia r9!, {d0-d1}
    vldmdb r9!, {s8-s11}
    vmov r0, r1, d4
    vmov r2, r3, d5
    vldr d6, lit
    vmov r4, r5, d6
    movw r6, #0
    movt r6, #0x4120
    vmov s14, r6
    vcvt.s16.f32 s14, s14, #4
    vmov r7, s14
    movw r6, #0xfff0
    movt r6, #0x1234
    vmov s15, r6
    vcvt.f32.s16 s15, s15, #4
    vmov r8, s15
    mov r10, #0x03000000
    vmsr fpscr, r10
    vmrs r11, fpscr
    svc #21
    .align 3
lit: .double 3.0
"""

NEON = """
    movw r0, #0x2000
    adr r6, ndata
    vld1.8 {d0-d3}, [r6]
    vst1.8 {d0-d3}, [r0]!
    vld2.8 {d4, d5}, [r6]
    vld4.16 {d8, d9, d10, d11}, [r6]
    vmov.i8 d12, #0xff
    vld1.32 {d12[1]}, [r6]
    vld1.16 {d13[]}, [r6]
    vld3.8 {d16, d17, d18}, [r6]
    vst4.8 {d0, d1, d2, d3}, [r0]
    vld1.8 {d20}, [r0]
    movw r1, #0
    movt r1, #0x7f80
    movw r2, #0
    movt r2, #0x4000
    vmov d23, r1, r2
    movw r1, #0
    movw r2, #0
    movt r2, #0x3f00
    vmov d24, r1, r2
    vrecps.f32 d22, d23, d24
    vrsqrts.f32 d25, d23, d24
"""
progs["neon_mem"] = NEON + """
    svc #23
    .align 3
ndata:
""" + "".join("    .byte %d\n" % i for i in range(32))
progs["t_neon"] = T32 + NEON + """
    svc #24
    .align 3
ndata:
""" + "".join("    .byte %d\n" % i for i in range(32))

def assemble(src):
    with tempfile.TemporaryDirectory() as d:
        s, o, e, b = (os.path.join(d, n) for n in ("a.s", "a.o", "a.elf", "a.bin"))
        open(s, "w").write(".syntax unified\n.arch armv8-a\n.arm\n" + textwrap.dedent(src))
        subprocess.run(["llvm-mc", "-triple=armv8a-none-eabi", "-filetype=obj", s, "-o", o], check=True)
        # link at the load address so BL/BLX to labels (emitted as relocations) are resolved
        subprocess.run(["ld.lld", "--image-base=0", "--section-start=.text=0x1000", "-e", "0x1000", o, "-o", e], check=True)
        subprocess.run(["llvm-objcopy", "-O", "binary", "--only-section=.text", e, b], check=True)
        data = open(b, "rb").read()
    data += bytes(-len(data) % 4)
    return [int.from_bytes(data[i:i + 4], "little") for i in range(0, len(data), 4)]

out = ["// Generated by tests/gen_a32_programs.py with llvm-mc; do not edit.", "static const A32Prog kA32Progs[] = {"]
for name, src in progs.items():
    out.append('    {"%s", {%s}},' % (name, ", ".join("0x%08x" % w for w in assemble(src))))
out.append("};")
open(os.path.join(here, "a32_programs.inc"), "w").write("\n".join(out) + "\n")
print(len(progs), "programs")
