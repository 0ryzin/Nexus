#!/usr/bin/env python3
# Independent oracle for A32 integer instructions: for each instruction form (assembled by llvm-mc),
# random and edge-case inputs, and expected outputs computed here with Python integers from the
# Arm ARM's descriptions. Output lines (consumed by tests/test_a32.cpp):
#   word r1 r2 r3 r0in flags_in -> r0 r1out flags_out
# flags: bit 31 N 30 Z 29 C 28 V 27 Q, bits 19:16 GE.
#   a32_oracle.py <count per form> <seed>
import random, subprocess, sys, tempfile, os

M32 = 0xFFFFFFFF
def s32(v): v &= M32; return v - (1 << 32) if v >> 31 else v
def s16(v): v &= 0xFFFF; return v - 0x10000 if v >> 15 else v
def s8(v): v &= 0xFF; return v - 0x100 if v >> 7 else v
def ror(v, r): r %= 32; v &= M32; return ((v >> r) | (v << (32 - r))) & M32 if r else v

def flags_unpack(f): return (f >> 31) & 1, (f >> 30) & 1, (f >> 29) & 1, (f >> 28) & 1, (f >> 27) & 1, (f >> 16) & 15
def flags_pack(n, z, c, v, q, ge): return (n << 31) | (z << 30) | (c << 29) | (v << 28) | (q << 27) | (ge << 16)

def add_c(x, y, cin):
    u = (x & M32) + (y & M32) + cin
    s = s32(x) + s32(y) + cin
    r = u & M32
    return r, (u >> 32) & 1, int(s != s32(r))

def shift_c(v, typ, amt, cin):  # Shift_C with amount already decoded (amount 0: no shift)
    v &= M32
    if amt == 0: return v, cin
    if typ == "lsl": return (v << amt) & M32 if amt < 32 else 0, (v >> (32 - amt)) & 1 if amt <= 32 else 0
    if typ == "lsr": return v >> amt if amt < 32 else 0, (v >> (amt - 1)) & 1 if amt <= 32 else 0
    if typ == "asr":
        if amt >= 32: return (M32 if v >> 31 else 0), v >> 31
        return (s32(v) >> amt) & M32, (v >> (amt - 1)) & 1
    r = ror(v, amt)
    return r, r >> 31

COND = ["eq", "ne", "hs", "lo", "mi", "pl", "vs", "vc", "hi", "ls", "ge", "lt", "gt", "le", ""]
def cond_pass(c, n, z, cc, v):
    return {"eq": z, "ne": not z, "hs": cc, "lo": not cc, "mi": n, "pl": not n, "vs": v, "vc": not v,
            "hi": cc and not z, "ls": not (cc and not z), "ge": n == v, "lt": n != v, "gt": not z and n == v,
            "le": not (not z and n == v), "": True}[c]

# ---- instruction forms: (asm template, function(r1, r2, r3, r0in, flags) -> (r0, r1out, flags)) ----
forms = []
def form(asm):
    def deco(fn): forms.append((asm, fn)); return fn
    return deco

DP = ["and", "eor", "sub", "rsb", "add", "adc", "sbc", "rsc", "orr", "bic"]
def dp(op, a, b, c_shift, fl, S):
    n, z, c, v, q, ge = flags_unpack(fl)
    logical = op in ("and", "eor", "orr", "bic", "mov", "mvn")
    if op == "and": r = a & b
    elif op == "eor": r = a ^ b
    elif op == "orr": r = a | b
    elif op == "bic": r = a & ~b & M32
    elif op == "sub": r, c2, v2 = add_c(a, ~b & M32, 1)
    elif op == "rsb": r, c2, v2 = add_c(~a & M32, b, 1)
    elif op == "add": r, c2, v2 = add_c(a, b, 0)
    elif op == "adc": r, c2, v2 = add_c(a, b, c)
    elif op == "sbc": r, c2, v2 = add_c(a, ~b & M32, c)
    elif op == "rsc": r, c2, v2 = add_c(~a & M32, b, c)
    if S:
        n, z = r >> 31, int(r == 0)
        if logical: c = c_shift
        else: c, v = c2, v2
    return r, flags_pack(n, z, c, v, q, ge)

