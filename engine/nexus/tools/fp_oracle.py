#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Independent oracle for the NEXUS floating-point core (cpu/softfloat.cpp).
#
# Written separately from the C++ code: every value is an exact rational number (fractions.Fraction)
# and every rule follows the Arm Architecture Reference Manual's floating-point pseudocode as text
# (FPRound, FPUnpack, FPProcessNaNs, FPAdd, FPMulAdd, FPMax, FPCompare, FPToFixed, FPRoundInt,
# FPConvert ...), using no bit tricks and no host floating point. Output is a vector file the C++
# test (tests/test_fp.cpp) replays:
#   op fmt fpcr a b c extra -> result flags
# (all numbers hex except `extra`, a comma list of small decimals; `fmt` is h, s or d.)
import random, sys
from fractions import Fraction as Fr

FMT = {'h': (5, 10), 's': (8, 23), 'd': (11, 52)}
IOC, DZC, OFC, UFC, IXC, IDC = 1, 2, 4, 8, 16, 128

def info(f):
    E, F = FMT[f]
    bias = 2 ** (E - 1) - 1
    return E, F, bias, 1 - bias

def fz_on(f, fpcr): return bool(fpcr & ((1 << 19) if f == 'h' else (1 << 24)))
def dn_on(fpcr): return bool(fpcr & (1 << 25))
def ahp_on(fpcr): return bool(fpcr & (1 << 26))
def rmode(fpcr): return (fpcr >> 22) & 3          # 0 RN, 1 RP, 2 RM, 3 RZ

def pack(f, sign, exp, frac):
    E, F, _, _ = info(f)
    return (sign << (E + F)) | (exp << F) | frac

def default_nan(f):
    E, F, _, _ = info(f)
    return pack(f, 0, 2 ** E - 1, 1 << (F - 1))
def infinity(f, s):
    E, F, _, _ = info(f); return pack(f, s, 2 ** E - 1, 0)
def zero(f, s): return pack(f, s, 0, 0)
def max_normal(f, s):
    E, F, _, _ = info(f); return pack(f, s, 2 ** E - 2, 2 ** F - 1)

# ---- FPUnpack: returns (type, sign, value) and the flags it raised ----
def unpack(f, bits, fpcr, conv=False):
    E, F, bias, emin = info(f)
    sign = (bits >> (E + F)) & 1
    exp = (bits >> F) & (2 ** E - 1)
    frac = bits & (2 ** F - 1)
    flags = 0
    ahp = conv and f == 'h' and ahp_on(fpcr)
    if exp == 2 ** E - 1 and not ahp:
        if frac == 0: return ('inf', sign, Fr(0)), 0
        return (('qnan' if (frac >> (F - 1)) & 1 else 'snan'), sign, Fr(0)), 0
    if exp == 0:
        if frac == 0: return ('zero', sign, Fr(0)), 0
        if fz_on(f, fpcr) and not (conv and f == 'h'): return ('zero', sign, Fr(0)), 0 if f == 'h' else IDC # (half precision: no flag)
        return ('fin', sign, Fr(frac) * Fr(2) ** (emin - F)), 0
    return ('fin', sign, (1 + Fr(frac, 2 ** F)) * Fr(2) ** (exp - bias)), 0

def floor_log2(v):  # v > 0
    e = v.numerator.bit_length() - v.denominator.bit_length()
    while Fr(2) ** e > v: e -= 1
    while Fr(2) ** (e + 1) <= v: e += 1
    return e

