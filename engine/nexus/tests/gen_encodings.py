#!/usr/bin/env python3
# Generates tests/encodings.inc: instruction words for the CPU tests, assembled by LLVM's AArch64
# assembler (an encoder independent of the NEXUS decoder), and small whole programs.
#   gen_encodings.py            (needs llvm-mc and llvm-objcopy; the generated file is checked in)
import os, subprocess, sys, tempfile, textwrap

here = os.path.dirname(os.path.abspath(__file__))

def assemble(text):
    with tempfile.TemporaryDirectory() as d:
        s, o, b = (os.path.join(d, n) for n in ("a.s", "a.o", "a.bin"))
        open(s, "w").write(text)
        subprocess.run(["llvm-mc", "-triple=aarch64", "-filetype=obj", s, "-o", o], check=True)
        subprocess.run(["llvm-objcopy", "-O", "binary", "--only-section=.text", o, b], check=True)
        data = open(b, "rb").read()
    return [int.from_bytes(data[i:i + 4], "little") for i in range(0, len(data), 4)]

cases = []  # (asm, KIND, bits, p1, p2)
def add(asm, kind, bits=64, p1=0, p2=0): cases.append((asm, kind, bits, p1, p2))

for bits, r in ((64, "x"), (32, "w")):
    X0, X1, X2 = (f"{r}{n}" for n in (0, 1, 2))
    for m, k in (("add", "ADD"), ("sub", "SUB"), ("adds", "ADDS"), ("subs", "SUBS"), ("and", "AND"), ("orr", "ORR"),
                 ("eor", "EOR"), ("bic", "BIC"), ("orn", "ORN"), ("eon", "EON"), ("ands", "ANDS"), ("bics", "BICS"),
                 ("adc", "ADC"), ("sbc", "SBC"), ("adcs", "ADCS"), ("sbcs", "SBCS"),
                 ("lsl", "LSLV"), ("lsr", "LSRV"), ("asr", "ASRV"), ("ror", "RORV"), ("udiv", "UDIV"), ("sdiv", "SDIV")):
        add(f"{m} {X0}, {X1}, {X2}", k, bits)
    add(f"mul {X0}, {X1}, {X2}", "MUL", bits)
    add(f"mneg {X0}, {X1}, {X2}", "MNEG", bits)
    for m, k in (("clz", "CLZ"), ("cls", "CLS"), ("rbit", "RBIT"), ("rev", "REV"), ("rev16", "REV16")):
        add(f"{m} {X0}, {X1}", k, bits)
    if bits == 64: add("rev32 x0, x1", "REV32", 64)
    for sh, k in (("lsl", "LSL"), ("lsr", "LSR"), ("asr", "ASR")):
        for amt in (1, 3, bits - 1):
            add(f"add {X0}, {X1}, {X2}, {sh} #{amt}", "ADD_" + k, bits, amt)
            add(f"subs {X0}, {X1}, {X2}, {sh} #{amt}", "SUBS_" + k, bits, amt)
    for sh, k in (("lsl", "LSL"), ("lsr", "LSR"), ("asr", "ASR"), ("ror", "ROR")):
        add(f"orr {X0}, {X1}, {X2}, {sh} #5", "ORR_" + k, bits, 5)
        add(f"bic {X0}, {X1}, {X2}, {sh} #9", "BIC_" + k, bits, 9)
    for lsb, w in ((0, 8), (5, 17), (13, 1), (bits - 4, 4), (0, bits)):
        if lsb + w > bits: continue
        add(f"ubfx {X0}, {X1}, #{lsb}, #{w}", "UBFX", bits, lsb, w)
        add(f"sbfx {X0}, {X1}, #{lsb}, #{w}", "SBFX", bits, lsb, w)
        if w < bits:
            add(f"bfxil {X0}, {X1}, #{lsb}, #{w}", "BFXIL", bits, lsb, w)
            add(f"bfi {X0}, {X1}, #{lsb}, #{w}", "BFI", bits, lsb, w) if lsb > 0 else None
    for lsb, w in ((3, 9), (1, 1), (bits - 8, 8)):
        add(f"ubfiz {X0}, {X1}, #{lsb}, #{w}", "UBFIZ", bits, lsb, w)
        add(f"sbfiz {X0}, {X1}, #{lsb}, #{w}", "SBFIZ", bits, lsb, w)
    for amt in (1, 7, bits - 1):
        add(f"lsl {X0}, {X1}, #{amt}", "LSL_IMM", bits, amt)
        add(f"lsr {X0}, {X1}, #{amt}", "LSR_IMM", bits, amt)
        add(f"asr {X0}, {X1}, #{amt}", "ASR_IMM", bits, amt)
        add(f"ror {X0}, {X1}, #{amt}", "ROR_IMM", bits, amt)
        add(f"extr {X0}, {X1}, {X2}, #{amt}", "EXTR", bits, amt)
    for c in ("eq ne cs cc mi pl vs vc hi ls ge lt gt le".split()):
        add(f"csel {X0}, {X1}, {X2}, {c}", "CSEL", bits, "eq ne cs cc mi pl vs vc hi ls ge lt gt le".split().index(c))
        add(f"csinc {X0}, {X1}, {X2}, {c}", "CSINC", bits, "eq ne cs cc mi pl vs vc hi ls ge lt gt le".split().index(c))
        add(f"csinv {X0}, {X1}, {X2}, {c}", "CSINV", bits, "eq ne cs cc mi pl vs vc hi ls ge lt gt le".split().index(c))
        add(f"csneg {X0}, {X1}, {X2}, {c}", "CSNEG", bits, "eq ne cs cc mi pl vs vc hi ls ge lt gt le".split().index(c))
        ci = "eq ne cs cc mi pl vs vc hi ls ge lt gt le".split().index(c)
        add(f"ccmp {X1}, {X2}, #5, {c}", "CCMP", bits, ci)
        add(f"ccmn {X1}, {X2}, #10, {c}", "CCMN", bits, ci)
        add(f"ccmp {X1}, #17, #3, {c}", "CCMP_IMM", bits, ci, 17)
    for imm in (0, 1, 4095):
        add(f"add {X0}, {X1}, #{imm}", "ADD_IMM", bits, imm)
        add(f"subs {X0}, {X1}, #{imm}", "SUBS_IMM", bits, imm)
    add(f"add {X0}, {X1}, #0x123, lsl #12", "ADD_IMM", bits, 0x123000)
    for opt, name in ((0, "uxtb"), (1, "uxth"), (2, "uxtw"), (3, "uxtx"), (4, "sxtb"), (5, "sxth"), (6, "sxtw"), (7, "sxtx")):
        if bits == 32 and opt in (3, 7): continue
        for sh in (0, 2):
            reg = X2 if opt in (3, 7) or bits == 64 and opt >= 2 and False else f"w2"
            if opt in (3, 7): reg = "x2"
            add(f"add {X0}, {X1}, {reg}, {name} #{sh}" if sh else f"add {X0}, {X1}, {reg}, {name}", "ADD_EXT", bits, opt, sh)
            add(f"subs {X0}, {X1}, {reg}, {name} #{sh}" if sh else f"subs {X0}, {X1}, {reg}, {name}", "SUBS_EXT", bits, opt, sh)
