#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Instruction-level vectors for scalar floating point: real instruction words assembled by LLVM
# (llvm-mc), expected register/flag results from the exact-rational oracle in fp_oracle.py.
# The C++ test (tests/test_fpinsn.cpp) loads each vector into the interpreter, executes the word, and
# compares V0, X0, NZCV and FPSR. Line format (all hex):
#   word fpcr nzcv v1 v2 v3 x1 junk -> v0lo v0hi x0 nzcv fpsr
import random, re, subprocess, sys, os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fp_oracle as O
from fractions import Fraction as Fr

X0_INIT = 0x1122334455667788
V0_INIT = (0xA5A5A5A5A5A5A5A5, 0x5A5A5A5A5A5A5A5A)
CONDS = ['eq', 'ne', 'cs', 'cc', 'mi', 'pl', 'vs', 'vc', 'hi', 'ls', 'ge', 'lt', 'gt', 'le', 'al']
REG = {'h': 'h', 's': 's', 'd': 'd'}
BITS = {'h': 16, 's': 32, 'd': 64}

def cond_holds(c, n, z, cf, v):
    t = {'eq': z, 'ne': not z, 'cs': cf, 'cc': not cf, 'mi': n, 'pl': not n, 'vs': v, 'vc': not v,
         'hi': cf and not z, 'ls': (not cf) or z, 'ge': n == v, 'lt': n != v, 'gt': (not z) and n == v,
         'le': z or n != v, 'al': True}
    return bool(t[c])

def sign_bit(f): return 1 << (BITS[f] - 1)
def neg(f, b): return b ^ sign_bit(f)

def expand_imm(f, imm8):  # VFPExpandImm, written out per format
    s = (imm8 >> 7) & 1; b6 = (imm8 >> 6) & 1; hi2 = (imm8 >> 4) & 3; lo4 = imm8 & 15
    E = {'h': 5, 's': 8, 'd': 11}[f]; F = {'h': 10, 's': 23, 'd': 52}[f]
    exp = ((b6 ^ 1) << (E - 1)) | ((((1 << (E - 3)) - 1) if b6 else 0) << 2) | hi2
    frac = lo4 << (F - 4)
    return (s << (E + F)) | (exp << F) | frac

def imm_text(f, imm8):  # the decimal value of the 8-bit float, for the assembler
    s = -1 if (imm8 >> 7) & 1 else 1
    e = ((imm8 >> 4) & 7); m = imm8 & 15
    # value = (16 + m)/16 * 2^(e-3 or e+1): exponent = 4 - 3? imm8<6:4> as signed: e in [0..7] -> 2^(e<4 ? e+1 : e-7)
    exp = e + 1 if e < 4 else e - 7
    val = s * Fr(16 + m, 16) * Fr(2) ** exp
    return "%.12g" % float(val)

def assemble(lines):
    src = "\n".join(lines) + "\n"
    r = subprocess.run(["llvm-mc", "-triple=aarch64", "-mattr=+fullfp16,+v8.5a", "-show-encoding"], input=src, capture_output=True, text=True)
    words = []
    for l in r.stdout.splitlines():
        m = re.search(r"encoding: \[(0x[0-9a-f]{2}),(0x[0-9a-f]{2}),(0x[0-9a-f]{2}),(0x[0-9a-f]{2})\]", l)
        if m: words.append(sum(int(m.group(k + 1), 16) << (8 * k) for k in range(4)))
    if len(words) != len(lines):
        sys.stderr.write(r.stderr[:2000]); raise SystemExit("assembler produced %d of %d words" % (len(words), len(lines)))
    return words

class Case:
    """one instruction template; fn(inputs) -> dict(v0=(lo,hi), x0=, nzcv=, fl=)"""
    def __init__(self, asm, fn, fmt='s'): self.asm, self.fn, self.fmt = asm, fn, fmt