for op in DP:
    for S in ("", "s"):
        for sh, typ, amt in [("", "lsl", 0), (", lsl #1", "lsl", 1), (", lsl #31", "lsl", 31), (", lsr #1", "lsr", 1),
                             (", lsr #32", "lsr", 32), (", asr #7", "asr", 7), (", asr #32", "asr", 32), (", ror #5", "ror", 5), (", rrx", "rrx", 1)]:
            def f(r1, r2, r3, r0, fl, op=op, S=S, typ=typ, amt=amt):
                cin = (fl >> 29) & 1
                if typ == "rrx": b, sc = ((r2 >> 1) | (cin << 31)) & M32, r2 & 1
                else: b, sc = shift_c(r2, typ, amt, cin)
                r, f2 = dp(op, r1, b, sc, fl, S == "s")
                return r, r1, f2
            forms.append(("%s%s r0, r1, r2%s" % (op, S, sh), f))
        # register-shifted register
        for typ in ("lsl", "lsr", "asr", "ror"):
            def f(r1, r2, r3, r0, fl, op=op, S=S, typ=typ):
                cin = (fl >> 29) & 1
                b, sc = shift_c(r2, typ, r3 & 0xFF, cin)
                r, f2 = dp(op, r1, b, sc, fl, S == "s")
                return r, r1, f2
            forms.append(("%s%s r0, r1, r2, %s r3" % (op, S, typ), f))
        # immediates (rotated)
        for imm in (0, 1, 0xFF, 0x3FC, 0xF000000F, 0x80000000, 0xFF000000):
            def f(r1, r2, r3, r0, fl, op=op, S=S, imm=imm):
                rot = 0
                for k in range(16):
                    if ror(imm, 32 - 2 * k) < 256: rot = k; break
                sc = (imm >> 31) if rot else (fl >> 29) & 1
                r, f2 = dp(op, r1, imm, sc, fl, S == "s")
                return r, r1, f2
            forms.append(("%s%s r0, r1, #%d" % (op, S, imm), f))
for op in ("tst", "teq", "cmp", "cmn"):
    for sh, typ, amt in [("", "lsl", 0), (", lsl #3", "lsl", 3), (", asr #32", "asr", 32)]:
        def f(r1, r2, r3, r0, fl, op=op, typ=typ, amt=amt):
            n, z, c, v, q, ge = flags_unpack(fl)
            b, sc = shift_c(r2, typ, amt, c)
            if op == "tst": r = r1 & b; c = sc
            elif op == "teq": r = r1 ^ b; c = sc
            elif op == "cmp": r, c, v = add_c(r1, ~b & M32, 1)
            else: r, c, v = add_c(r1, b, 0)
            return r0, r1, flags_pack(r >> 31, int(r == 0), c, v, q, ge)
        forms.append(("%s r1, r2%s" % (op, sh), f))
for op in ("mov", "mvn"):
    for S in ("", "s"):
        for sh, typ, amt in [("", "lsl", 0), (", lsr #4", "lsr", 4), (", ror #31", "ror", 31)]:
            def f(r1, r2, r3, r0, fl, op=op, S=S, typ=typ, amt=amt):
                n, z, c, v, q, ge = flags_unpack(fl)
                b, sc = shift_c(r2, typ, amt, c)
                r = b if op == "mov" else ~b & M32
                if S: n, z, c = r >> 31, int(r == 0), sc
                return r, r1, flags_pack(n, z, c, v, q, ge)
            forms.append(("%s%s r0, r2%s" % (op, S, sh), f))
# conditional execution: every condition on an add
for cnd in COND:
    def f(r1, r2, r3, r0, fl, cnd=cnd):
        n, z, c, v, q, ge = flags_unpack(fl)
        return ((r1 + r2) & M32 if cond_pass(cnd, n, z, c, v) else r0), r1, fl
    forms.append(("add%s r0, r1, r2" % cnd, f))