for name, opc in (("sxtb x0, w1", "SXTB64"), ("sxth x0, w1", "SXTH64"), ("sxtw x0, w1", "SXTW64"), ("sxtb w0, w1", "SXTB32"),
                  ("sxth w0, w1", "SXTH32"), ("uxtb w0, w1", "UXTB32"), ("uxth w0, w1", "UXTH32")):
    add(name, opc)
add("smull x0, w1, w2", "SMULL"); add("umull x0, w1, w2", "UMULL")
add("smulh x0, x1, x2", "SMULH"); add("umulh x0, x1, x2", "UMULH")
add("smnegl x0, w1, w2", "SMNEGL"); add("umnegl x0, w1, w2", "UMNEGL")
add("madd x0, x1, x2, x3", "MADD", 64); add("msub x0, x1, x2, x3", "MSUB", 64)
add("madd w0, w1, w2, w3", "MADD", 32); add("msub w0, w1, w2, w3", "MSUB", 32)
add("smaddl x0, w1, w2, x3", "SMADDL"); add("smsubl x0, w1, w2, x3", "SMSUBL")
add("umaddl x0, w1, w2, x3", "UMADDL"); add("umsubl x0, w1, w2, x3", "UMSUBL")
for imm, sh in ((0x1234, 0), (0xabcd, 16), (0xffff, 32), (0x8000, 48)):
    add(f"movz x0, #{imm}, lsl #{sh}", "MOVZ", 64, imm, sh); add(f"movn x0, #{imm}, lsl #{sh}", "MOVN", 64, imm, sh)
    add(f"movk x0, #{imm}, lsl #{sh}", "MOVK", 64, imm, sh)
