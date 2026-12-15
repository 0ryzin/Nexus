#!/usr/bin/env python3
# AArch32 VFP vs A64 floating point: each VFP form is paired with an A64 instruction sequence that the
# Arm ARM defines to give the same result (e.g. VMLA = FMUL then FADD, VNMLA = negated product added
# to the negated accumulator, VCVTR = FCVT{N,P,M,Z}S for the rounding mode in FPSCR). Both sides are
# assembled by llvm-mc and run by vfp_vs_a64 on random states.
#   vfp_equiv_check.py <vfp_vs_a64> [states per pair] [seed]
# Register use: A32 s0/s4/s8 and d0/d2/d4 are V0/V1/V2's low lanes, i.e. A64 s0/s1/s2 and d0/d1/d2;
# V3 (A64 s3/d3/h3) and x9 are scratch for multi-instruction sequences.
import random, re, subprocess, sys

runner = sys.argv[1]
states = sys.argv[2] if len(sys.argv) > 2 else "200"
seed = int(sys.argv[3]) if len(sys.argv) > 3 else 1
rnd = random.Random(seed)
pairs = []  # (a32 text, [a64 texts], kind, a32 dest, rmode)

def P(a32, a64, kind, dest, rmode="-"):
    pairs.append((a32, a64 if isinstance(a64, list) else [a64], kind, dest, rmode))

for t, d, n, m, D, N, M, k, dst in (("f32", "s0", "s4", "s8", "s0", "s1", "s2", "S", 0), ("f64", "d0", "d2", "d4", "d0", "d1", "d2", "D", 0)):
    sc = "s3" if t == "f32" else "d3"
    for a32, a64 in (("vadd", "fadd"), ("vsub", "fsub"), ("vmul", "fmul"), ("vdiv", "fdiv"), ("vnmul", "fnmul"),
                     ("vmaxnm", "fmaxnm"), ("vminnm", "fminnm")):
        P("%s.%s %s, %s, %s" % (a32, t, d, n, m), "%s %s, %s, %s" % (a64, D, N, M), k, dst)
    P("vmla.%s %s, %s, %s" % (t, d, n, m), ["fmul %s, %s, %s" % (sc, N, M), "fadd %s, %s, %s" % (D, D, sc)], k, dst)
    P("vmls.%s %s, %s, %s" % (t, d, n, m), ["fmul %s, %s, %s" % (sc, N, M), "fneg %s, %s" % (sc, sc), "fadd %s, %s, %s" % (D, D, sc)], k, dst)
    P("vnmla.%s %s, %s, %s" % (t, d, n, m), ["fmul %s, %s, %s" % (sc, N, M), "fneg %s, %s" % (sc, sc), "fneg %s, %s" % (D, D), "fadd %s, %s, %s" % (D, D, sc)], k, dst)
    P("vnmls.%s %s, %s, %s" % (t, d, n, m), ["fmul %s, %s, %s" % (sc, N, M), "fneg %s, %s" % (D, D), "fadd %s, %s, %s" % (D, D, sc)], k, dst)
    for a32, a64 in (("vfma", "fmadd"), ("vfms", "fmsub"), ("vfnma", "fnmadd"), ("vfnms", "fnmsub")):
        P("%s.%s %s, %s, %s" % (a32, t, d, n, m), "%s %s, %s, %s, %s" % (a64, D, N, M, D), k, dst)
    for a32, a64 in (("vabs", "fabs"), ("vneg", "fneg"), ("vsqrt", "fsqrt"), ("vmov", "fmov"), ("vrintz", "frintz"),
                     ("vrintr", "frinti"), ("vrintx", "frintx"), ("vrinta", "frinta"), ("vrintn", "frintn"),
                     ("vrintp", "frintp"), ("vrintm", "frintm")):
        P("%s.%s %s, %s" % (a32, t, d, n), "%s %s, %s" % (a64, D, N), k, dst)
    for cc in ("eq", "vs", "ge", "gt"):
        P("vsel%s.%s %s, %s, %s" % (cc, t, d, n, m), "fcsel %s, %s, %s, %s" % (D, N, M, cc), k, dst)
    for e in ("", "e"):
        P("vcmp%s.%s %s, %s" % (e, t, d, n), "fcmp%s %s, %s" % (e, D, N), "F", 0)
        P("vcmp%s.%s %s, #0" % (e, t, d), "fcmp%s %s, #0.0" % (e, D), "F", 0)
    for imm in rnd.sample(range(256), 12):  # VMOV (immediate): the 256 VFPExpandImm constants
        sign, b6, b54, frac = imm >> 7, (imm >> 6) & 1, (imm >> 4) & 3, imm & 15
        val = (-1) ** sign * (1 + frac / 16) * 2.0 ** ((-b6 << 2 | b54) if b6 else (b54 + 1)) if False else None
        # value from the Arm ARM's VFPExpandImm: exponent = NOT(b6):Replicate(b6):b5:b4 (biased)
        e = ((0 if b6 else 4) | b54) - 3 if True else 0
        val = (-1) ** sign * (16 + frac) / 16 * 2.0 ** e
        P("vmov.%s %s, #%r" % (t, d, val), "fmov %s, #%r" % (D, val), k, dst)