# ---- multiplies ----
def fl_nz(fl, r, bits=32):
    n, z, c, v, q, ge = flags_unpack(fl)
    return flags_pack((r >> (bits - 1)) & 1, int(r == 0), c, v, q, ge)
forms += [
    ("mul r0, r1, r2", lambda a, b, c, d, fl: ((a * b) & M32, a, fl)),
    ("muls r0, r1, r2", lambda a, b, c, d, fl: ((a * b) & M32, a, fl_nz(fl, (a * b) & M32))),
    ("mla r0, r1, r2, r3", lambda a, b, c, d, fl: ((a * b + c) & M32, a, fl)),
    ("mls r0, r1, r2, r3", lambda a, b, c, d, fl: ((c - a * b) & M32, a, fl)),
    ("umull r0, r1, r2, r3", lambda a, b, c, d, fl: ((b * c) & M32, ((b * c) >> 32) & M32, fl)),
    ("smull r0, r1, r2, r3", lambda a, b, c, d, fl: ((s32(b) * s32(c)) & M32, ((s32(b) * s32(c)) >> 32) & M32, fl)),
    ("umlal r0, r1, r2, r3", lambda a, b, c, d, fl: ((b * c + (a << 32 | d)) & M32, ((b * c + (a << 32 | d)) >> 32) & M32, fl)),
    ("smlal r0, r1, r2, r3", lambda a, b, c, d, fl: ((s32(b) * s32(c) + (a << 32 | d)) & M32, ((s32(b) * s32(c) + (a << 32 | d)) >> 32) & M32, fl)),
    ("umaal r0, r1, r2, r3", lambda a, b, c, d, fl: ((b * c + a + d) & M32, ((b * c + a + d) >> 32) & M32, fl)),
]
def smulls(a, b, c, d, fl):
    r = (s32(b) * s32(c)) & 0xFFFFFFFFFFFFFFFF
    return r & M32, r >> 32, fl_nz(fl, r, 64)
forms.append(("smulls r0, r1, r2, r3", smulls))
def q_or(fl, sat):
    return fl | (1 << 27) if sat else fl
def sat32(v): return (max(-2**31, min(2**31 - 1, v)) & M32, v > 2**31 - 1 or v < -2**31)
for x in "bt":
    for y in "bt":
        def hx(v, t): return s16(v >> 16) if t == "t" else s16(v)
        forms.append(("smul%s%s r0, r1, r2" % (x, y), lambda a, b, c, d, fl, x=x, y=y: ((hx(a, x) * hx(b, y)) & M32, a, fl)))
        def smla(a, b, c, d, fl, x=x, y=y):
            r = hx(a, x) * hx(b, y) + s32(c)
            return r & M32, a, q_or(fl, r != s32(r))
        forms.append(("smla%s%s r0, r1, r2, r3" % (x, y), smla))
        def smlal(a, b, c, d, fl, x=x, y=y):
            r = ((a << 32 | d) + hx(b, x) * hx(c, y)) & 0xFFFFFFFFFFFFFFFF
            return r & M32, r >> 32, fl
        forms.append(("smlal%s%s r0, r1, r2, r3" % (x, y), smlal))
    forms.append(("smulw%s r0, r1, r2" % x, lambda a, b, c, d, fl, x=x: (((s32(a) * hx(b, x)) >> 16) & M32, a, fl)))
    def smlaw(a, b, c, d, fl, x=x):
        r = (s32(a) * hx(b, x) + (s32(c) << 16)) >> 16
        return r & M32, a, q_or(fl, r != s32(r))
    forms.append(("smlaw%s r0, r1, r2, r3" % x, smlaw))
for name, swap, sub, acc in [("smuad", 0, 0, 0), ("smuadx", 1, 0, 0), ("smusd", 0, 1, 0), ("smusdx", 1, 1, 0),
                              ("smlad", 0, 0, 1), ("smladx", 1, 0, 1), ("smlsd", 0, 1, 1), ("smlsdx", 1, 1, 1)]:
    def f(a, b, c, d, fl, swap=swap, sub=sub, acc=acc):
        bb = ror(b, 16) if swap else b
        p1, p2 = s16(a) * s16(bb), s16(a >> 16) * s16(bb >> 16)
        r = (p1 - p2 if sub else p1 + p2) + (s32(c) if acc else 0)
        return r & M32, a, q_or(fl, r != s32(r))
    forms.append((name + (" r0, r1, r2, r3" if acc else " r0, r1, r2"), f))
