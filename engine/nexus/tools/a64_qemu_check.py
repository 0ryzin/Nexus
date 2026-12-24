#!/usr/bin/env python3
# The instructions of the Switch 2's processor (Cortex-A78C) that the Switch's does not have, checked against QEMU's
# AArch64 user mode, an independent implementation: atomics (FEAT_LSE), pointer authentication, LDAPR/LDAPUR, SQRDMLAH,
# dot product, half precision, flag manipulation. A generated program holds many small tests; each loads a random state
# (registers, flags, FPCR, vectors, 32 bytes of memory), runs one or a few instructions and stores all of it. The same
# image runs under QEMU and on NEXUS (tools/a64_flat_run: interpreter or recompiler); every byte must agree.
#   a64_qemu_check.py <a64_flat_run> <interp|jit> <qemu-aarch64 | none> [count] [seed]
import collections, os, random, struct, subprocess, sys, tempfile
runner, mode, qemu = sys.argv[1:4]
count = int(sys.argv[4]) if len(sys.argv) > 4 else 3000
seed = int(sys.argv[5]) if len(sys.argv) > 5 else 1
R = random.Random(seed)
MARCH = "+v8.5a,+crypto,+fullfp16,+dotprod,+rdm,+lse,+rcpc-immo,+pauth"
# x20: the 32 bytes of memory; x30 and sp belong to the harness around a test
def x(): return "x%d" % R.choice([k for k in range(30) if k != 20])
def w(): return "w" + x()[1:]
def xz(): return R.choice([x(), x(), x(), x(), "xzr"])
def wz(): return R.choice([w(), w(), w(), w(), "wzr"])
def v(n=32): return R.randrange(n)
def h(): return "h%d" % v()
def arr(): return R.choice(["4h", "8h"])

def atomic():
    op = R.choice(["ldadd", "ldclr", "ldeor", "ldset", "ldsmax", "ldsmin", "ldumax", "ldumin", "swp"])
    order = R.choice(["", "a", "l", "al"])
    size = R.choice(["", "", "b", "h"])
    if size == "" and R.random() < .5: a, b, off = xz(), xz(), R.choice([0, 8, 16, 24])
    else: a, b, off = wz(), wz(), R.randrange(0, 32, {"": 4, "h": 2, "b": 1}[size])
    base = R.choice([k for k in range(30) if k != 20 and "x%d" % k not in (a, b) and "w%d" % k not in (a, b)])
    return op, ["add x%d, x20, #%d" % (base, off), "%s%s%s %s, %s, [x%d]" % (op, order, size, a, b, base)]
def cas():
    order, size = R.choice(["", "a", "l", "al"]), R.choice(["", "", "b", "h"])
    wide = size == "" and R.random() < .5
    a, b = (xz(), xz()) if wide else (wz(), wz())
    n = 8 if wide else {"": 4, "h": 2, "b": 1}[size]
    pre = []
    if R.random() < .6 and not a.endswith("zr"): # what is expected is there
        pre = ["ldr%s %s, [x20]" % (size, a)]
    return "cas", pre + ["cas%s%s %s, %s, [x20]" % (order, size, a, b)]
def casp():
    order, wide = R.choice(["", "a", "l", "al"]), R.random() < .5
    a, b = R.choice([0, 2, 4, 6, 8, 10]), R.choice([12, 14, 16, 18, 22, 24, 26, 28])
    r = "x" if wide else "w"
    pre = ["ldp %s%d, %s%d, [x20]" % (r, a, r, a + 1)] if R.random() < .6 else []
    return "casp", pre + ["casp%s %s%d, %s%d, %s%d, %s%d, [x20]" % (order, r, a, r, a + 1, r, b, r, b + 1)]
