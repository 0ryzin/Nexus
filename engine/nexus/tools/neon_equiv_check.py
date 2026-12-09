#!/usr/bin/env python3
# AArch32 Advanced SIMD vs A64 Advanced SIMD: each AArch32 form is paired with the A64 instruction (or
# short sequence) the Arm ARM defines to compute the same thing, both assembled by llvm-mc, and run by
# vfp_vs_a64 on identical random states (A64 side with the standard FPSCR value AArch32 Advanced
# SIMD always uses). The A64 Advanced SIMD implementation is verified against Arm hardware.
#   neon_equiv_check.py <vfp_vs_a64> [states per pair] [seed]
# Registers: A32 q0/q1/q2 = A64 v0/v1/v2; A32 d0/d2/d4/d6 = low halves of v0/v1/v2/v3; v3 is scratch
# for sequences. Kinds: Q (q0 = v0), d (d0 = v0 low 64 bits), P (q0, q1 = v0, v1).
import re, subprocess, sys

runner = sys.argv[1]
states = sys.argv[2] if len(sys.argv) > 2 else "100"
pairs = []
def P(a32, a64, kind="Q"):
    pairs.append((a32, a64 if isinstance(a64, list) else [a64], kind))

AR = {8: "16b", 16: "8h", 32: "4s", 64: "2d"}     # A64 arrangement for a Q register
ARD = {8: "8b", 16: "4h", 32: "2s"}               # ... for a D register
# ---- three registers, same length ----
for sz in (8, 16, 32):
    a = AR[sz]
    for su in "su":
        for a32, a64 in (("vhadd", "hadd"), ("vqadd", "qadd"), ("vrhadd", "rhadd"), ("vhsub", "hsub"), ("vqsub", "qsub"),
                         ("vmax", "max"), ("vmin", "min"), ("vabd", "abd"), ("vaba", "aba")):
            P("%s.%s%d q0, q1, q2" % (a32, su, sz), "%s%s v0.%s, v1.%s, v2.%s" % (su, a64, a, a, a))
        for a32, a64 in (("vshl", "shl"), ("vqshl", "qshl"), ("vrshl", "rshl"), ("vqrshl", "qrshl")):
            P("%s.%s%d q0, q1, q2" % (a32, su, sz), "%s%s v0.%s, v1.%s, v2.%s" % (su, a64, a, a, a))
        P("vcgt.%s%d q0, q1, q2" % (su, sz), "%s v0.%s, v1.%s, v2.%s" % ("cmgt" if su == "s" else "cmhi", a, a, a))
        P("vcge.%s%d q0, q1, q2" % (su, sz), "%s v0.%s, v1.%s, v2.%s" % ("cmge" if su == "s" else "cmhs", a, a, a))
        P("vpmax.%s%d d0, d2, d4" % (su, sz), "%smaxp v0.%s, v1.%s, v2.%s" % (su, ARD[sz], ARD[sz], ARD[sz]), "d")
        P("vpmin.%s%d d0, d2, d4" % (su, sz), "%sminp v0.%s, v1.%s, v2.%s" % (su, ARD[sz], ARD[sz], ARD[sz]), "d")
    for a32, a64 in (("vadd", "add"), ("vsub", "sub"), ("vtst", "cmtst"), ("vceq", "cmeq"), ("vmla", "mla"), ("vmls", "mls"), ("vmul", "mul")):
        P("%s.i%d q0, q1, q2" % (a32, sz), "%s v0.%s, v1.%s, v2.%s" % (a64, a, a, a))
    P("vpadd.i%d d0, d2, d4" % sz, "addp v0.%s, v1.%s, v2.%s" % (ARD[sz], ARD[sz], ARD[sz]), "d")
    if sz != 8:
        P("vqdmulh.s%d q0, q1, q2" % sz, "sqdmulh v0.%s, v1.%s, v2.%s" % (a, a, a))
        P("vqrdmulh.s%d q0, q1, q2" % sz, "sqrdmulh v0.%s, v1.%s, v2.%s" % (a, a, a))