# ---- FPRound: v > 0 is the magnitude; rounding 0 RN 1 RP 2 RM 3 RZ 4 odd ----
def fp_round(f, sign, v, rnd, fpcr, ahp=False):
    E, F, bias, emin = info(f)
    flags = 0
    exp = floor_log2(v)
    if fz_on(f, fpcr) and exp < emin:
        return zero(f, sign), UFC
    biased = max(exp - emin + 1, 0)
    if biased == 0: exp = emin
    scaled = v / Fr(2) ** (exp - F)
    int_mant = scaled.numerator // scaled.denominator
    error = scaled - int_mant
    if biased == 0 and error != 0: flags |= UFC
    if rnd == 0:
        up = error > Fr(1, 2) or (error == Fr(1, 2) and int_mant % 2 == 1); to_inf = True
    elif rnd == 1: up = error != 0 and sign == 0; to_inf = sign == 0
    elif rnd == 2: up = error != 0 and sign == 1; to_inf = sign == 1
    elif rnd == 3: up = False; to_inf = False
    else:
        up = False; to_inf = False
        if error != 0: int_mant |= 1
    if up:
        int_mant += 1
        if int_mant == 2 ** F: biased = 1
        if int_mant == 2 ** (F + 1):
            biased += 1; int_mant //= 2
    inexact = error != 0
    if f == 'h' and ahp:
        if biased >= 2 ** E:
            res = pack(f, sign, 2 ** E - 1, 2 ** F - 1); flags |= IOC; inexact = False
        else:
            res = pack(f, sign, biased, int_mant % 2 ** F)
    else:
        if biased >= 2 ** E - 1:
            res = infinity(f, sign) if to_inf else max_normal(f, sign)
            flags |= OFC; inexact = True
        else:
            res = pack(f, sign, biased, int_mant % 2 ** F)
    if inexact: flags |= IXC
    return res, flags

def process_nan(f, typ, bits, fpcr):
    E, F, _, _ = info(f)
    fl = IOC if typ == 'snan' else 0
    if dn_on(fpcr): return default_nan(f), fl
    return bits | (1 << (F - 1)), fl

def process_nans(f, ops, fpcr):
    """ops: list of (unpacked type, raw bits). Signalling NaNs first, in order, then quiet NaNs."""
    for want in ('snan', 'qnan'):
        for t, b in ops:
            if t[0] == want: return process_nan(f, t[0], b, fpcr)
    return None

def rv(x): return x  # readability

def op_add(f, a, b, fpcr, sub=False):
    ta, fa = unpack(f, a, fpcr); tb, fb = unpack(f, b, fpcr); fl = fa | fb
    n = process_nans(f, [(ta, a), (tb, b)], fpcr)
    if n: return n[0], fl | n[1]
    sa, sb = ta[1], tb[1] ^ (1 if sub else 0)
    inf1, inf2, z1, z2 = ta[0] == 'inf', tb[0] == 'inf', ta[0] == 'zero', tb[0] == 'zero'
    if inf1 and inf2 and sa != sb: return default_nan(f), fl | IOC
    if (inf1 and sa == 0) or (inf2 and sb == 0): return infinity(f, 0), fl
    if (inf1 and sa == 1) or (inf2 and sb == 1): return infinity(f, 1), fl
    if z1 and z2 and sa == sb: return zero(f, sa), fl
    va = (-1 if sa else 1) * ta[2]; vb = (-1 if sb else 1) * tb[2]
    r = va + vb
    if r == 0: return zero(f, 1 if rmode(fpcr) == 2 else 0), fl
    res, rf = fp_round(f, 1 if r < 0 else 0, abs(r), rmode(fpcr), fpcr)
    return res, fl | rf

def op_mul(f, a, b, fpcr):
    ta, fa = unpack(f, a, fpcr); tb, fb = unpack(f, b, fpcr); fl = fa | fb
    n = process_nans(f, [(ta, a), (tb, b)], fpcr)
    if n: return n[0], fl | n[1]
    s = ta[1] ^ tb[1]
    inf1, inf2, z1, z2 = ta[0] == 'inf', tb[0] == 'inf', ta[0] == 'zero', tb[0] == 'zero'
    if (inf1 and z2) or (z1 and inf2): return default_nan(f), fl | IOC
    if inf1 or inf2: return infinity(f, s), fl
    if z1 or z2: return zero(f, s), fl
    res, rf = fp_round(f, s, ta[2] * tb[2], rmode(fpcr), fpcr)
    return res, fl | rf