def pac(): # what is signed is not compared (the keys differ), only what comes back from checking it
    a, b, k = x(), x(), R.choice(["ia", "ib", "da", "db"])
    if a == b: b = "sp"
    t = R.randrange(6)
    canon = ["sbfx %s, %s, #0, #40" % (a, a)]
    if t == 0: return "pac", canon + ["pac%s %s, %s" % (k, a, b), "aut%s %s, %s" % (k, a, b)]
    if t == 1: return "pacz", canon + ["pac%sza %s" % (k[0], a) if k[1] == "a" else "pac%szb %s" % (k[0], a), "aut%sz%s %s" % (k[0], k[1], a)]
    if t == 2: return "xpac", canon + ["pac%s %s, %s" % (k, a, b), "xpac%s %s" % (k[0], a)]
    if t == 3: return "blraa", ["adr x28, 7f", "paciza x28", "blraaz x28", "b 8f", "7: mov x27, x30", "br x30", "8: mov x28, #0", "adr x26, 7b", "sub x27, x27, x26"]
    if t == 4: return "braa", ["mov x27, #5", "adr x28, 7f", "pacib x28, x27", "brab x28, x27", "mov x26, #1", "7: mov x28, #0"]
    return "ldraa", ["str x20, [x20, #8]", "mov x27, x20", "pacdza x27", "ldraa x26, [x27, #8]%s" % R.choice(["", "!"]), "xpacd x27", "sub x26, x26, x20", "sub x27, x27, x20", "str xzr, [x20, #8]"]
def rcpc():
    s = R.choice(["", "b", "h"]); t = R.randrange(4); off = R.randrange(0, 24, 8)
    if t == 0: return "ldapr", ["ldapr%s %s, [x20]" % (s, w())]
    if t == 1: return "ldapur", ["ldapur%s %s, [x20, #%d]" % (s, w() if s or R.random() < .5 else x(), off)]
    if t == 2: return "stlur", ["stlur%s %s, [x20, #%d]" % (s, wz() if s or R.random() < .5 else xz(), off)]
    return "ldapurs", [R.choice(["ldapursb %s", "ldapursh %s", "ldapursw %s"]) % x() + ", [x20, #%d]" % off]
def flags():
    return R.choice([("rmif", ["rmif %s, #%d, #%d" % (xz(), R.randrange(64), R.randrange(16))]), ("setf", [R.choice(["setf8 ", "setf16 "]) + wz()]),
                     ("cfinv", ["cfinv"]), ("xaflag", ["xaflag"]), ("axflag", ["axflag"])])
def rdm():
    n, t = R.choice(["sqrdmlah", "sqrdmlsh"]), R.randrange(4)
    s = R.choice("hs")
    if t == 0: a = R.choice(["4h", "8h"] if s == "h" else ["2s", "4s"]); return n, ["%s v%d.%s, v%d.%s, v%d.%s" % (n, v(), a, v(), a, v(), a)]
    if t == 1: a = R.choice(["4h", "8h"] if s == "h" else ["2s", "4s"]); return n, ["%s v%d.%s, v%d.%s, v%d.%s[%d]" % (n, v(), a, v(), a, v(16), s, R.randrange(8 if s == "h" else 4))]
    if t == 2: return n, ["%s %s%d, %s%d, %s%d" % (n, s, v(), s, v(), s, v())]
    return n, ["%s %s%d, %s%d, v%d.%s[%d]" % (n, s, v(), s, v(), v(16), s, R.randrange(8 if s == "h" else 4))]
def dot():
    n = R.choice(["sdot", "udot"]); a, b = R.choice([("2s", "8b"), ("4s", "16b")])
    if R.random() < .5: return n, ["%s v%d.%s, v%d.%s, v%d.%s" % (n, v(), a, v(), b, v(), b)]
    return n, ["%s v%d.%s, v%d.%s, v%d.4b[%d]" % (n, v(), a, v(), b, v(), R.randrange(4))]