for name, swap, sub in [("smlald", 0, 0), ("smlaldx", 1, 0), ("smlsld", 0, 1), ("smlsldx", 1, 1)]:
    def f(a, b, c, d, fl, swap=swap, sub=sub):
        cc = ror(c, 16) if swap else c
        p1, p2 = s16(b) * s16(cc), s16(b >> 16) * s16(cc >> 16)
        r = ((a << 32 | d) + (p1 - p2 if sub else p1 + p2)) & 0xFFFFFFFFFFFFFFFF
        return r & M32, r >> 32, fl
    forms.append((name + " r0, r1, r2, r3", f))
for name, rnd, kind in [("smmul", 0, "mul"), ("smmulr", 1, "mul"), ("smmla", 0, "mla"), ("smmlar", 1, "mla"), ("smmls", 0, "mls"), ("smmlsr", 1, "mls")]:
    def f(a, b, c, d, fl, rnd=rnd, kind=kind):
        p = s32(a) * s32(b)
        base = (s32(c) << 32) if kind != "mul" else 0
        r = (base - p if kind == "mls" else base + p) + (0x80000000 if rnd else 0)
        return (r >> 32) & M32, a, fl
    forms.append((name + (" r0, r1, r2" if kind == "mul" else " r0, r1, r2, r3"), f))
def sdiv(a, b, c, d, fl):
    if s32(b) == 0: return 0, a, fl
    q = abs(s32(a)) // abs(s32(b))
    if (s32(a) < 0) != (s32(b) < 0): q = -q
    return q & M32, a, fl