for su in "su":
    for a32, a64 in (("vqadd", "qadd"), ("vqsub", "qsub"), ("vshl", "shl"), ("vqshl", "qshl"), ("vrshl", "rshl"), ("vqrshl", "qrshl")):
        P("%s.%s64 q0, q1, q2" % (a32, su), "%s%s v0.2d, v1.2d, v2.2d" % (su, a64))
P("vadd.i64 q0, q1, q2", "add v0.2d, v1.2d, v2.2d"); P("vsub.i64 q0, q1, q2", "sub v0.2d, v1.2d, v2.2d")
P("vmul.p8 q0, q1, q2", "pmul v0.16b, v1.16b, v2.16b")
for a32, a64 in (("vand", "and"), ("vbic", "bic"), ("vorr", "orr"), ("vorn", "orn"), ("veor", "eor"), ("vbsl", "bsl"), ("vbit", "bit"), ("vbif", "bif")):
    P("%s q0, q1, q2" % a32, "%s v0.16b, v1.16b, v2.16b" % a64)
# floating point (standard FPSCR)
F = []
def PF(a32, a64, kind="Q"): F.append((a32, a64 if isinstance(a64, list) else [a64], kind))
for a32, a64 in (("vadd", "fadd"), ("vsub", "fsub"), ("vmul", "fmul"), ("vabd", "fabd"), ("vceq", "fcmeq"), ("vcge", "fcmge"),
                 ("vcgt", "fcmgt"), ("vacge", "facge"), ("vacgt", "facgt"), ("vmax", "fmax"), ("vmin", "fmin"),
                 ("vmaxnm", "fmaxnm"), ("vminnm", "fminnm")):
    PF("%s.f32 q0, q1, q2" % a32, "%s v0.4s, v1.4s, v2.4s" % a64)
PF("vfma.f32 q0, q1, q2", "fmla v0.4s, v1.4s, v2.4s"); PF("vfms.f32 q0, q1, q2", "fmls v0.4s, v1.4s, v2.4s")
PF("vmla.f32 q0, q1, q2", ["fmul v3.4s, v1.4s, v2.4s", "fadd v0.4s, v0.4s, v3.4s"])
PF("vmls.f32 q0, q1, q2", ["fmul v3.4s, v1.4s, v2.4s", "fneg v3.4s, v3.4s", "fadd v0.4s, v0.4s, v3.4s"])
for a32, a64 in (("vpadd", "faddp"), ("vpmax", "fmaxp"), ("vpmin", "fminp")):
    PF("%s.f32 d0, d2, d4" % a32, "%s v0.2s, v1.2s, v2.2s" % a64, "d")