V3 = "fmaxnm fminnm fmla fmls fadd fsub fmulx fcmeq fmax fmin frecps frsqrts fmaxnmp fminnmp faddp fmul fcmge fcmgt facge facgt fmaxp fminp fdiv fabd".split()
S3 = "fmulx fcmeq frecps frsqrts fcmge fcmgt facge facgt fabd fadd fsub fmul fdiv fmax fmin fmaxnm fminnm fnmul".split()
V2 = "fabs fneg frintn frintp frinta frintm frintz frintx frinti fcvtns fcvtnu fcvtps fcvtpu fcvtms fcvtmu fcvtzs fcvtzu fcvtas fcvtau scvtf ucvtf frecpe frsqrte fsqrt".split()
S2 = "fcvtns fcvtnu fcvtps fcvtpu fcvtms fcvtmu fcvtzs fcvtzu fcvtas fcvtau scvtf ucvtf frecpe frsqrte frecpx fsqrt fabs fneg frintn frinta".split()
def fp16():
    t = R.randrange(12); a = arr()
    if t <= 1: n = R.choice(V3); return "v " + n, ["%s v%d.%s, v%d.%s, v%d.%s" % (n, v(), a, v(), a, v(), a)]
    if t == 2: n = R.choice(S3); return "s " + n, ["%s %s, %s, %s" % (n, h(), h(), h())]
    if t <= 4: n = R.choice(V2); return "v " + n, ["%s v%d.%s, v%d.%s" % (n, v(), a, v(), a)]
    if t == 5: n = R.choice(S2); return "s " + n, ["%s %s, %s" % (n, h(), h())]
    if t == 6:
        n = R.choice(["fcmgt", "fcmge", "fcmeq", "fcmle", "fcmlt"])
        return "0 " + n, ["%s v%d.%s, v%d.%s, #0.0" % (n, v(), a, v(), a)] if R.random() < .5 else ["%s %s, %s, #0.0" % (n, h(), h())]
    if t == 7: n = R.choice(["fmaxnmv", "fminnmv", "fmaxv", "fminv"]); return n, ["%s %s, v%d.%s" % (n, h(), v(), a)]
    if t == 8: n = R.choice(["fmaxnmp", "fminnmp", "fmaxp", "fminp", "faddp"]); return "p " + n, ["%s %s, v%d.2h" % (n, h(), v())]
    if t == 9:
        n = R.choice(["scvtf", "ucvtf", "fcvtzs", "fcvtzu"]); k = R.randrange(1, 17)
        # (not FCVTZS Hd, Hn, #k: QEMU leaves the sign of a negative result in bits 16-31 of the register)
        return "x " + n, ["%s v%d.%s, v%d.%s, #%d" % (n, v(), a, v(), a, k)] if n == "fcvtzs" or R.random() < .5 else ["%s %s, %s, #%d" % (n, h(), h(), k)]
    if R.random() < .2: return "fcvt", [R.choice(["fcvt s%d, h%d", "fcvt h%d, s%d", "fcvt d%d, h%d", "fcvt h%d, d%d", "fcvtl v%d.4s, v%d.4h", "fcvtl2 v%d.4s, v%d.8h", "fcvtn v%d.4h, v%d.4s"]) % (v(), v())]
    n = R.choice(["fmla", "fmls", "fmul", "fmulx"]); i = R.randrange(8)
    return "i " + n, ["%s v%d.%s, v%d.%s, v%d.h[%d]" % (n, v(), a, v(), a, v(16), i)] if t == 10 else ["%s %s, %s, v%d.h[%d]" % (n, h(), h(), v(16), i)]

kinds = [atomic, atomic, cas, casp, pac, rcpc, flags, rdm, dot, fp16, fp16, fp16, fp16, fp16]
tests = [R.choice(kinds)() for _ in range(count)]

H16 = [0, 0x8000, 0x3C00, 0xBC00, 0x7C00, 0xFC00, 0x7E00, 0x7C01, 0xFD00, 0xFFFF, 1, 0x83FF, 0x400, 0x7BFF, 0xFBFF, 0x4000, 0x7FFF, 0x8001]
def rh(): return R.choice(H16) if R.random() < .3 else R.getrandbits(16)
def r64():
    t = R.random()
    if t < .2: return R.choice([0, 1, 2**63, 2**64 - 1, 2**31, 2**32 - 1, 0x7FFFFFFFFFFFFFFF, 0x7FFFFFFF, 0x80, 0xFF, 0x8000])
    return R.getrandbits(64)
def state():
    g = [r64() for _ in range(31)]
    fpcr = R.choice([0, 0, R.getrandbits(32) & (0x7 << 24 | 3 << 22 | 1 << 19)])
    vec = [rh() for _ in range(256)]
    if R.random() < .3: vec = [R.choice([0x8000, 0x7FFF, 0, 0xFFFF]) if R.random() < .5 else e for e in vec]
    return struct.pack("<4Q", *[r64() for _ in range(4)]) + struct.pack("<31Q", *g) + struct.pack("<3Q", R.getrandbits(4) << 28, fpcr, 0) + struct.pack("<256H", *vec)