for imm, sh in ((0x1234, 0), (0xabcd, 16)):
    add(f"movz w0, #{imm}, lsl #{sh}", "MOVZ", 32, imm, sh); add(f"movn w0, #{imm}, lsl #{sh}", "MOVN", 32, imm, sh)
    add(f"movk w0, #{imm}, lsl #{sh}", "MOVK", 32, imm, sh)
# bitmask immediates: the expected operand value is given as p1 (64-bit literal, written in the .inc)
for lit in (0x1, 0xff, 0xff00ff00ff00ff00, 0x5555555555555555, 0x00000000fffffffe, 0x7ffffffffffffffe, 0x0000ffff0000ffff, 0x8000000000000000):
    for m, k in (("and", "ANDI"), ("orr", "ORRI"), ("eor", "EORI"), ("ands", "ANDSI")):
        add(f"{m} x0, x1, #{lit:#x}", k, 64, lit)
for lit in (0x1, 0xff, 0x55555555, 0xfffffffe, 0x80000000, 0x0000ffff, 0xf0f0f0f0):
    for m, k in (("and", "ANDI"), ("orr", "ORRI"), ("eor", "EORI"), ("ands", "ANDSI")):
        add(f"{m} w0, w1, #{lit:#x}", k, 32, lit)

progs = {}
progs["sum_loop"] = """
    mov x0, #0
    mov x1, #10
1:  add x0, x0, x1
    subs x1, x1, #1
    b.ne 1b
    svc #7
"""
progs["call_ret"] = """
    mov x0, #3
    bl double_it
    bl double_it
    svc #1
double_it:
    add x0, x0, x0
    ret
"""
progs["cbz_tbz"] = """
    mov x1, #0
    mov x2, #0x10
    mov x0, #0
    cbz x1, 1f
    mov x0, #99
1:  cbnz x2, 2f
    mov x0, #98
2:  tbz x2, #4, 3f
    add x0, x0, #1
3:  tbnz x2, #4, 4f
    add x0, x0, #100
4:  tbz x2, #0, 5f
    add x0, x0, #1000
5:  svc #2
"""
progs["load_store"] = """
    movz x9, #0x2000
    movz x1, #0x1234
    movk x1, #0x5678, lsl #16
    movk x1, #0x9abc, lsl #32
    movk x1, #0xdef0, lsl #48
    str x1, [x9]
    ldr x2, [x9]
    ldr w3, [x9]
    ldrh w4, [x9, #2]
    ldrb w5, [x9, #7]
    mov x6, #-1
    strb w6, [x9, #16]
    ldrsb x7, [x9, #16]
    ldrsb w8, [x9, #16]
    ldrb w10, [x9, #16]
    strh w6, [x9, #18]
    ldrsh x11, [x9, #18]
    str w6, [x9, #20]
    ldrsw x12, [x9, #20]
    ldur x13, [x9, #1]
    sturb w1, [x9, #33]
    ldrb w14, [x9, #33]
    svc #3
"""
progs["index_modes"] = """
    movz x9, #0x2000
    mov x1, #0x11
    mov x2, #0x22
    str x1, [x9, #8]!
    mov x10, x9
    ldr x12, [x10]
    ldr x13, [x9, #-8]
    str x2, [x9], #16
    mov x11, x9
    ldr x3, [x9, #-16]
    ldr x4, [x9, #-8]
    ldr x5, [x10]
    svc #4
"""
progs["pairs"] = """
    movz x9, #0x2000
    mov x1, #1
    mov x2, #2
    mov x3, #3
    mov x4, #4
    stp x1, x2, [x9]
    stp x3, x4, [x9, #16]!
    mov x10, x9
    ldp x5, x6, [x9, #-16]
    ldp x7, x8, [x9], #32
    mov x11, x9
    mov w12, #-5
    mov w13, #6
    stp w12, w13, [x10, #32]
    ldpsw x14, x15, [x10, #32]
    ldp w16, w17, [x10, #32]
    svc #5
"""
progs["reg_offset"] = """
    movz x9, #0x2000
    mov x1, #3
    mov x20, #0x77
    str x20, [x9, x1, lsl #3]
    ldr x2, [x9, #24]
    mov w3, #-1
    ldr x4, [x9, w3, sxtw #3]
    mov x5, #2
    movz w6, #0xBEEF
    strh w6, [x9, x5, lsl #1]
    ldrh w7, [x9, #4]
    mov x16, #5
    ldrb w8, [x9, x16]
    svc #6
"""
progs["literal"] = """
    ldr x0, 1f
    ldr w1, 1f
    ldrsw x2, 2f
    adr x3, 1f
    adrp x4, 1f
    svc #8
    .balign 8
1:  .quad 0x1122334455667788
2:  .word 0xfffffff0
"""
progs["exclusive"] = """
    movz x9, #0x2000
    mov x1, #5
    str x1, [x9]
    ldxr x2, [x9]
    add x2, x2, #1
    stxr w3, x2, [x9]
    ldr x4, [x9]
    stxr w5, x2, [x9]
    ldr x6, [x9]
    ldxr x7, [x9]
    clrex
    stxr w8, x1, [x9]
    ldr x10, [x9]
    ldar x11, [x9]
    stlr x1, [x9]
    ldr x12, [x9]
    svc #9
"""
progs["crc"] = """
    .arch_extension crc
    movz x1, #0xdef0
    movk x1, #0x9abc, lsl #16
    movk x1, #0x5678, lsl #32
    movk x1, #0x1234, lsl #48
    mov w0, #0
    crc32b w2, w0, w1
    crc32h w3, w2, w1
    crc32w w4, w3, w1
    crc32x w5, w4, x1
    crc32cb w6, w0, w1
    crc32ch w7, w6, w1
    crc32cw w8, w7, w1
    crc32cx w10, w8, x1
    svc #11
"""
progs["excl_pair"] = """
    movz x9, #0x2000
    mov x1, #5
    mov x2, #6
    stp x1, x2, [x9]
    ldxp x3, x4, [x9]
    add x3, x3, #10
    add x4, x4, #20
    stxp w5, x3, x4, [x9]
    ldp x6, x7, [x9]
    stxp w8, x3, x4, [x9]
    ldxp w10, w11, [x9]
    ldaxp x12, x13, [x9]
    stlxp w14, x1, x2, [x9]
    ldp x15, x16, [x9]
    svc #12
"""
progs["cache_ops"] = """
    movz x9, #0x2000
    movn x1, #0
    stp x1, x1, [x9]
    stp x1, x1, [x9, #16]
    stp x1, x1, [x9, #32]
    stp x1, x1, [x9, #48]
    stp x1, x1, [x9, #64]
    stp x1, x1, [x9, #80]
    stp x1, x1, [x9, #96]
    stp x1, x1, [x9, #112]
    add x10, x9, #70
    dc zva, x10
    ldr x2, [x9, #56]
    ldr x3, [x9, #64]
    ldr x4, [x9, #120]
    dc cvac, x9
    dc civac, x9
    dc cvau, x9
    ic ivau, x9
    mrs x5, ctr_el0
    mrs x6, dczid_el0
    svc #13
"""
progs["sysregs"] = """
    mov x1, #0x1234
    msr tpidr_el0, x1
    mrs x2, tpidr_el0
    mrs x3, tpidrro_el0
    mrs x4, cntfrq_el0
    mrs x5, cntvct_el0
    movz x6, #0xA000, lsl #16
    msr nzcv, x6
    mrs x7, nzcv
    b.mi 1f
    mov x8, #1
1:  nop
    yield
    dmb ish
    dsb sy
    isb
    svc #10
"""
progs["fault_store"] = """
    movz x9, #0x7000, lsl #16
    mov x1, #1
    str x1, [x9, #8]
    svc #11
"""
progs["fault_fetch"] = """
    movz x9, #0x7000, lsl #16
    br x9
"""
progs["crypto_aes128"] = """
    // FIPS-197 Appendix C.1 (AES-128): plaintext in v0, round keys at x1 (11 x 16 bytes)
    .arch_extension aes
    movz x1, #0x2000
    ld1 {v0.16b}, [x9]
    ld1 {v16.16b, v17.16b, v18.16b, v19.16b}, [x1], #64
    ld1 {v20.16b, v21.16b, v22.16b, v23.16b}, [x1], #64
    ld1 {v24.16b, v25.16b, v26.16b}, [x1]
    aese v0.16b, v16.16b
    aesmc v0.16b, v0.16b
    aese v0.16b, v17.16b
    aesmc v0.16b, v0.16b
    aese v0.16b, v18.16b
    aesmc v0.16b, v0.16b
    aese v0.16b, v19.16b
    aesmc v0.16b, v0.16b
    aese v0.16b, v20.16b
    aesmc v0.16b, v0.16b
    aese v0.16b, v21.16b
    aesmc v0.16b, v0.16b
    aese v0.16b, v22.16b
    aesmc v0.16b, v0.16b
    aese v0.16b, v23.16b
    aesmc v0.16b, v0.16b
    aese v0.16b, v24.16b
    aesmc v0.16b, v0.16b
    aese v0.16b, v25.16b
    eor v0.16b, v0.16b, v26.16b
    // decrypt again (equivalent inverse cipher: AESIMC applied to round keys 1-9)
    mov v1.16b, v0.16b
    aesd v1.16b, v26.16b
    aesimc v1.16b, v1.16b
    aesimc v27.16b, v25.16b
    aesd v1.16b, v27.16b
    aesimc v1.16b, v1.16b
    aesimc v27.16b, v24.16b
    aesd v1.16b, v27.16b
    aesimc v1.16b, v1.16b
    aesimc v27.16b, v23.16b
    aesd v1.16b, v27.16b
    aesimc v1.16b, v1.16b
    aesimc v27.16b, v22.16b
    aesd v1.16b, v27.16b
    aesimc v1.16b, v1.16b
    aesimc v27.16b, v21.16b
    aesd v1.16b, v27.16b
    aesimc v1.16b, v1.16b
    aesimc v27.16b, v20.16b
    aesd v1.16b, v27.16b
    aesimc v1.16b, v1.16b
    aesimc v27.16b, v19.16b
    aesd v1.16b, v27.16b
    aesimc v1.16b, v1.16b
    aesimc v27.16b, v18.16b
    aesd v1.16b, v27.16b
    aesimc v1.16b, v1.16b
    aesimc v27.16b, v17.16b
    aesd v1.16b, v27.16b
    eor v1.16b, v1.16b, v16.16b
    svc #20
"""
progs["crypto_sha256"] = """
    .arch_extension sha2
    ld1 {v0.4s, v1.4s}, [x1]
    ld1 {v16.16b, v17.16b, v18.16b, v19.16b}, [x2]
    rev32 v16.16b, v16.16b
    rev32 v17.16b, v17.16b
    rev32 v18.16b, v18.16b
    rev32 v19.16b, v19.16b
    mov v2.16b, v0.16b
    mov v3.16b, v1.16b
    ld1 {v4.4s}, [x3], #16
    add v5.4s, v16.4s, v4.4s
    mov v6.16b, v0.16b
    sha256h q0, q1, v5.4s
    sha256h2 q1, q6, v5.4s
    sha256su0 v16.4s, v17.4s
    sha256su1 v16.4s, v18.4s, v19.4s
    ld1 {v4.4s}, [x3], #16
    add v5.4s, v17.4s, v4.4s
    mov v6.16b, v0.16b
    sha256h q0, q1, v5.4s
    sha256h2 q1, q6, v5.4s
    sha256su0 v17.4s, v18.4s
    sha256su1 v17.4s, v19.4s, v16.4s
    ld1 {v4.4s}, [x3], #16
    add v5.4s, v18.4s, v4.4s
    mov v6.16b, v0.16b
    sha256h q0, q1, v5.4s
    sha256h2 q1, q6, v5.4s
    sha256su0 v18.4s, v19.4s
    sha256su1 v18.4s, v16.4s, v17.4s
    ld1 {v4.4s}, [x3], #16
    add v5.4s, v19.4s, v4.4s
    mov v6.16b, v0.16b
    sha256h q0, q1, v5.4s
    sha256h2 q1, q6, v5.4s
    sha256su0 v19.4s, v16.4s
    sha256su1 v19.4s, v17.4s, v18.4s
    ld1 {v4.4s}, [x3], #16
    add v5.4s, v16.4s, v4.4s
    mov v6.16b, v0.16b
    sha256h q0, q1, v5.4s
    sha256h2 q1, q6, v5.4s
    sha256su0 v16.4s, v17.4s
    sha256su1 v16.4s, v18.4s, v19.4s
    ld1 {v4.4s}, [x3], #16
    add v5.4s, v17.4s, v4.4s
    mov v6.16b, v0.16b
    sha256h q0, q1, v5.4s
    sha256h2 q1, q6, v5.4s
    sha256su0 v17.4s, v18.4s
    sha256su1 v17.4s, v19.4s, v16.4s
    ld1 {v4.4s}, [x3], #16
    add v5.4s, v18.4s, v4.4s
    mov v6.16b, v0.16b
    sha256h q0, q1, v5.4s
    sha256h2 q1, q6, v5.4s
    sha256su0 v18.4s, v19.4s
    sha256su1 v18.4s, v16.4s, v17.4s
    ld1 {v4.4s}, [x3], #16
    add v5.4s, v19.4s, v4.4s
    mov v6.16b, v0.16b
    sha256h q0, q1, v5.4s
    sha256h2 q1, q6, v5.4s
    sha256su0 v19.4s, v16.4s
    sha256su1 v19.4s, v17.4s, v18.4s
    ld1 {v4.4s}, [x3], #16
    add v5.4s, v16.4s, v4.4s
    mov v6.16b, v0.16b
    sha256h q0, q1, v5.4s
    sha256h2 q1, q6, v5.4s
    sha256su0 v16.4s, v17.4s
    sha256su1 v16.4s, v18.4s, v19.4s
    ld1 {v4.4s}, [x3], #16
    add v5.4s, v17.4s, v4.4s
    mov v6.16b, v0.16b
    sha256h q0, q1, v5.4s
    sha256h2 q1, q6, v5.4s
    sha256su0 v17.4s, v18.4s
    sha256su1 v17.4s, v19.4s, v16.4s
    ld1 {v4.4s}, [x3], #16
    add v5.4s, v18.4s, v4.4s
    mov v6.16b, v0.16b
    sha256h q0, q1, v5.4s
    sha256h2 q1, q6, v5.4s
    sha256su0 v18.4s, v19.4s
    sha256su1 v18.4s, v16.4s, v17.4s
    ld1 {v4.4s}, [x3], #16
    add v5.4s, v19.4s, v4.4s
    mov v6.16b, v0.16b
    sha256h q0, q1, v5.4s
    sha256h2 q1, q6, v5.4s
    sha256su0 v19.4s, v16.4s
    sha256su1 v19.4s, v17.4s, v18.4s
    ld1 {v4.4s}, [x3], #16
    add v5.4s, v16.4s, v4.4s
    mov v6.16b, v0.16b
    sha256h q0, q1, v5.4s
    sha256h2 q1, q6, v5.4s
    ld1 {v4.4s}, [x3], #16
    add v5.4s, v17.4s, v4.4s
    mov v6.16b, v0.16b
    sha256h q0, q1, v5.4s
    sha256h2 q1, q6, v5.4s
    ld1 {v4.4s}, [x3], #16
    add v5.4s, v18.4s, v4.4s
    mov v6.16b, v0.16b
    sha256h q0, q1, v5.4s
    sha256h2 q1, q6, v5.4s
    ld1 {v4.4s}, [x3], #16
    add v5.4s, v19.4s, v4.4s
    mov v6.16b, v0.16b
    sha256h q0, q1, v5.4s
    sha256h2 q1, q6, v5.4s
    add v0.4s, v0.4s, v2.4s
    add v1.4s, v1.4s, v3.4s
    st1 {v0.4s, v1.4s}, [x1]
    svc #21
"""
progs["crypto_sha1"] = """
    .arch_extension sha2
    ld1 {v0.4s}, [x1]
    ldr s1, [x1, #16]
    ld1 {v16.16b, v17.16b, v18.16b, v19.16b}, [x2]
    rev32 v16.16b, v16.16b
    rev32 v17.16b, v17.16b
    rev32 v18.16b, v18.16b
    rev32 v19.16b, v19.16b
    ld1r {v20.4s}, [x3], #4
    ld1r {v21.4s}, [x3], #4
    ld1r {v22.4s}, [x3], #4
    ld1r {v23.4s}, [x3], #4
    mov v2.16b, v0.16b
    mov v3.16b, v1.16b
    add v5.4s, v16.4s, v20.4s
    sha1h s7, s0
    sha1c q0, s1, v5.4s
    sha1su0 v16.4s, v17.4s, v18.4s
    sha1su1 v16.4s, v19.4s
    add v5.4s, v17.4s, v20.4s
    sha1h s1, s0
    sha1c q0, s7, v5.4s
    sha1su0 v17.4s, v18.4s, v19.4s
    sha1su1 v17.4s, v16.4s
    add v5.4s, v18.4s, v20.4s
    sha1h s7, s0
    sha1c q0, s1, v5.4s
    sha1su0 v18.4s, v19.4s, v16.4s
    sha1su1 v18.4s, v17.4s
    add v5.4s, v19.4s, v20.4s
    sha1h s1, s0
    sha1c q0, s7, v5.4s
    sha1su0 v19.4s, v16.4s, v17.4s
    sha1su1 v19.4s, v18.4s
    add v5.4s, v16.4s, v20.4s
    sha1h s7, s0
    sha1c q0, s1, v5.4s
    sha1su0 v16.4s, v17.4s, v18.4s
    sha1su1 v16.4s, v19.4s
    add v5.4s, v17.4s, v21.4s
    sha1h s1, s0
    sha1p q0, s7, v5.4s
    sha1su0 v17.4s, v18.4s, v19.4s
    sha1su1 v17.4s, v16.4s
    add v5.4s, v18.4s, v21.4s
    sha1h s7, s0
    sha1p q0, s1, v5.4s
    sha1su0 v18.4s, v19.4s, v16.4s
    sha1su1 v18.4s, v17.4s
    add v5.4s, v19.4s, v21.4s
    sha1h s1, s0
    sha1p q0, s7, v5.4s
    sha1su0 v19.4s, v16.4s, v17.4s
    sha1su1 v19.4s, v18.4s
    add v5.4s, v16.4s, v21.4s
    sha1h s7, s0
    sha1p q0, s1, v5.4s
    sha1su0 v16.4s, v17.4s, v18.4s
    sha1su1 v16.4s, v19.4s
    add v5.4s, v17.4s, v21.4s
    sha1h s1, s0
    sha1p q0, s7, v5.4s
    sha1su0 v17.4s, v18.4s, v19.4s
    sha1su1 v17.4s, v16.4s
    add v5.4s, v18.4s, v22.4s
    sha1h s7, s0
    sha1m q0, s1, v5.4s
    sha1su0 v18.4s, v19.4s, v16.4s
    sha1su1 v18.4s, v17.4s
    add v5.4s, v19.4s, v22.4s
    sha1h s1, s0
    sha1m q0, s7, v5.4s
    sha1su0 v19.4s, v16.4s, v17.4s
    sha1su1 v19.4s, v18.4s
    add v5.4s, v16.4s, v22.4s
    sha1h s7, s0
    sha1m q0, s1, v5.4s
    sha1su0 v16.4s, v17.4s, v18.4s
    sha1su1 v16.4s, v19.4s
    add v5.4s, v17.4s, v22.4s
    sha1h s1, s0
    sha1m q0, s7, v5.4s
    sha1su0 v17.4s, v18.4s, v19.4s
    sha1su1 v17.4s, v16.4s
    add v5.4s, v18.4s, v22.4s
    sha1h s7, s0
    sha1m q0, s1, v5.4s
    sha1su0 v18.4s, v19.4s, v16.4s
    sha1su1 v18.4s, v17.4s
    add v5.4s, v19.4s, v23.4s
    sha1h s1, s0
    sha1p q0, s7, v5.4s
    sha1su0 v19.4s, v16.4s, v17.4s
    sha1su1 v19.4s, v18.4s
    add v5.4s, v16.4s, v23.4s
    sha1h s7, s0
    sha1p q0, s1, v5.4s
    add v5.4s, v17.4s, v23.4s
    sha1h s1, s0
    sha1p q0, s7, v5.4s
    add v5.4s, v18.4s, v23.4s
    sha1h s7, s0
    sha1p q0, s1, v5.4s
    add v5.4s, v19.4s, v23.4s
    sha1h s1, s0
    sha1p q0, s7, v5.4s
    add v0.4s, v0.4s, v2.4s
    add v1.4s, v1.4s, v3.4s
    st1 {v0.4s}, [x1]
    str s1, [x1, #16]
    svc #22
"""
progs["simd_unsupported"] = """
    mov x0, #1
    .arch_extension dotprod
    sdot v0.4s, v1.16b, v2.16b
    mov x0, #2
"""
# kernel layer tests (tests/test_kernel.cpp)
progs["kernel_svc"] = """
    mov x0, #5
    mov x1, #7
    svc #0x29
    mov x2, x1
    mrs x3, cntvct_el0
    svc #0x1e
    svc #0x7
"""
progs["kernel_faults"] = """
    movz x1, #0x9000
    ldr x0, [x1]
    str x0, [x1]
    br x1
"""
progs["kernel_insn"] = """
    udf #1
    .arch_extension lse
    ldadd w0, w1, [x2]
    brk #0x55
"""
progs["brk"] = """
    mov x0, #1
    brk #0x123
"""

def hexw(w): return "0x%08x" % w
out = ["// Generated by tests/gen_encodings.py with llvm-mc; do not edit.", "// {asm, word, kind, bits, p1, p2}", "static const EncCase kEncCases[] = {"]
for asm, kind, bits, p1, p2 in cases:
    (word,) = assemble(asm + "\n")
    out.append('    {"%s", %s, K_%s, %d, 0x%xull, %d},' % (asm, hexw(word), kind, bits, p1, p2))
out.append("};")
out.append("static const ProgCase kProgs[] = {")
for name, src in progs.items():
    words = assemble(textwrap.dedent(src))
    out.append('    {"%s", {%s}},' % (name, ", ".join(hexw(w) for w in words)))
out.append("};")
kinds = sorted({c[1] for c in cases})
open(os.path.join(here, "encodings.inc"), "w").write("\n".join(out) + "\n")
open(os.path.join(here, "kinds.inc"), "w").write("// Generated by tests/gen_encodings.py; do not edit.\nenum Kind {\n" + "".join(f"    K_{k},\n" for k in kinds) + "};\n")
print(len(cases), "encodings,", len(progs), "programs")