# ---- shifts by immediate ----
for sz in (8, 16, 32, 64):
    a = AR[sz]
    for sh in sorted({1, sz // 2, sz - 1, sz}):
        for su in "su":
            for a32, a64 in (("vshr", "shr"), ("vsra", "sra"), ("vrshr", "rshr"), ("vrsra", "rsra")):
                P("%s.%s%d q0, q1, #%d" % (a32, su, sz, sh), "%s%s v0.%s, v1.%s, #%d" % (su, a64, a, a, sh))
        P("vsri.%d q0, q1, #%d" % (sz, sh), "sri v0.%s, v1.%s, #%d" % (a, a, sh))
    for sh in sorted({0, 1, sz // 2, sz - 1}):
        P("vshl.i%d q0, q1, #%d" % (sz, sh), "shl v0.%s, v1.%s, #%d" % (a, a, sh))
        P("vsli.%d q0, q1, #%d" % (sz, sh), "sli v0.%s, v1.%s, #%d" % (a, a, sh))
        P("vqshlu.s%d q0, q1, #%d" % (sz, sh), "sqshlu v0.%s, v1.%s, #%d" % (a, a, sh))
        for su in "su":
            P("vqshl.%s%d q0, q1, #%d" % (su, sz, sh), "%sqshl v0.%s, v1.%s, #%d" % (su, a, a, sh))
for sz in (8, 16, 32):  # narrowing: Dd = narrow(Qm >> n), n in 1..sz
    w2 = AR[2 * sz] if sz < 32 else "2d"
    for sh in sorted({1, sz // 2, sz}):
        P("vshrn.i%d d0, q1, #%d" % (2 * sz, sh), "shrn v0.%s, v1.%s, #%d" % (ARD[sz], w2, sh), "d")
        P("vrshrn.i%d d0, q1, #%d" % (2 * sz, sh), "rshrn v0.%s, v1.%s, #%d" % (ARD[sz], w2, sh), "d")
        P("vqshrun.s%d d0, q1, #%d" % (2 * sz, sh), "sqshrun v0.%s, v1.%s, #%d" % (ARD[sz], w2, sh), "d")
        P("vqrshrun.s%d d0, q1, #%d" % (2 * sz, sh), "sqrshrun v0.%s, v1.%s, #%d" % (ARD[sz], w2, sh), "d")
        for su in "su":
            P("vqshrn.%s%d d0, q1, #%d" % (su, 2 * sz, sh), "%sqshrn v0.%s, v1.%s, #%d" % (su, ARD[sz], w2, sh), "d")
            P("vqrshrn.%s%d d0, q1, #%d" % (su, 2 * sz, sh), "%sqrshrn v0.%s, v1.%s, #%d" % (su, ARD[sz], w2, sh), "d")
    for su in "su":
        for sh in sorted({1, sz - 1}):
            P("vshll.%s%d q0, d2, #%d" % (su, sz, sh), "%sshll v0.%s, v1.%s, #%d" % (su, w2, ARD[sz], sh))
        P("vmovl.%s%d q0, d2" % (su, sz), "%sxtl v0.%s, v1.%s" % (su, w2, ARD[sz]))
    P("vshll.i%d q0, d2, #%d" % (sz, sz), "shll v0.%s, v1.%s, #%d" % (w2, ARD[sz], sz))
for fb in (1, 16, 32):
    for su in "su":
        PF("vcvt.%s32.f32 q0, q1, #%d" % (su, fb), "fcvtz%s v0.4s, v1.4s, #%d" % (su, fb))
        PF("vcvt.f32.%s32 q0, q1, #%d" % (su, fb), "%scvtf v0.4s, v1.4s, #%d" % (su, fb))
# ---- modified immediate ----
for a32, a64 in (("vmov.i32 q0, #0x4500", "movi v0.4s, #0x45, lsl #8"), ("vmvn.i32 q0, #0x45000000", "mvni v0.4s, #0x45, lsl #24"),
                 ("vorr.i32 q0, #0x450000", "orr v0.4s, #0x45, lsl #16"), ("vbic.i32 q0, #0x45", "bic v0.4s, #0x45"),
                 ("vmov.i16 q0, #0x4500", "movi v0.8h, #0x45, lsl #8"), ("vorr.i16 q0, #0x45", "orr v0.8h, #0x45"),
                 ("vbic.i16 q0, #0x4500", "bic v0.8h, #0x45, lsl #8"), ("vmvn.i16 q0, #0x45", "mvni v0.8h, #0x45"),
                 ("vmov.i32 q0, #0x45ff", "movi v0.4s, #0x45, msl #8"), ("vmvn.i32 q0, #0x45ffff", "mvni v0.4s, #0x45, msl #16"),
                 ("vmov.i8 q0, #0x45", "movi v0.16b, #0x45"), ("vmov.i64 q0, #0xff00ff0000ff00ff", "movi v0.2d, #0xff00ff0000ff00ff"),
                 ("vmov.f32 q0, #-1.25", "fmov v0.4s, #-1.25")):
    P(a32, a64)
# ---- three registers, different lengths ----
for sz in (8, 16, 32):
    w2, n = AR[2 * sz] if sz < 32 else "2d", ARD[sz]
    for su in "su":
        for a32, a64 in (("vaddl", "addl"), ("vsubl", "subl"), ("vabal", "abal"), ("vabdl", "abdl"), ("vmlal", "mlal"), ("vmlsl", "mlsl"), ("vmull", "mull")):
            P("%s.%s%d q0, d2, d4" % (a32, su, sz), "%s%s v0.%s, v1.%s, v2.%s" % (su, a64, w2, n, n))
        for a32, a64 in (("vaddw", "addw"), ("vsubw", "subw")):
            P("%s.%s%d q0, q1, d4" % (a32, su, sz), "%s%s v0.%s, v1.%s, v2.%s" % (su, a64, w2, w2, n))
    for a32, a64 in (("vaddhn", "addhn"), ("vraddhn", "raddhn"), ("vsubhn", "subhn"), ("vrsubhn", "rsubhn")):
        P("%s.i%d d0, q1, q2" % (a32, 2 * sz), "%s v0.%s, v1.%s, v2.%s" % (a64, n, w2, w2), "d")
    if sz != 8:
        for a32, a64 in (("vqdmlal", "sqdmlal"), ("vqdmlsl", "sqdmlsl"), ("vqdmull", "sqdmull")):
            P("%s.s%d q0, d2, d4" % (a32, sz), "%s v0.%s, v1.%s, v2.%s" % (a64, w2, n, n))
P("vmull.p8 q0, d2, d4", "pmull v0.8h, v1.8b, v2.8b")
P("vmull.p64 q0, d2, d4", "pmull v0.1q, v1.1d, v2.1d")
# ---- two registers and a scalar (scalar in d4 = v2 low half) ----
for sz, idx in ((16, 3), (32, 1)):
    a, n, el = AR[sz], ARD[sz], "h" if sz == 16 else "s"
    w2 = AR[2 * sz] if sz < 32 else "2d"
    for a32, a64 in (("vmla", "mla"), ("vmls", "mls"), ("vmul", "mul")):
        P("%s.i%d q0, q1, d4[%d]" % (a32, sz, idx), "%s v0.%s, v1.%s, v2.%s[%d]" % (a64, a, a, el, idx))
    P("vqdmulh.s%d q0, q1, d4[%d]" % (sz, idx), "sqdmulh v0.%s, v1.%s, v2.%s[%d]" % (a, a, el, idx))
    P("vqrdmulh.s%d q0, q1, d4[%d]" % (sz, idx), "sqrdmulh v0.%s, v1.%s, v2.%s[%d]" % (a, a, el, idx))
    for su in "su":
        for a32, a64 in (("vmlal", "mlal"), ("vmlsl", "mlsl"), ("vmull", "mull")):
            P("%s.%s%d q0, d2, d4[%d]" % (a32, su, sz, idx), "%s%s v0.%s, v1.%s, v2.%s[%d]" % (su, a64, w2, n, el, idx))
    for a32, a64 in (("vqdmlal", "sqdmlal"), ("vqdmlsl", "sqdmlsl"), ("vqdmull", "sqdmull")):
        P("%s.s%d q0, d2, d4[%d]" % (a32, sz, idx), "%s v0.%s, v1.%s, v2.%s[%d]" % (a64, w2, n, el, idx))
PF("vmul.f32 q0, q1, d4[1]", "fmul v0.4s, v1.4s, v2.s[1]")
PF("vmla.f32 q0, q1, d4[1]", ["fmul v3.4s, v1.4s, v2.s[1]", "fadd v0.4s, v0.4s, v3.4s"])
PF("vmls.f32 q0, q1, d4[0]", ["fmul v3.4s, v1.4s, v2.s[0]", "fneg v3.4s, v3.4s", "fadd v0.4s, v0.4s, v3.4s"])
# ---- two registers, miscellaneous ----
for sz in (8, 16, 32):
    a = AR[sz]
    if sz < 64: P("vrev64.%d q0, q1" % sz, "rev64 v0.%s, v1.%s" % (a, a))
    if sz < 32: P("vrev32.%d q0, q1" % sz, "rev32 v0.%s, v1.%s" % (a, a))
    if sz < 16: P("vrev16.%d q0, q1" % sz, "rev16 v0.%s, v1.%s" % (a, a))
    w2 = AR[2 * sz] if sz < 32 else "2d"
    for su in "su":
        P("vpaddl.%s%d q0, q1" % (su, sz), "%saddlp v0.%s, v1.%s" % (su, w2, a))
        P("vpadal.%s%d q0, q1" % (su, sz), "%sadalp v0.%s, v1.%s" % (su, w2, a))
    for a32, a64 in (("vcls.s", "cls"), ("vclz.i", "clz"), ("vqabs.s", "sqabs"), ("vqneg.s", "sqneg"), ("vabs.s", "abs"), ("vneg.s", "neg")):
        P("%s%d q0, q1" % (a32, sz), "%s v0.%s, v1.%s" % (a64, a, a))
    for a32, a64 in (("vcgt", "cmgt"), ("vcge", "cmge"), ("vceq", "cmeq"), ("vcle", "cmle"), ("vclt", "cmlt")):
        P("%s.%s%d q0, q1, #0" % (a32, "i" if a32 == "vceq" else "s", sz), "%s v0.%s, v1.%s, #0" % (a64, a, a))
    for a32, a64 in (("vtrn", "trn"), ("vuzp", "uzp"), ("vzip", "zip")):
        P("%s.%d q0, q1" % (a32, sz), ["%s1 v3.%s, v0.%s, v1.%s" % (a64, a, a, a), "%s2 v1.%s, v0.%s, v1.%s" % (a64, a, a, a), "mov v0.16b, v3.16b"], "P")
    w2n = AR[2 * sz] if sz < 32 else "2d"
    P("vmovn.i%d d0, q1" % (2 * sz), "xtn v0.%s, v1.%s" % (ARD[sz], w2n), "d")
    P("vqmovun.s%d d0, q1" % (2 * sz), "sqxtun v0.%s, v1.%s" % (ARD[sz], w2n), "d")
    P("vqmovn.s%d d0, q1" % (2 * sz), "sqxtn v0.%s, v1.%s" % (ARD[sz], w2n), "d")
    P("vqmovn.u%d d0, q1" % (2 * sz), "uqxtn v0.%s, v1.%s" % (ARD[sz], w2n), "d")
P("vcnt.8 q0, q1", "cnt v0.16b, v1.16b"); P("vmvn q0, q1", "mvn v0.16b, v1.16b")
P("vswp d0, d2", ["mov v3.d[0], v0.d[0]", "mov v0.d[0], v1.d[0]", "mov v1.d[0], v3.d[0]"], "P")
for a32, a64 in (("vcgt", "fcmgt"), ("vcge", "fcmge"), ("vceq", "fcmeq"), ("vcle", "fcmle"), ("vclt", "fcmlt")):
    PF("%s.f32 q0, q1, #0" % a32, "%s v0.4s, v1.4s, #0.0" % a64)
for a32, a64 in (("vabs", "fabs"), ("vneg", "fneg"), ("vrecpe", "frecpe"), ("vrsqrte", "frsqrte"), ("vrintn", "frintn"), ("vrintx", "frintx"),
                 ("vrinta", "frinta"), ("vrintz", "frintz"), ("vrintm", "frintm"), ("vrintp", "frintp")):
    PF("%s.f32 q0, q1" % a32, "%s v0.4s, v1.4s" % a64)
P("vrecpe.u32 q0, q1", "urecpe v0.4s, v1.4s"); P("vrsqrte.u32 q0, q1", "ursqrte v0.4s, v1.4s")
for su in "su":
    PF("vcvt.%s32.f32 q0, q1" % su, "fcvtz%s v0.4s, v1.4s" % su)
    PF("vcvt.f32.%s32 q0, q1" % su, "%scvtf v0.4s, v1.4s" % su)
    for r in "anpm":
        PF("vcvt%s.%s32.f32 q0, q1" % (r, su), "fcvt%s%s v0.4s, v1.4s" % (r, su))
PF("vcvt.f16.f32 d0, q1", "fcvtn v0.4h, v1.4s", "d")
PF("vcvt.f32.f16 q0, d2", "fcvtl v0.4s, v1.4h")
# ---- crypto ----
for a32, a64 in (("aese.8", "aese"), ("aesd.8", "aesd"), ("aesmc.8", "aesmc"), ("aesimc.8", "aesimc")):
    P("%s q0, q1" % a32, "%s v0.16b, v1.16b" % a64)
for a32, a64 in (("sha1c.32 q0, q1, q2", "sha1c q0, s1, v2.4s"), ("sha1p.32 q0, q1, q2", "sha1p q0, s1, v2.4s"), ("sha1m.32 q0, q1, q2", "sha1m q0, s1, v2.4s"),
                 ("sha1su0.32 q0, q1, q2", "sha1su0 v0.4s, v1.4s, v2.4s"), ("sha256h.32 q0, q1, q2", "sha256h q0, q1, v2.4s"),
                 ("sha256h2.32 q0, q1, q2", "sha256h2 q0, q1, v2.4s"), ("sha256su1.32 q0, q1, q2", "sha256su1 v0.4s, v1.4s, v2.4s"),
                 ("sha1h.32 q0, q1", "sha1h s0, s1"), ("sha1su1.32 q0, q1", "sha1su1 v0.4s, v1.4s"), ("sha256su0.32 q0, q1", "sha256su0 v0.4s, v1.4s")):
    P(a32, a64)
# ---- VEXT, VTBL/VTBX, VDUP ----
for imm in (0, 3, 15):
    P("vext.8 q0, q1, q2, #%d" % imm, "ext v0.16b, v1.16b, v2.16b, #%d" % imm)
P("vext.8 d0, d2, d4, #5", "ext v0.8b, v1.8b, v2.8b, #5", "d")
P("vtbl.8 d0, {d2, d3}, d6", "tbl v0.8b, {v1.16b}, v3.8b", "d")
P("vtbx.8 d0, {d2, d3}, d6", "tbx v0.8b, {v1.16b}, v3.8b", "d")
P("vtbl.8 d0, {d2, d3, d4, d5}, d6", "tbl v0.8b, {v1.16b, v2.16b}, v3.8b", "d")
P("vtbx.8 d0, {d2, d3, d4, d5}, d6", "tbx v0.8b, {v1.16b, v2.16b}, v3.8b", "d")
P("vdup.8 q0, d4[5]", "dup v0.16b, v2.b[5]"); P("vdup.16 q0, d4[2]", "dup v0.8h, v2.h[2]"); P("vdup.32 q0, d4[1]", "dup v0.4s, v2.s[1]")

def assemble(triple, lines, attr):
    r = subprocess.run(["llvm-mc", "-triple=" + triple, "-mattr=" + attr, "-show-encoding"], input="\n".join(lines) + "\n", capture_output=True, text=True)
    if "error" in r.stderr: sys.exit("llvm-mc %s:\n%s" % (triple, r.stderr[:3000]))
    encs = re.findall(r"encoding: \[([^\]]*)\]", r.stdout)
    words = []
    for e in encs:
        b = [int(x, 16) for x in e.split(",")]
        words.append(b[0] | b[1] << 8 | b[2] << 16 | b[3] << 24)
    assert len(words) == len(lines), (triple, len(words), len(lines))
    return words

allp = [(a, b, k, "S") for a, b, k in pairs] + [(a, b, k, "S") for a, b, k in F]
a32w = assemble("armv8a-none-eabi", [p[0] for p in allp], "+neon,+crypto,+fp-armv8")
a64w = assemble("aarch64-none-elf", [t for p in allp for t in p[1]], "+neon,+aes,+sha2")
out, k = [], 0
for (a32, a64, kind, rm), w in zip(allp, a32w):
    seq = a64w[k:k + len(a64)]
    k += len(a64)
    out.append("%08x;%s;%s;0;%s;%s | %s" % (w, ",".join("%08x" % x for x in seq), kind, rm, a32, " / ".join(a64)))
res = subprocess.run([runner, states], input="\n".join(out) + "\n", capture_output=True, text=True)
print(res.stdout.strip()[-8000:])
sys.exit(res.returncode)