# conversions
P("vcvt.f64.f32 d0, s4", "fcvt d0, s1", "D", 0)
P("vcvt.f32.f64 s0, d2", "fcvt s0, d1", "S", 0)
for u, a in (("s", "s"), ("u", "u")):
    P("vcvt.%s32.f32 s0, s4" % u, "fcvtz%s s0, s1" % a, "S", 0)
    P("vcvt.%s32.f64 s0, d2" % u, ["fcvtz%s w9, d1" % a, "fmov s0, w9"], "S", 0)
    for mode, ins in ((0, "n"), (1, "p"), (2, "m"), (3, "z")):
        P("vcvtr.%s32.f32 s0, s4" % u, "fcvt%s%s s0, s1" % (ins, a), "S", 0, str(mode))
        P("vcvtr.%s32.f64 s0, d2" % u, ["fcvt%s%s w9, d1" % (ins, a), "fmov s0, w9"], "S", 0, str(mode))
    for r in ("a", "n", "p", "m"):
        P("vcvt%s.%s32.f32 s0, s4" % (r, u), "fcvt%s%s s0, s1" % (r, a), "S", 0)
        P("vcvt%s.%s32.f64 s0, d2" % (r, u), ["fcvt%s%s w9, d1" % (r, a), "fmov s0, w9"], "S", 0)
    P("vcvt.f32.%s32 s0, s4" % u, "%scvtf s0, s1" % a, "S", 0)
    P("vcvt.f64.%s32 d0, s4" % u, ["fmov w9, s1", "%scvtf d0, w9" % a], "D", 0)
    for fb in (1, 7, 16, 31, 32):
        P("vcvt.%s32.f32 s0, s0, #%d" % (u, fb), "fcvtz%s s0, s0, #%d" % (a, fb), "S", 0)
        # fixed to float rounds to nearest even in A32 whatever FPSCR.RMode is (Arm ARM FixedToFP with
        # FPRounding_TIEEVEN); A64 SCVTF/UCVTF follow FPCR, so they are compared with RMode nearest ("N")
        P("vcvt.f32.%s32 s0, s0, #%d" % (u, fb), "%scvtf s0, s0, #%d" % (a, fb), "S", 0, "N")
        ext = "sxtw x9, w9" if u == "s" else "mov w9, w9"
        P("vcvt.%s32.f64 d0, d0, #%d" % (u, fb), ["fcvtz%s w9, d0, #%d" % (a, fb), ext, "fmov d0, x9"], "D", 0)
        P("vcvt.f64.%s32 d0, d0, #%d" % (u, fb), ["fmov x9, d0", "%scvtf d0, w9, #%d" % (a, fb)], "D", 0, "N")
# half precision (VCVTB/VCVTT): bottom / top half of an S register
P("vcvtb.f32.f16 s0, s4", "fcvt s0, h1", "S", 0)
P("vcvtt.f32.f16 s0, s4", ["mov h3, v1.h[1]", "fcvt s0, h3"], "S", 0)
P("vcvtb.f64.f16 d0, s4", "fcvt d0, h1", "D", 0)
P("vcvtt.f64.f16 d0, s4", ["mov h3, v1.h[1]", "fcvt d0, h3"], "D", 0)
P("vcvtb.f16.f32 s0, s4", ["fcvt h3, s1", "mov v0.h[0], v3.h[0]"], "S", 0)
P("vcvtt.f16.f32 s0, s4", ["fcvt h3, s1", "mov v0.h[1], v3.h[0]"], "S", 0)
P("vcvtb.f16.f64 s0, d2", ["fcvt h3, d1", "mov v0.h[0], v3.h[0]"], "S", 0)
P("vcvtt.f16.f64 s0, d2", ["fcvt h3, d1", "mov v0.h[1], v3.h[0]"], "S", 0)

def assemble(triple, lines, attr):
    r = subprocess.run(["llvm-mc", "-triple=" + triple, "-mattr=" + attr, "-show-encoding"], input="\n".join(lines) + "\n", capture_output=True, text=True)
    if "error" in r.stderr: sys.exit("llvm-mc %s:\n%s" % (triple, r.stderr[:3000]))
    encs = re.findall(r"@ encoding: \[([^\]]*)\]", r.stdout) or re.findall(r"// encoding: \[([^\]]*)\]", r.stdout)
    words = []
    for e in encs:
        b = [int(x, 16) for x in e.split(",")]
        words.append(b[0] | b[1] << 8 | b[2] << 16 | b[3] << 24)
    assert len(words) == len(lines), (triple, len(words), len(lines))
    return words

a32w = assemble("armv8a-none-eabi", [p[0] for p in pairs], "+fp-armv8")
a64w = assemble("aarch64-none-elf", [t for p in pairs for t in p[1]], "+fullfp16")
out, k = [], 0
for (a32, a64, kind, dest, rm), w in zip(pairs, a32w):
    seq = a64w[k:k + len(a64)]
    k += len(a64)
    out.append("%08x;%s;%s;%d;%s;%s | %s" % (w, ",".join("%08x" % x for x in seq), kind, dest, rm, a32, " / ".join(a64)))
res = subprocess.run([runner, states], input="\n".join(out) + "\n", capture_output=True, text=True)
print(res.stdout.strip()[-6000:])
sys.exit(res.returncode)