def op_div(f, a, b, fpcr):
    ta, fa = unpack(f, a, fpcr); tb, fb = unpack(f, b, fpcr); fl = fa | fb
    n = process_nans(f, [(ta, a), (tb, b)], fpcr)
    if n: return n[0], fl | n[1]
    s = ta[1] ^ tb[1]
    inf1, inf2, z1, z2 = ta[0] == 'inf', tb[0] == 'inf', ta[0] == 'zero', tb[0] == 'zero'
    if (inf1 and inf2) or (z1 and z2): return default_nan(f), fl | IOC
    if inf1 or z2:
        if not inf1: fl |= DZC
        return infinity(f, s), fl
    if z1 or inf2: return zero(f, s), fl
    res, rf = fp_round(f, s, ta[2] / tb[2], rmode(fpcr), fpcr)
    return res, fl | rf

def op_fma(f, c, a, b, fpcr):  # c + a*b
    tc, fc = unpack(f, c, fpcr); ta, fa = unpack(f, a, fpcr); tb, fb = unpack(f, b, fpcr)
    fl = fc | fa | fb
    inf1, inf2, z1, z2 = ta[0] == 'inf', tb[0] == 'inf', ta[0] == 'zero', tb[0] == 'zero'
    if tc[0] == 'qnan' and ((inf1 and z2) or (z1 and inf2)): return default_nan(f), fl | IOC
    n = process_nans(f, [(tc, c), (ta, a), (tb, b)], fpcr)
    if n: return n[0], fl | n[1]
    sc = tc[1]; sp = ta[1] ^ tb[1]
    infc, zc = tc[0] == 'inf', tc[0] == 'zero'
    infp, zp = inf1 or inf2, z1 or z2
    if (inf1 and z2) or (z1 and inf2) or (infc and infp and sc != sp): return default_nan(f), fl | IOC
    if (infc and sc == 0) or (infp and sp == 0): return infinity(f, 0), fl
    if (infc and sc == 1) or (infp and sp == 1): return infinity(f, 1), fl
    if zc and zp and sc == sp: return zero(f, sc), fl
    vc = (-1 if sc else 1) * tc[2]
    vp = (-1 if sp else 1) * ta[2] * tb[2]
    r = vc + vp
    if r == 0: return zero(f, 1 if rmode(fpcr) == 2 else 0), fl
    res, rf = fp_round(f, 1 if r < 0 else 0, abs(r), rmode(fpcr), fpcr)
    return res, fl | rf