forms.append(("sdiv r0, r1, r2", sdiv))
forms.append(("udiv r0, r1, r2", lambda a, b, c, d, fl: ((a // b) if b else 0, a, fl)))

# ---- saturating ----
for name in ("qadd", "qsub", "qdadd", "qdsub"):
    def f(a, b, c, d, fl, name=name):  # qadd r0, r1(m), r2(n)
        sat = False
        nn = s32(b)
        if name.startswith("qd"):
            nn, s1 = sat32(2 * nn); nn = s32(nn); sat |= s1
        r, s2 = sat32(s32(a) + nn if "add" in name else s32(a) - nn)
        return r, a, q_or(fl, sat or s2)
    forms.append((name + " r0, r1, r2", f))
for bits in (1, 8, 16, 32):
    for sh in ("", ", lsl #3", ", asr #2"):
        def f(a, b, c, d, fl, bits=bits, sh=sh):
            v = s32(a)
            if sh == ", lsl #3": v = s32(a << 3)
            elif sh == ", asr #2": v = s32(a) >> 2
            hi, lo = 2 ** (bits - 1) - 1, -(2 ** (bits - 1))
            r = max(lo, min(hi, v))
            return r & M32, a, q_or(fl, r != v)
        forms.append(("ssat r0, #%d, r1%s" % (bits, sh), f))
    for ubits in (bits - 1,):
        def f(a, b, c, d, fl, ub=ubits, sh=sh):
            v = s32(a)
            r = max(0, min(2 ** ub - 1, v))
            return r & M32, a, q_or(fl, r != v)
        forms.append(("usat r0, #%d, r1" % ubits, f))
for bits in (1, 8, 16):
    def f(a, b, c, d, fl, bits=bits):
        sat = False; out = 0
        for i in range(2):
            v = s16(a >> (16 * i)); r = max(-(2 ** (bits - 1)), min(2 ** (bits - 1) - 1, v)); sat |= r != v
            out |= (r & 0xFFFF) << (16 * i)
        return out, a, q_or(fl, sat)
    forms.append(("ssat16 r0, #%d, r1" % bits, f))
    def f(a, b, c, d, fl, bits=bits - 1):
        sat = False; out = 0
        for i in range(2):
            v = s16(a >> (16 * i)); r = max(0, min(2 ** bits - 1, v)); sat |= r != v
            out |= (r & 0xFFFF) << (16 * i)
        return out, a, q_or(fl, sat)
    forms.append(("usat16 r0, #%d, r1" % (bits - 1), f))

# ---- parallel add/subtract ----
def par(kind, op, a, b, fl):
    n, z, c, v, q, ge = flags_unpack(fl)
    sgn = kind in ("s", "q", "sh")
    byte = op.endswith("8")
    bits, lanes = (8, 4) if byte else (16, 2)
    def lane(x, i):
        u = (x >> (i * bits)) & ((1 << bits) - 1)
        return (s8(u) if byte else s16(u)) if sgn else u
    res = []; gebits = 0
    for i in range(lanes):
        if op == "asx": add = i == 1; val = lane(a, 1) + lane(b, 0) if add else lane(a, 0) - lane(b, 1)
        elif op == "sax": add = i == 0; val = lane(a, 0) + lane(b, 1) if add else lane(a, 1) - lane(b, 0)
        else: add = op.startswith("add"); val = lane(a, i) + lane(b, i) if add else lane(a, i) - lane(b, i)
        if kind in ("s", "u"):
            g = val >= 0 if (sgn or not add) else val >= (1 << bits)
            if g: gebits |= (1 << i) if byte else (3 << (2 * i))
            res.append(val)
        elif kind in ("q", "uq"):
            lo, hi = (-(1 << (bits - 1)), (1 << (bits - 1)) - 1) if sgn else (0, (1 << bits) - 1)
            res.append(max(lo, min(hi, val)))
        else:
            res.append(val >> 1)
    out = 0
    for i, r in enumerate(res): out |= (r & ((1 << bits) - 1)) << (i * bits)
    if kind in ("s", "u"): ge = gebits
    return out, flags_pack(n, z, c, v, q, ge)
for kind in ("s", "q", "sh", "u", "uq", "uh"):
    for op in ("add16", "asx", "sax", "sub16", "add8", "sub8"):
        def f(a, b, c, d, fl, kind=kind, op=op):
            r, f2 = par(kind, op, a, b, fl)
            return r, a, f2
        forms.append(("%s%s r0, r1, r2" % (kind, op), f))
def sel(a, b, c, d, fl):
    ge = (fl >> 16) & 15
    return sum(((a if (ge >> i) & 1 else b) & (0xFF << (8 * i))) for i in range(4)), a, fl
forms.append(("sel r0, r1, r2", sel))
def usad(a, b, c, d, fl, acc=False):
    s = sum(abs(((a >> (8 * i)) & 255) - ((b >> (8 * i)) & 255)) for i in range(4))
    return (s + (c if acc else 0)) & M32, a, fl
forms.append(("usad8 r0, r1, r2", usad))
forms.append(("usada8 r0, r1, r2, r3", lambda a, b, c, d, fl: usad(a, b, c, d, fl, True)))

# ---- packing, extension, reversal, bit operations ----
for imm in (0, 1, 16, 31):
    forms.append(("pkhbt r0, r1, r2, lsl #%d" % imm, lambda a, b, c, d, fl, imm=imm: ((a & 0xFFFF) | (((b << imm) & M32) & 0xFFFF0000), a, fl)))
for imm in (1, 16, 32):
    forms.append(("pkhtb r0, r1, r2, asr #%d" % imm, lambda a, b, c, d, fl, imm=imm: ((a & 0xFFFF0000) | ((s32(b) >> min(imm, 31)) & 0xFFFF), a, fl)))
for rot in (0, 8, 16, 24):
    rs = ", ror #%d" % rot if rot else ""
    forms += [
        ("sxtb r0, r2" + rs, lambda a, b, c, d, fl, rot=rot: (s8(ror(b, rot)) & M32, a, fl)),
        ("sxth r0, r2" + rs, lambda a, b, c, d, fl, rot=rot: (s16(ror(b, rot)) & M32, a, fl)),
        ("uxtb r0, r2" + rs, lambda a, b, c, d, fl, rot=rot: (ror(b, rot) & 0xFF, a, fl)),
        ("uxth r0, r2" + rs, lambda a, b, c, d, fl, rot=rot: (ror(b, rot) & 0xFFFF, a, fl)),
        ("sxtab r0, r1, r2" + rs, lambda a, b, c, d, fl, rot=rot: ((a + s8(ror(b, rot))) & M32, a, fl)),
        ("sxtah r0, r1, r2" + rs, lambda a, b, c, d, fl, rot=rot: ((a + s16(ror(b, rot))) & M32, a, fl)),
        ("uxtab r0, r1, r2" + rs, lambda a, b, c, d, fl, rot=rot: ((a + (ror(b, rot) & 0xFF)) & M32, a, fl)),
        ("uxtah r0, r1, r2" + rs, lambda a, b, c, d, fl, rot=rot: ((a + (ror(b, rot) & 0xFFFF)) & M32, a, fl)),
        ("sxtb16 r0, r2" + rs, lambda a, b, c, d, fl, rot=rot: ((s8(ror(b, rot)) & 0xFFFF) | ((s8(ror(b, rot) >> 16) & 0xFFFF) << 16), a, fl)),
        ("uxtb16 r0, r2" + rs, lambda a, b, c, d, fl, rot=rot: (ror(b, rot) & 0x00FF00FF, a, fl)),
        ("sxtab16 r0, r1, r2" + rs, lambda a, b, c, d, fl, rot=rot: (((a + s8(ror(b, rot))) & 0xFFFF) | ((((a >> 16) + s8(ror(b, rot) >> 16)) & 0xFFFF) << 16), a, fl)),
        ("uxtab16 r0, r1, r2" + rs, lambda a, b, c, d, fl, rot=rot: (((a + (ror(b, rot) & 0xFF)) & 0xFFFF) | ((((a >> 16) + ((ror(b, rot) >> 16) & 0xFF)) & 0xFFFF) << 16), a, fl)),
    ]
def rbit(v): return int("{:032b}".format(v)[::-1], 2)
forms += [
    ("clz r0, r2", lambda a, b, c, d, fl: (32 - b.bit_length(), a, fl)),
    ("rev r0, r2", lambda a, b, c, d, fl: (int.from_bytes(b.to_bytes(4, "little"), "big"), a, fl)),
    ("rev16 r0, r2", lambda a, b, c, d, fl: (((b & 0x00FF00FF) << 8 | (b >> 8) & 0x00FF00FF) & M32, a, fl)),
    ("revsh r0, r2", lambda a, b, c, d, fl: (s16(((b & 0xFF) << 8) | ((b >> 8) & 0xFF)) & M32, a, fl)),
    ("rbit r0, r2", lambda a, b, c, d, fl: (rbit(b), a, fl)),
]
for lsb, width in ((0, 1), (0, 32), (5, 7), (31, 1), (16, 16), (3, 29)):
    forms.append(("ubfx r0, r2, #%d, #%d" % (lsb, width), lambda a, b, c, d, fl, l=lsb, wd=width: ((b >> l) & ((1 << wd) - 1), a, fl)))
    def sbfx(a, b, c, d, fl, l=lsb, wd=width):
        v = (b >> l) & ((1 << wd) - 1)
        if v >> (wd - 1): v -= 1 << wd
        return v & M32, a, fl
    forms.append(("sbfx r0, r2, #%d, #%d" % (lsb, width), sbfx))
    mask = ((1 << width) - 1) << lsb
    forms.append(("bfi r0, r2, #%d, #%d" % (lsb, width), lambda a, b, c, d, fl, l=lsb, mk=mask: ((d & ~mk) | ((b << l) & mk), a, fl)))
    forms.append(("bfc r0, #%d, #%d" % (lsb, width), lambda a, b, c, d, fl, mk=mask: (d & ~mk & M32, a, fl)))
for imm in (0, 0xFFFF, 0x1234):
    forms.append(("movw r0, #%d" % imm, lambda a, b, c, d, fl, imm=imm: (imm, a, fl)))
    forms.append(("movt r0, #%d" % imm, lambda a, b, c, d, fl, imm=imm: ((d & 0xFFFF) | (imm << 16), a, fl)))
def crc(acc, val, nbytes, poly):
    for i in range(8 * nbytes):
        bit = (acc ^ (val >> i)) & 1
        acc = (acc >> 1) ^ (poly if bit else 0)
    return acc
for name, nb, poly in [("crc32b", 1, 0xEDB88320), ("crc32h", 2, 0xEDB88320), ("crc32w", 4, 0xEDB88320),
                       ("crc32cb", 1, 0x82F63B78), ("crc32ch", 2, 0x82F63B78), ("crc32cw", 4, 0x82F63B78)]:
    forms.append((name + " r0, r1, r2", lambda a, b, c, d, fl, nb=nb, poly=poly: (crc(a, b & ((1 << (8 * nb)) - 1), nb, poly), a, fl)))
# flags: MRS / MSR
forms.append(("mrs r0, apsr", lambda a, b, c, d, fl: ((fl & 0xF80F0000) | 0x10, a, fl)))
forms.append(("msr apsr_nzcvq, r1", lambda a, b, c, d, fl: (d, a, (fl & 0x000F0000) | (a & 0xF8000000))))
forms.append(("msr apsr_g, r1", lambda a, b, c, d, fl: (d, a, (fl & 0xF8000000) | (a & 0x000F0000))))
forms.append(("msr apsr_nzcvqg, r1", lambda a, b, c, d, fl: (d, a, a & 0xF80F0000)))

def assemble(lines):
    with tempfile.TemporaryDirectory() as d:
        s, o, b = os.path.join(d, "a.s"), os.path.join(d, "a.o"), os.path.join(d, "a.bin")
        open(s, "w").write(".syntax unified\n.arm\n" + "\n".join(lines) + "\n")
        subprocess.run(["llvm-mc", "-triple=armv8a-none-eabi", "-mattr=+crc", "-filetype=obj", s, "-o", o], check=True)
        subprocess.run(["llvm-objcopy", "-O", "binary", "--only-section=.text", o, b], check=True)
        data = open(b, "rb").read()
    return [int.from_bytes(data[4 * i:4 * i + 4], "little") for i in range(len(lines))]

def values(rnd):
    edge = [0, 1, 2, 0x7FFFFFFF, 0x80000000, 0x80000001, 0xFFFFFFFF, 0xFFFFFFFE, 0x7FFF, 0x8000, 0xFFFF, 0x10000,
            0x7F, 0x80, 0xFF, 0x00FF00FF, 0x80008000, 0x7FFF7FFF, 0x01010101, 0x80808080, 31, 32, 33, 255, 256]
    return rnd.choice(edge) if rnd.random() < 0.35 else rnd.getrandbits(32)

def main():
    count, seed = int(sys.argv[1]), int(sys.argv[2])
    rnd = random.Random(seed)
    words = assemble([a for a, _ in forms])
    pairs = [(0x80000000, 0xFFFFFFFF), (0xFFFFFFFF, 0x80000000), (0, 0), (0x7FFFFFFF, 0x7FFFFFFF), (0x80000000, 0x80000000),
             (0xFFFFFFFF, 0xFFFFFFFF), (0x7FFFFFFF, 1), (0x80008000, 0x80008000), (0x7FFF7FFF, 0x7FFF7FFF), (0x80808080, 0x7F7F7F7F)]
    for (asm, fn), w in zip(forms, words):
        for i in range(count + len(pairs)):
            r1, r2, r3, r0 = values(rnd), values(rnd), values(rnd), values(rnd)
            if i < len(pairs):  # crossed edge values in the two main source registers, always present
                r1, r2 = pairs[i]
                if "r2, r3" in asm: r2, r3 = pairs[i]
            fl = (rnd.getrandbits(5) << 27) | (rnd.getrandbits(4) << 16)
            out = fn(r1, r2, r3, r0, fl)
            print("%08x %08x %08x %08x %08x %08x -> %08x %08x %08x  %s" % (w, r1, r2, r3, r0, fl, out[0] & M32, out[1] & M32, out[2], asm))
if __name__ == "__main__":
    main()