SIZE = 32 + 31 * 8 + 24 + 512
CODE = 0x10000
asm = [".text", ".globl _start", "_start:"]
for k, (_, lines) in enumerate(tests): # the record: 32 bytes of memory, x0-x30, NZCV, FPCR, FPSR, v0-v31
    asm += ["movz x30, #:abs_g1:rec_%d" % k, "movk x30, #:abs_g0_nc:rec_%d" % k, "mov sp, x30"]
    asm += ["ldp q%d, q%d, [sp, #%d]" % (n, n + 1, 304 + 16 * n) for n in range(0, 32, 2)]
    asm += ["ldp x0, x1, [sp, #280]", "msr nzcv, x0", "msr fpcr, x1", "msr fpsr, xzr"]
    asm += ["ldp x%d, x%d, [sp, #%d]" % (n, n + 1, 32 + 8 * n) for n in range(0, 30, 2)]
    asm += ["mov x20, sp"] + lines
    asm += ["mov x20, #0", "mov x30, #0"]
    asm += ["stp x%d, x%d, [sp, #%d]" % (n, n + 1, 32 + 8 * n) for n in range(0, 30, 2)]
    asm += ["mrs x0, nzcv", "mrs x1, fpsr", "str x0, [sp, #280]", "str x1, [sp, #296]", "msr fpcr, xzr"]
    asm += ["stp q%d, q%d, [sp, #%d]" % (n, n + 1, 304 + 16 * n) for n in range(0, 32, 2)]
total = SIZE * count
asm += ["mov x0, #1", "adrp x1, rec_0", "add x1, x1, :lo12:rec_0", "movz x2, #%d, lsl #16" % (total >> 16), "movk x2, #%d" % (total & 0xFFFF),
        "mov x8, #64", "svc #0", "mov x0, #0", "mov x8, #93", "svc #0", ".data", ".balign 16"]
for k in range(count): asm += ["rec_%d: .byte %s" % (k, ",".join(map(str, state())))]
assert SIZE % 16 == 0
with tempfile.TemporaryDirectory() as d:
    s, o, elf, img = (os.path.join(d, n) for n in ("t.s", "t.o", "t.elf", "t.bin"))
    open(s, "w").write("\n".join(asm) + "\n")
    subprocess.run(["llvm-mc", "-triple=aarch64-linux-gnu", "-mattr=" + MARCH, "-filetype=obj", s, "-o", o], check=True)
    subprocess.run(["ld.lld", "-static", "-z", "max-page-size=4096", "--image-base=0x%x" % (CODE - 0x1000), "-Ttext=0x%x" % CODE, "-e", "_start", o, "-o", elf], check=True)
    subprocess.run(["llvm-objcopy", "-O", "binary", elf, img], check=True)
    n = subprocess.run([runner, mode, img, "%x" % CODE], capture_output=True)
    if n.returncode == 77: print("no recompiler for this host"); sys.exit(77)
    if n.returncode or len(n.stdout) != total: sys.exit("NEXUS failed: %d %s" % (n.returncode, n.stderr.decode()[:500]))
    if qemu == "none": print("NEXUS only (no QEMU): %d tests ran" % count); sys.exit(0)
    q = subprocess.run([qemu, "-cpu", "max", elf], capture_output=True)
    if q.returncode or len(q.stdout) != total: sys.exit("qemu failed: %d %s" % (q.returncode, q.stderr.decode()[:500]))
names = ["mem%d" % k for k in range(4)] + ["x%d" % k for k in range(31)] + ["nzcv", "fpcr", "fpsr"] + [t % k for k in range(32) for t in ("v%d.lo", "v%d.hi")]
fails, ex = collections.Counter(), {}
for k, (name, lines) in enumerate(tests):
    a, b = (struct.unpack("<%dQ" % (SIZE // 8), t[k * SIZE:(k + 1) * SIZE]) for t in (q.stdout, n.stdout))
    if a != b:
        fails[name] += 1
        ex.setdefault(name, "%s: %s" % ("; ".join(lines), ", ".join("%s qemu %x nexus %x" % (names[j], a[j], b[j]) for j in range(len(a)) if a[j] != b[j])[:300]))
print("AArch64 (Switch 2 processor) vs QEMU, %s: %d tests of %d kinds, %d differ" % (mode, count, len({t[0] for t in tests}), sum(fails.values())))
for name, c in fails.most_common(40): print("FAIL %-10s x%d  %s" % (name, c, ex[name]))
sys.exit(1 if fails else 0)