def isqrt_frac(v):
    """(floor(sqrt(v) * 2^k) as int, exact?, k) with enough bits for correct rounding."""
    from math import isqrt
    k = max(1, (131 - floor_log2(v) + 1) // 2)   # sqrt(v)*2^k then has at least 65 significant bits
    scaled = v * Fr(4) ** k
    n = scaled.numerator // scaled.denominator
    r = isqrt(n)
    exact = (r * r == scaled) # exact only when scaled is a perfect square integer
    return r, exact, k

def op_sqrt(f, a, fpcr):
    ta, fa = unpack(f, a, fpcr)
    if ta[0] in ('qnan', 'snan'):
        r, fl = process_nan(f, ta[0], a, fpcr); return r, fl | fa
    if ta[0] == 'zero': return zero(f, ta[1]), fa
    if ta[0] == 'inf' and ta[1] == 0: return infinity(f, 0), fa
    if ta[1] == 1: return default_nan(f), fa | IOC
    v = ta[2]
    r, exact, k = isqrt_frac(v)
    # sqrt(v) lies in [r, r+1) / 2^k; represent it by r + 1/2 when inexact (strictly between), which
    # rounds identically to the true value because every rounding boundary lies on the 2^-k grid
    val = Fr(r, 2 ** k) if exact else Fr(2 * r + 1, 2 ** (k + 1))
    res, rf = fp_round(f, 0, val, rmode(fpcr), fpcr)
    return res, fa | rf

def cmp_vals(ta, tb):
    def sv(t):
        if t[0] == 'inf': return (-1 if t[1] else 1) * Fr(10) ** 10000
        if t[0] == 'zero': return Fr(0)
        return (-1 if t[1] else 1) * t[2]
    x, y = sv(ta), sv(tb)
    return (x > y) - (x < y)

def op_maxmin(f, a, b, fpcr, is_max, num):
    ta, fa = unpack(f, a, fpcr); tb, fb = unpack(f, b, fpcr)
    if num:
        if ta[0] == 'qnan' and tb[0] != 'qnan': a = infinity(f, 1 if is_max else 0)
        elif tb[0] == 'qnan' and ta[0] != 'qnan': b = infinity(f, 1 if is_max else 0)
        ta, fa = unpack(f, a, fpcr); tb, fb = unpack(f, b, fpcr)
    fl = fa | fb
    n = process_nans(f, [(ta, a), (tb, b)], fpcr)
    if n: return n[0], fl | n[1]
    c = cmp_vals(ta, tb)
    sel = (ta if c > 0 else tb) if is_max else (ta if c < 0 else tb)
    if sel[0] == 'inf': return infinity(f, sel[1]), fl
    if sel[0] == 'zero':
        s = (ta[1] & tb[1]) if is_max else (ta[1] | tb[1])
        return zero(f, s), fl
    res, rf = fp_round(f, sel[1], sel[2], rmode(fpcr), fpcr)
    return res, fl | rf

def op_compare(f, a, b, fpcr, signalling):
    ta, fa = unpack(f, a, fpcr); tb, fb = unpack(f, b, fpcr); fl = fa | fb
    if ta[0] in ('qnan', 'snan') or tb[0] in ('qnan', 'snan'):
        if ta[0] == 'snan' or tb[0] == 'snan' or signalling: fl |= IOC
        return 0b0011, fl
    c = cmp_vals(ta, tb)
    return (0b0110 if c == 0 else 0b1000 if c < 0 else 0b0010), fl

def int_round(v, rnd, sign):
    """round non-negative |v| to an integer (magnitude) with rounding applied to the signed value"""
    q = v.numerator // v.denominator
    err = v - q
    if err == 0: return q, False
    if rnd == 0: up = err > Fr(1, 2) or (err == Fr(1, 2) and q % 2 == 1)
    elif rnd == 1: up = sign == 0
    elif rnd == 2: up = sign == 1
    elif rnd == 3: up = False
    else: up = err >= Fr(1, 2)   # 4 = ties away
    return q + (1 if up else 0), True

def op_roundint(f, a, fpcr, rnd, exact):
    ta, fa = unpack(f, a, fpcr)
    if ta[0] in ('qnan', 'snan'):
        r, fl = process_nan(f, ta[0], a, fpcr); return r, fl | fa
    if ta[0] == 'inf': return infinity(f, ta[1]), fa
    if ta[0] == 'zero': return zero(f, ta[1]), fa
    q, inexact = int_round(ta[2], rnd, ta[1])
    fl = fa
    if q == 0: res = zero(f, ta[1])
    else:
        res, rf = fp_round(f, ta[1], Fr(q), 3, fpcr & ~((1 << 24) | (1 << 19)))
    if inexact and exact: fl |= IXC
    return res, fl

def op_convert(f, g, a, fpcr):  # f -> g
    fpcr &= ~(1 << 19) # conversions do not flush half precision (FPUnpackCV, FPRoundCV)
    ta, fa = unpack(f, a, fpcr, conv=True)
    E, F, _, _ = info(f); E2, F2, _, _ = info(g)
    to_ahp = g == 'h' and ahp_on(fpcr)
    if ta[0] in ('qnan', 'snan'):
        fl = fa | (IOC if ta[0] == 'snan' else 0)
        if to_ahp: return zero(g, ta[1]), fl | IOC  # FPConvert: FPZero(sign)
        if dn_on(fpcr): return default_nan(g), fl
        frac = (a & (2 ** F - 1)) | (1 << (F - 1))
        frac = frac << (F2 - F) if F2 >= F else frac >> (F - F2)
        return pack(g, ta[1], 2 ** E2 - 1, frac), fl
    if ta[0] == 'inf':
        if to_ahp: return pack(g, ta[1], 31, 2 ** 10 - 1), fa | IOC
        return infinity(g, ta[1]), fa
    if ta[0] == 'zero': return zero(g, ta[1]), fa
    res, rf = fp_round(g, ta[1], ta[2], rmode(fpcr), fpcr, ahp=to_ahp)
    return res, fa | rf

def op_tofixed(f, a, fpcr, fbits, unsigned, intbits, rnd):
    ta, fa = unpack(f, a, fpcr)
    mask = 2 ** intbits - 1
    def sat(neg):
        if unsigned: return (0 if neg else mask), fa | IOC
        return ((-(2 ** (intbits - 1))) & mask if neg else 2 ** (intbits - 1) - 1), fa | IOC
    if ta[0] in ('qnan', 'snan'): return 0, fa | IOC
    if ta[0] == 'inf': return sat(ta[1])
    if ta[0] == 'zero': return 0, fa
    q, inexact = int_round(ta[2] * Fr(2) ** fbits, rnd, ta[1])
    r = -q if ta[1] else q
    lo, hi = (0, 2 ** intbits - 1) if unsigned else (-(2 ** (intbits - 1)), 2 ** (intbits - 1) - 1)
    if r < lo or r > hi: return sat(ta[1])
    return r & mask, fa | (IXC if inexact else 0)

def op_fromfixed(f, raw, fpcr, fbits, unsigned, intbits, rnd):
    raw &= 2 ** intbits - 1
    val = raw if unsigned or raw < 2 ** (intbits - 1) else raw - 2 ** intbits
    if val == 0: return zero(f, 0), 0
    return fp_round(f, 1 if val < 0 else 0, Fr(abs(val), 2 ** fbits), rnd, fpcr)

# ---------------------------------------------------------------- vector generation
def specials(f):
    E, F, bias, emin = info(f)
    top = 2 ** E - 1
    out = []
    for s in (0, 1):
        out += [pack(f, s, 0, 0), pack(f, s, 0, 1), pack(f, s, 0, 2 ** F - 1), pack(f, s, 0, 2 ** (F - 1)),
                pack(f, s, 1, 0), pack(f, s, 1, 1), pack(f, s, bias, 0), pack(f, s, bias, 1), pack(f, s, bias - 1, 2 ** F - 1),
                pack(f, s, bias + 1, 0), pack(f, s, top - 1, 0), pack(f, s, top - 1, 2 ** F - 1), pack(f, s, top - 1, 2 ** (F - 1)),
                pack(f, s, top, 0), pack(f, s, top, 1), pack(f, s, top, 2 ** (F - 1)), pack(f, s, top, 2 ** (F - 1) | 5),
                pack(f, s, top, 2 ** F - 1), pack(f, s, bias + F, 0), pack(f, s, bias + F - 1, 1), pack(f, s, bias + F + 1, 3),
                pack(f, s, bias - 2, 0), pack(f, s, bias - 1, 0)]
    return out

def rand_val(f, rnd):
    E, F, bias, emin = info(f)
    s = rnd.getrandbits(1)
    k = rnd.randrange(10)
    if k == 0: return pack(f, s, 0, rnd.getrandbits(F))                       # subnormal
    if k == 1: return pack(f, s, rnd.randrange(1, 4), rnd.getrandbits(F))      # just above subnormal
    if k == 2: return pack(f, s, 2 ** E - 2 - rnd.randrange(3), rnd.getrandbits(F))  # near overflow
    if k == 3: return pack(f, s, bias + rnd.randrange(-3, 4), rnd.getrandbits(F))     # near 1
    if k == 4: return pack(f, s, bias + rnd.randrange(-F - 3, F + 3), rnd.getrandbits(F)) # integer-valued range
    if k == 5: return pack(f, s, rnd.randrange(0, 2 ** E), rnd.choice([0, 1, 2 ** F - 1, 2 ** (F - 1)]))
    if k == 6: return pack(f, s, 2 ** E - 1, rnd.getrandbits(F))               # inf / NaN
    return pack(f, s, rnd.randrange(0, 2 ** E - 1), rnd.getrandbits(F))

def fpcr_choices(f, rnd, full):
    out = []
    for rm in range(4):
        out.append(rm << 22)
    if full:
        for fz in (0, 1):
            for dn in (0, 1):
                for rm in range(4):
                    out.append((rm << 22) | (fz << 24) | (fz << 19) | (dn << 25))
    return out

def main():
    count = int(sys.argv[1]) if len(sys.argv) > 1 else 20000
    seed = int(sys.argv[2]) if len(sys.argv) > 2 else 1
    rnd = random.Random(seed)
    lines = []
    def emit(op, f, fpcr, a, b, c, extra, res, fl):
        lines.append("%s %s %x %x %x %x %s -> %x %x" % (op, f, fpcr, a, b, c, extra or "-", res, fl))
    for f in 'hsd':
        sp = specials(f)
        for _ in range(count):
            a = rnd.choice(sp) if rnd.random() < 0.3 else rand_val(f, rnd)
            b = rnd.choice(sp) if rnd.random() < 0.3 else rand_val(f, rnd)
            c = rnd.choice(sp) if rnd.random() < 0.3 else rand_val(f, rnd)
            fpcr = rnd.choice(fpcr_choices(f, rnd, True))
            r, fl = op_add(f, a, b, fpcr); emit('add', f, fpcr, a, b, 0, None, r, fl)
            r, fl = op_add(f, a, b, fpcr, True); emit('sub', f, fpcr, a, b, 0, None, r, fl)
            r, fl = op_mul(f, a, b, fpcr); emit('mul', f, fpcr, a, b, 0, None, r, fl)
            r, fl = op_div(f, a, b, fpcr); emit('div', f, fpcr, a, b, 0, None, r, fl)
            r, fl = op_fma(f, c, a, b, fpcr); emit('fma', f, fpcr, a, b, c, None, r, fl)
            r, fl = op_sqrt(f, a, fpcr); emit('sqrt', f, fpcr, a, 0, 0, None, r, fl)
            for name, mx, nm in (('max', True, False), ('min', False, False), ('maxnm', True, True), ('minnm', False, True)):
                r, fl = op_maxmin(f, a, b, fpcr, mx, nm); emit(name, f, fpcr, a, b, 0, None, r, fl)
            r, fl = op_compare(f, a, b, fpcr, False); emit('cmp', f, fpcr, a, b, 0, None, r, fl)
            r, fl = op_compare(f, a, b, fpcr, True); emit('cmpe', f, fpcr, a, b, 0, None, r, fl)
            for rm in range(5):
                r, fl = op_roundint(f, a, fpcr, rm, False); emit('rint', f, fpcr, a, 0, 0, str(rm), r, fl)
            rm = rmode(fpcr)
            r, fl = op_roundint(f, a, fpcr, rm, True); emit('rintx', f, fpcr, a, 0, 0, str(rm), r, fl)
            for g in 'hsd':
                if g != f:
                    fp2 = fpcr | (rnd.choice([0, 1 << 26]) if 'h' in (f, g) else 0)
                    r, fl = op_convert(f, g, a, fp2); emit('cvt', f, fp2, a, 0, 0, g, r, fl)
            for intbits in (32, 64):
                for uns in (0, 1):
                    fb = rnd.choice([0, 0, 1, 3, 8, intbits - 1, intbits])
                    rm = rnd.randrange(5)
                    r, fl = op_tofixed(f, a, fpcr, fb, uns, intbits, rm)
                    emit('tofix', f, fpcr, a, 0, 0, "%d,%d,%d,%d" % (fb, uns, intbits, rm), r, fl)
                    raw = rnd.choice([0, 1, 2 ** intbits - 1, 2 ** (intbits - 1), 2 ** (intbits - 1) - 1, rnd.getrandbits(intbits),
                                      rnd.getrandbits(intbits) >> rnd.randrange(intbits)])
                    r, fl = op_fromfixed(f, raw, fpcr, fb, uns, intbits, rm if rm < 4 else 0)
                    emit('fromfix', f, fpcr, raw, 0, 0, "%d,%d,%d,%d" % (fb, uns, intbits, rm if rm < 4 else 0), r, fl)
    sys.stdout.write("\n".join(lines) + "\n")

if __name__ == '__main__':
    main()