def build_cases():
    cases = []
    def add(asm, fn, f): cases.append(Case(asm, fn, f))
    for f in 'hsd':
        r = REG[f]
        def scalar(res_bits, fl): return dict(v0=(res_bits, 0), fl=fl)
        for name, fn in (('fadd', lambda f_, a, b, c, p: O.op_add(f_, a, b, p)), ('fsub', lambda f_, a, b, c, p: O.op_add(f_, a, b, p, True)),
                         ('fmul', lambda f_, a, b, c, p: O.op_mul(f_, a, b, p)), ('fdiv', lambda f_, a, b, c, p: O.op_div(f_, a, b, p)),
                         ('fmax', lambda f_, a, b, c, p: O.op_maxmin(f_, a, b, p, True, False)), ('fmin', lambda f_, a, b, c, p: O.op_maxmin(f_, a, b, p, False, False)),
                         ('fmaxnm', lambda f_, a, b, c, p: O.op_maxmin(f_, a, b, p, True, True)), ('fminnm', lambda f_, a, b, c, p: O.op_maxmin(f_, a, b, p, False, True))):
            add("%s %s0, %s1, %s2" % (name, r, r, r), (lambda fn: lambda I: scalar(*fn(I['f'], I['a'], I['b'], I['c'], I['fpcr'])))(fn), f)
        add("fnmul %s0, %s1, %s2" % (r, r, r), lambda I: (lambda rb: scalar(neg(I['f'], rb[0]), rb[1]))(O.op_mul(I['f'], I['a'], I['b'], I['fpcr'])), f)
        # fused multiply-add family: Rd = +/-Ra +/- Rn*Rm
        def fused(na, nn):
            def fn(I):
                fm = I['f']; a = neg(fm, I['a']) if nn else I['a']; c = neg(fm, I['c']) if na else I['c']
                return scalar(*O.op_fma(fm, c, a, I['b'], I['fpcr']))
            return fn
        add("fmadd %s0, %s1, %s2, %s3" % (r, r, r, r), fused(False, False), f)
        add("fmsub %s0, %s1, %s2, %s3" % (r, r, r, r), fused(False, True), f)
        add("fnmadd %s0, %s1, %s2, %s3" % (r, r, r, r), fused(True, True), f)
        add("fnmsub %s0, %s1, %s2, %s3" % (r, r, r, r), fused(True, False), f)
        add("fsqrt %s0, %s1" % (r, r), lambda I: scalar(*O.op_sqrt(I['f'], I['a'], I['fpcr'])), f)
        add("fabs %s0, %s1" % (r, r), lambda I: scalar(I['a'] & ~sign_bit(I['f']), 0), f)
        add("fneg %s0, %s1" % (r, r), lambda I: scalar(neg(I['f'], I['a']), 0), f)
        add("fmov %s0, %s1" % (r, r), lambda I: scalar(I['a'], 0), f)
        for nm, rm in (('n', 0), ('p', 1), ('m', 2), ('z', 3), ('a', 4)):
            add("frint%s %s0, %s1" % (nm, r, r), (lambda rm: lambda I: scalar(*O.op_roundint(I['f'], I['a'], I['fpcr'], rm, False)))(rm), f)
        add("frintx %s0, %s1" % (r, r), lambda I: scalar(*O.op_roundint(I['f'], I['a'], I['fpcr'], O.rmode(I['fpcr']), True)), f)
        add("frinti %s0, %s1" % (r, r), lambda I: scalar(*O.op_roundint(I['f'], I['a'], I['fpcr'], O.rmode(I['fpcr']), False)), f)
        for nm, sig in (('fcmp', False), ('fcmpe', True)):
            add("%s %s1, %s2" % (nm, r, r), (lambda sig: lambda I: dict(nzcv=O.op_compare(I['f'], I['a'], I['b'], I['fpcr'], sig)[0], fl=O.op_compare(I['f'], I['a'], I['b'], I['fpcr'], sig)[1]))(sig), f)
            add("%s %s1, #0.0" % (nm, r), (lambda sig: lambda I: dict(nzcv=O.op_compare(I['f'], I['a'], 0, I['fpcr'], sig)[0], fl=O.op_compare(I['f'], I['a'], 0, I['fpcr'], sig)[1]))(sig), f)
        for cnd in CONDS:
            for nz in (0, 5, 10, 15):
                for nm, sig in (('fccmp', False), ('fccmpe', True)):
                    def fn(I, cnd=cnd, nz=nz, sig=sig):
                        n, z, cf, v = [(I['nzcv'] >> k) & 1 for k in (3, 2, 1, 0)]
                        if cond_holds(cnd, n, z, cf, v):
                            res, fl = O.op_compare(I['f'], I['a'], I['b'], I['fpcr'], sig); return dict(nzcv=res, fl=fl)
                        return dict(nzcv=nz, fl=0)
                    add("%s %s1, %s2, #%d, %s" % (nm, r, r, nz, cnd), fn, f)
            add("fcsel %s0, %s1, %s2, %s" % (r, r, r, cnd),
                (lambda cnd: lambda I: scalar(I['a'] if cond_holds(cnd, *[(I['nzcv'] >> k) & 1 for k in (3, 2, 1, 0)]) else I['b'], 0))(cnd), f)
        for g in 'hsd':
            if g != f:
                add("fcvt %s0, %s1" % (REG[g], r), (lambda g: lambda I: (lambda rb: dict(v0=(rb[0], 0), fl=rb[1]))(O.op_convert(I['f'], g, I['a'], I['fpcr'])))(g), f)
        for sf, xr in ((0, 'w'), (1, 'x')):
            ib = 32 if sf == 0 else 64
            for nm, rm in (('n', 0), ('p', 1), ('m', 2), ('z', 3), ('a', 4)):
                for uns, us in ((0, 's'), (1, 'u')):
                    add("fcvt%s%s %s0, %s1" % (nm, us, xr, r), (lambda rm, uns, ib: lambda I: (lambda rb: dict(x0=rb[0], fl=rb[1]))(O.op_tofixed(I['f'], I['a'], I['fpcr'], 0, uns, ib, rm)))(rm, uns, ib), f)
            for uns, us in ((0, 's'), (1, 'u')):
                add("%scvtf %s0, %s1" % (us, r, xr), (lambda uns, ib: lambda I: (lambda rb: dict(v0=(rb[0], 0), fl=rb[1]))(O.op_fromfixed(I['f'], I['x1'], I['fpcr'], 0, uns, ib, O.rmode(I['fpcr']))))(uns, ib), f)
                for fb in (1, 2, 5, 16, ib - 1, ib):
                    add("fcvtz%s %s0, %s1, #%d" % (us, xr, r, fb), (lambda uns, ib, fb: lambda I: (lambda rb: dict(x0=rb[0], fl=rb[1]))(O.op_tofixed(I['f'], I['a'], I['fpcr'], fb, uns, ib, 3)))(uns, ib, fb), f)
                    add("%scvtf %s0, %s1, #%d" % (us, r, xr, fb), (lambda uns, ib, fb: lambda I: (lambda rb: dict(v0=(rb[0], 0), fl=rb[1]))(O.op_fromfixed(I['f'], I['x1'], I['fpcr'], fb, uns, ib, O.rmode(I['fpcr']))))(uns, ib, fb), f)
            # FMOV between general and FP registers
            if f == 'h' or (f == 's' and sf == 0) or (f == 'd' and sf == 1):
                add("fmov %s0, %s1" % (xr, r), lambda I: dict(x0=I['a'] & ((1 << BITS[I['f']]) - 1)), f)
                add("fmov %s0, %s1" % (r, xr), lambda I: dict(v0=(I['x1'] & ((1 << BITS[I['f']]) - 1), 0)), f)
        for imm8 in range(256):
            add("fmov %s0, #%s" % (r, imm_text(f, imm8)), (lambda imm8: lambda I: scalar(expand_imm(I['f'], imm8), 0))(imm8), f)
    add("fmov x0, v1.d[1]", lambda I: dict(x0=I['junk']), 'd')
    add("fmov v0.d[1], x1", lambda I: dict(v0=(V0_INIT[0], I['x1'])), 'd')
    return cases

def main():
    per = int(sys.argv[1]) if len(sys.argv) > 1 else 40
    rnd = random.Random(int(sys.argv[2]) if len(sys.argv) > 2 else 1)
    cases = build_cases()
    words = assemble([c.asm for c in cases])
    out = []
    for c, w in zip(cases, words):
        f = c.fmt
        sp = O.specials(f)
        n = 1 if c.asm.startswith("fmov") and "#" in c.asm else per
        for _ in range(n):
            pick = lambda: rnd.choice(sp) if rnd.random() < 0.3 else O.rand_val(f, rnd)
            a, b, cc = pick(), pick(), pick()
            fpcr = rnd.choice(O.fpcr_choices(f, rnd, True))
            if 'fcvt ' in c.asm and rnd.random() < 0.5: fpcr |= 1 << 26
            nzcv = rnd.randrange(16)
            x1 = rnd.choice([0, 1, (1 << 64) - 1, 1 << 63, (1 << 63) - 1, (1 << 31), (1 << 32) - 1, rnd.getrandbits(64), rnd.getrandbits(32), rnd.getrandbits(8)])
            junk = rnd.getrandbits(64)
            I = dict(f=f, a=a, b=b, c=cc, fpcr=fpcr, nzcv=nzcv, x1=x1, junk=junk)
            try:
                res = c.fn(I)
            except Exception as e:
                sys.stderr.write("oracle failure for %s: %r\n" % (c.asm, e)); raise
            # register images: operand in the low element, random junk above it
            def img(v): return v | (junk << BITS[f]) & ((1 << 64) - 1) if BITS[f] < 64 else v
            v0 = res.get('v0', V0_INIT); x0 = res.get('x0', X0_INIT)
            nz = res.get('nzcv', nzcv); fl = res.get('fl', 0)
            out.append("%08x %x %x %x %x %x %x %x -> %x %x %x %x %x" % (w, fpcr, nzcv, img(a), img(b), img(cc), x1, junk, v0[0], v0[1], x0, nz, fl))
    sys.stdout.write("\n".join(out) + "\n")

if __name__ == '__main__':
    main()
