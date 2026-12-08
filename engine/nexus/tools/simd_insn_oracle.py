#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Instruction-level vectors for Advanced SIMD: instruction words are produced field by field, then
# LLVM's disassembler (an independent decoder) says which are valid and what they are (mnemonic,
# arrangement, immediates). Expected results come from the semantics written out here with Python
# integers and the exact-rational FP oracle in fp_oracle.py; nothing is taken from the C++ decoder.
# Line format (hex): word fpcr x1 nlo nhi mlo mhi dlo dhi -> v0lo v0hi x0 fpsr
#   Rd = V0 (initial value d), Rn = V1 (n), Rm = V2 (m), X1 = general-register source.
import random, re, subprocess, sys, os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fp_oracle as O

QC = 1 << 27
X0_INIT = 0x1122334455667788
ARR = {'8b': (8, 8), '16b': (16, 8), '4h': (4, 16), '8h': (8, 16), '2s': (2, 32), '4s': (4, 32), '2d': (2, 64), '1d': (1, 64)}

def lanes_of(v, n, bits):  # v: 128-bit int
    return [(v >> (i * bits)) & ((1 << bits) - 1) for i in range(n)]
def join(ls, bits):
    v = 0
    for i, x in enumerate(ls): v |= (x & ((1 << bits) - 1)) << (i * bits)
    return v
def sgn(x, bits): return x - (1 << bits) if x >> (bits - 1) else x
def sat(v, bits, signed):
    lo, hi = (-(1 << (bits - 1)), (1 << (bits - 1)) - 1) if signed else (0, (1 << bits) - 1)
    if v > hi: return hi, True
    if v < lo: return lo, True
    return v, False

def int_op(mn, a, b, d, bits):
    """returns (result lane (any int, caller masks), saturated)"""
    base = mn
    uns = mn.startswith('u') and mn not in ('uzp1', 'uzp2', 'umov')
    sg = mn.startswith('s') and mn not in ('sub', 'smov')
    A, B = (sgn(a, bits), sgn(b, bits)) if not uns else (a, b)
    m = mn[1:] if (uns or mn.startswith('s')) else mn
    if mn in ('add',): return a + b, False
    if mn == 'sub': return a - b, False
    if mn == 'mul': return a * b, False
    if mn == 'mla': return d + a * b, False
    if mn == 'mls': return d - a * b, False
    if mn == 'pmul':
        r = 0
        for k in range(8):
            if (b >> k) & 1: r ^= a << k
        return r, False
    if mn == 'cmeq': return (-1 if a == b else 0), False
    if mn == 'cmtst': return (-1 if a & b else 0), False
    if mn in ('cmgt', 'cmhi'): return (-1 if (sgn(a, bits) > sgn(b, bits) if mn == 'cmgt' else a > b) else 0), False
    if mn in ('cmge', 'cmhs'): return (-1 if (sgn(a, bits) >= sgn(b, bits) if mn == 'cmge' else a >= b) else 0), False
    if m == 'hadd': return (A + B) >> 1, False
    if m == 'rhadd': return (A + B + 1) >> 1, False
    if m == 'hsub': return (A - B) >> 1, False
    if m == 'qadd': return sat(A + B, bits, not uns)
    if m == 'qsub': return sat(A - B, bits, not uns)
    if m == 'max': return max(A, B), False
    if m == 'min': return min(A, B), False
    if m == 'abd': return abs(A - B), False
    if m == 'aba': return d + abs(A - B), False
    if m in ('shl', 'qshl', 'rshl', 'qrshl'):
        s = sgn(b & 255, 8)
        rnd = m in ('rshl', 'qrshl')
        if s >= 0: r = A << s
        else:
            r = A + ((1 << (-s - 1)) if rnd else 0)
            r >>= -s
        if m.startswith('q'): return sat(r, bits, not uns)
        return r, False
    if mn in ('sqdmulh', 'sqrdmulh'):
        p = 2 * sgn(a, bits) * sgn(b, bits) + ((1 << (bits - 1)) if mn == 'sqrdmulh' else 0)
        return sat(p >> bits, bits, True)
    raise KeyError(mn)

def parse_vec(t):  # "v0.4s" -> n, bits
    m = re.match(r"v(\d+)\.(\d+[bhsd])", t)
    return ARR[m.group(2)]

def fmt_of(arr): return 's' if arr.endswith('s') else 'd'

def fp_lane(mn, f, a, b, d, fpcr):
    if mn == 'fadd': return O.op_add(f, a, b, fpcr)
    if mn == 'fsub': return O.op_add(f, a, b, fpcr, sub=True)
    if mn == 'fmul': return O.op_mul(f, a, b, fpcr)
    if mn == 'fdiv': return O.op_div(f, a, b, fpcr)
    if mn == 'fmla': return O.op_fma(f, d, a, b, fpcr)
    if mn == 'fmls': return O.op_fma(f, d, a ^ (1 << (O.info(f)[0] + O.info(f)[1])), b, fpcr)
    if mn == 'fabd':
        r, fl = O.op_add(f, a, b, fpcr, sub=True)
        return r & ~(1 << (O.info(f)[0] + O.info(f)[1])), fl
    if mn in ('fmax', 'fmaxp'): return O.op_maxmin(f, a, b, fpcr, True, False)
    if mn in ('fmin', 'fminp'): return O.op_maxmin(f, a, b, fpcr, False, False)
    if mn in ('fmaxnm', 'fmaxnmp'): return O.op_maxmin(f, a, b, fpcr, True, True)
    if mn in ('fminnm', 'fminnmp'): return O.op_maxmin(f, a, b, fpcr, False, True)
    if mn == 'faddp': return O.op_add(f, a, b, fpcr)
    full = (1 << (1 + O.info(f)[0] + O.info(f)[1])) - 1
    if mn in ('fcmeq', 'fcmge', 'fcmgt'):
        c, fl = O.op_compare(f, a, b, fpcr, mn != 'fcmeq')
        return (full if (c == 6 if mn == 'fcmeq' else c in (6, 2) if mn == 'fcmge' else c == 2) else 0), fl
    if mn in ('facge', 'facgt'):
        sb = 1 << (O.info(f)[0] + O.info(f)[1])
        c, fl = O.op_compare(f, a & ~sb, b & ~sb, fpcr, True)
        return (full if (c in (6, 2) if mn == 'facge' else c == 2) else 0), fl
    raise KeyError(mn)

PAIRWISE = {'addp', 'smaxp', 'umaxp', 'sminp', 'uminp', 'faddp', 'fmaxp', 'fminp', 'fmaxnmp', 'fminnmp'}
IMPLEMENTED_FP = {'fadd', 'fsub', 'fmul', 'fdiv', 'fmla', 'fmls', 'fabd', 'fmax', 'fmin', 'fmaxnm', 'fminnm', 'faddp', 'fmaxp', 'fminp', 'fmaxnmp', 'fminnmp', 'fcmeq', 'fcmge', 'fcmgt', 'facge', 'facgt'}

def expect(word, text, fpcr, x1, n, m, d):
    """-> (v0, x0, fpsr) or None if this text is not covered"""
    text = text.replace('\t', ' ').strip()
    mn, _, rest = text.partition(' ')
    ops = [o.strip() for o in re.split(r",\s*(?![^\[]*\])", rest)]
    q = (word >> 30) & 1
    v0, x0, fpsr = None, X0_INIT, 0
    r2 = None
    if re.match(r"v\d+\.", ops[0]) and len(ops) >= 2 and re.match(r"v\d+\.\d+[bhsd]$", ops[1]) and mn not in ('mov', 'dup', 'orr', 'bic', 'movi', 'mvni', 'fmov') and (len(ops) == 2 or ops[2].startswith('#0') or mn.startswith('shll')):
        if mn.startswith('shll'): ops = ops[:2]
        t = two_reg(mn, ops, word, fpcr, n, d)
        if t is None: return None
        v, fl = t
        return v, x0, fl
    if len(ops) == 2 and re.match(r"[bhsd]0$", ops[0]) and re.match(r"v\d+\.\d+[bhsd]$", ops[1]) and mn.endswith('v'):
        t = across(mn, ops, word, fpcr, n)
        if t is None: return None
        return t[0], x0, t[1]
    # ---- three-register, same arrangement
    if len(ops) == 3 and all(re.match(r"v\d+\.\d+[bhsd]$", o) for o in ops) and mn not in ('zip1', 'zip2', 'uzp1', 'uzp2', 'trn1', 'trn2'):
        cnt, bits = parse_vec(ops[0])
        logical = {'and', 'bic', 'orr', 'orn', 'eor'}
        if mn in logical or mn in ('bsl', 'bit', 'bif'):
            mask = (1 << (64 * (1 + q))) - 1
            r = {'and': n & m, 'bic': n & ~m, 'orr': n | m, 'orn': n | ~m, 'eor': n ^ m,
                 'bsl': (n & d) | (m & ~d), 'bit': (n & m) | (d & ~m), 'bif': (n & ~m) | (d & m)}[mn]
            return r & mask, x0, 0
        if mn in IMPLEMENTED_FP or mn in ('fmulx', 'frecps', 'frsqrts'):
            if mn in ('fmulx', 'frecps', 'frsqrts'): return None
            f = fmt_of(ops[0].split('.')[1])
            nl, ml, dl = lanes_of(n, cnt, bits), lanes_of(m, cnt, bits), lanes_of(d, cnt, bits)
            fl_all = 0
            res = []
            if mn in PAIRWISE:
                cat = nl + ml
                for k in range(cnt):
                    r, fl = fp_lane(mn, f, cat[2 * k], cat[2 * k + 1], 0, fpcr); res.append(r); fl_all |= fl
            else:
                for k in range(cnt):
                    r, fl = fp_lane(mn, f, nl[k], ml[k], dl[k], fpcr); res.append(r); fl_all |= fl
            return join(res, bits), x0, fl_all
        nl, ml, dl = lanes_of(n, cnt, bits), lanes_of(m, cnt, bits), lanes_of(d, cnt, bits)
        qc = False
        res = []
        if mn in PAIRWISE:
            cat = nl + ml
            for k in range(cnt):
                x, y = cat[2 * k], cat[2 * k + 1]
                if mn == 'addp': res.append(x + y)
                else:
                    u = mn.startswith('u')
                    X, Y = (x, y) if u else (sgn(x, bits), sgn(y, bits))
                    res.append(max(X, Y) if 'max' in mn else min(X, Y))
        else:
            for k in range(cnt):
                try: r, s = int_op(mn, nl[k], ml[k], dl[k], bits)
                except KeyError: return None
                res.append(r); qc |= s
        return join(res, bits), x0, QC if qc else 0
    # ---- permutes
    if mn in ('zip1', 'zip2', 'uzp1', 'uzp2', 'trn1', 'trn2'):
        cnt, bits = parse_vec(ops[0])
        nl, ml = lanes_of(n, cnt, bits), lanes_of(m, cnt, bits)
        part = 1 if mn.endswith('2') else 0
        res = [0] * cnt
        if mn.startswith('zip'):
            base = part * (cnt // 2)
            for i in range(cnt // 2): res[2 * i], res[2 * i + 1] = nl[base + i], ml[base + i]
        elif mn.startswith('uzp'):
            cat = nl + ml
            for i in range(cnt): res[i] = cat[2 * i + part]
        else:
            for p in range(cnt // 2): res[2 * p], res[2 * p + 1] = nl[2 * p + part], ml[2 * p + part]
        return join(res, bits), x0, 0
    if mn == 'ext':
        cnt = 8 << q
        imm = int(ops[3].lstrip('#'), 0)
        cat = lanes_of(n, 16, 8)[:cnt] + lanes_of(m, 16, 8)[:cnt]
        return join(cat[imm:imm + cnt], 8), x0, 0
    # ---- copy
    mo = re.match(r"v(\d+)\.(\d+[bhsd])$", ops[0]) if ops else None
    if mn in ('dup',) and mo:
        cnt, bits = parse_vec(ops[0])
        if ops[1].startswith('v'):
            idx = int(re.search(r"\[(\d+)\]", ops[1]).group(1))
            val = lanes_of(n, 128 // bits, bits)[idx]
        else: val = x1 & ((1 << bits) - 1)
        return join([val] * cnt, bits), x0, 0
    mi = re.match(r"v0\.([bhsd])\[(\d+)\]$", ops[0]) if ops else None
    if mn == 'mov' and mi:
        bits = {'b': 8, 'h': 16, 's': 32, 'd': 64}[mi.group(1)]
        idx = int(mi.group(2))
        dl = lanes_of(d, 128 // bits, bits)
        if ops[1].startswith('v'):
            ms = re.match(r"v1\.[bhsd]\[(\d+)\]$", ops[1])
            dl[idx] = lanes_of(n, 128 // bits, bits)[int(ms.group(1))]
        else: dl[idx] = x1 & ((1 << bits) - 1)
        return join(dl, bits), x0, 0
    if mn in ('smov', 'umov', 'mov') and re.match(r"[wx]0$", ops[0]):
        ms = re.match(r"v1\.([bhsd])\[(\d+)\]$", ops[1])
        bits = {'b': 8, 'h': 16, 's': 32, 'd': 64}[ms.group(1)]
        val = lanes_of(n, 128 // bits, bits)[int(ms.group(2))]
        if mn == 'smov': val = sgn(val, bits) & ((1 << (32 if ops[0][0] == 'w' else 64)) - 1)
        return d, val, 0
    # ---- modified immediate
    if mn in ('movi', 'mvni', 'orr', 'bic', 'fmov') and re.match(r"(v0\.\d+[bhsd]|d0)$", ops[0]):
        cmode = (word >> 12) & 15; op = (word >> 29) & 1
        imm8 = (((word >> 16) & 7) << 5) | ((word >> 5) & 31)
        cnt, bits = parse_vec(ops[0]) if ops[0].startswith('v') else (1, 64)
        total = 128 if (word >> 30) & 1 else 64
        if mn == 'fmov':
            s = imm8 >> 7; b6 = (imm8 >> 6) & 1
            if (word >> 11) & 1:  # half
                val = (s << 15) | ((b6 ^ 1) << 14) | ((3 if b6 else 0) << 12) | ((imm8 & 63) << 6); lb = 16
            elif op: val = (s << 63) | ((b6 ^ 1) << 62) | ((255 if b6 else 0) << 54) | ((imm8 & 63) << 48); lb = 64
            else: val = (s << 31) | ((b6 ^ 1) << 30) | ((31 if b6 else 0) << 25) | ((imm8 & 63) << 19); lb = 32
            return join([val] * (total // lb), lb), x0, 0
        mt = re.match(r"#(0x[0-9a-fA-F]+|\d+)(?:, (lsl|msl) #(\d+))?", rest.partition(",")[2].strip())
        val = int(mt.group(1), 0)
        if ops[0] == 'd0' or bits == 64: lb = 64
        else: lb = bits
        if mt.group(2) == 'lsl': val <<= int(mt.group(3))
        elif mt.group(2) == 'msl': val = (val << int(mt.group(3))) | ((1 << int(mt.group(3))) - 1)
        mk = (1 << lb) - 1
        val &= mk
        reps = total // lb
        if mn == 'movi': r = join([val] * reps, lb)
        elif mn == 'mvni': r = join([~val & mk] * reps, lb)
        elif mn == 'orr': r = d | join([val] * reps, lb)
        else: r = d & ~join([val] * reps, lb)
        return r & ((1 << total) - 1), x0, 0
    return None


def clz(x, bits):
    n = 0
    for b in range(bits - 1, -1, -1):
        if (x >> b) & 1: break
        n += 1
    return n

def cls(x, bits):
    top = (x >> (bits - 1)) & 1
    n = 0
    for b in range(bits - 2, -1, -1):
        if ((x >> b) & 1) != top: break
        n += 1
    return n

def two_reg(mn, ops, word, fpcr, n, d):
    """-> (v0, flags) or None"""
    q = (word >> 30) & 1
    if not (len(ops) >= 2 and ops[0].startswith('v') and ops[1].startswith('v')): return None
    dcnt, dbits = parse_vec(ops[0]); scnt, sbits = parse_vec(ops[1])
    nl = lanes_of(n, scnt, sbits)
    total_bits = 64 * (1 + q)
    mask128 = (1 << 128) - 1
    qc = False
    res = None
    f = 's' if sbits == 32 and mn.startswith('f') or mn in ('scvtf', 'ucvtf') and sbits == 32 else ('d' if sbits == 64 else None)
    one = lambda x: x
    if mn in ('rev64', 'rev32', 'rev16'):
        cont = int(mn[3:]) // sbits
        res = [nl[(k // cont) * cont + (cont - 1 - k % cont)] for k in range(scnt)]
    elif mn in ('saddlp', 'uaddlp', 'sadalp', 'uadalp'):
        dl = lanes_of(d, dcnt, dbits)
        res = []
        for k in range(dcnt):
            x, y = nl[2 * k], nl[2 * k + 1]
            if mn[0] == 's': x, y = sgn(x, sbits), sgn(y, sbits)
            t = x + y
            if 'alp' in mn: t += sgn(dl[k], dbits) if mn[0] == 's' else dl[k]
            res.append(t)
        return join(res, dbits), 0
    elif mn in ('suqadd', 'usqadd'):
        dl = lanes_of(d, scnt, sbits)
        res = []
        for k in range(scnt):
            if mn == 'suqadd': t, sa = sat(sgn(dl[k], sbits) + nl[k], sbits, True)
            else: t, sa = sat(dl[k] + sgn(nl[k], sbits), sbits, False)
            qc |= sa; res.append(t)
        return join(res, sbits), QC if qc else 0
    elif mn == 'cls': res = [cls(x, sbits) for x in nl]
    elif mn == 'clz': res = [clz(x, sbits) for x in nl]
    elif mn == 'cnt': res = [bin(x).count('1') for x in nl]
    elif mn == 'mvn': res = [~x for x in nl]
    elif mn == 'rbit': res = [int(format(x, '08b')[::-1], 2) for x in nl]
    elif mn in ('sqabs', 'sqneg'):
        res = []
        for x in nl:
            t, sa = sat(abs(sgn(x, sbits)) if mn == 'sqabs' else -sgn(x, sbits), sbits, True); qc |= sa; res.append(t)
        return join(res, sbits), QC if qc else 0
    elif mn in ('cmgt', 'cmge', 'cmeq', 'cmle', 'cmlt') and ops[2] == '#0':
        t = {'cmgt': lambda x: x > 0, 'cmge': lambda x: x >= 0, 'cmeq': lambda x: x == 0, 'cmle': lambda x: x <= 0, 'cmlt': lambda x: x < 0}[mn]
        res = [-1 if t(sgn(x, sbits)) else 0 for x in nl]
    elif mn == 'abs': res = [abs(sgn(x, sbits)) for x in nl]
    elif mn == 'neg': res = [-sgn(x, sbits) for x in nl]
    elif mn in ('xtn', 'xtn2', 'sqxtn', 'sqxtn2', 'uqxtn', 'uqxtn2', 'sqxtun', 'sqxtun2'):
        out = []
        for x in nl:
            if mn.startswith('xtn'): out.append(x)
            elif mn.startswith('sqxtun'): t, sa = sat(sgn(x, sbits), sbits // 2, False); qc |= sa; out.append(t)
            elif mn.startswith('sqxtn'): t, sa = sat(sgn(x, sbits), sbits // 2, True); qc |= sa; out.append(t)
            else: t, sa = sat(x, sbits // 2, False); qc |= sa; out.append(t)
        low = join(out, sbits // 2)
        if mn.endswith('2'): v = (d & ((1 << 64) - 1)) | (low << 64)
        else: v = low
        return v, QC if qc else 0
    elif mn in ('shll', 'shll2'):
        src = nl[scnt // 2:] if mn.endswith('2') else nl[:scnt // 2] if scnt > 8 else nl
        src = nl[:dcnt] if not mn.endswith('2') else nl[dcnt:]
        return join([x << sbits for x in src], dbits), 0
    elif mn in ('fabs', 'fneg'):
        sb = 1 << (sbits - 1)
        res = [(x & ~sb) if mn == 'fabs' else (x ^ sb) for x in nl]
    elif mn == 'fsqrt' and f:
        res, fl = zip(*[O.op_sqrt(f, x, fpcr) for x in nl]); return join(list(res), sbits), functools_or(fl)
    elif mn in ('frintn', 'frintp', 'frintm', 'frintz', 'frinta', 'frintx', 'frinti') and f:
        rm = {'frintn': 0, 'frintp': 1, 'frintm': 2, 'frintz': 3, 'frinta': 4, 'frintx': O.rmode(fpcr), 'frinti': O.rmode(fpcr)}[mn]
        res, fl = zip(*[O.op_roundint(f, x, fpcr, rm, mn == 'frintx') for x in nl]); return join(list(res), sbits), functools_or(fl)
    elif re.match(r"fcvt[nmpza][su]$", mn) and f:
        rm = {'n': 0, 'p': 1, 'm': 2, 'z': 3, 'a': 4}[mn[4]]
        res, fl = zip(*[O.op_tofixed(f, x, fpcr, 0, mn[5] == 'u', sbits, rm) for x in nl]); return join(list(res), sbits), functools_or(fl)
    elif mn in ('scvtf', 'ucvtf') and f:
        res, fl = zip(*[O.op_fromfixed(f, x, fpcr, 0, mn == 'ucvtf', sbits, O.rmode(fpcr)) for x in nl]); return join(list(res), sbits), functools_or(fl)
    elif mn in ('fcmgt', 'fcmge', 'fcmeq', 'fcmle', 'fcmlt') and f and ops[2].startswith('#0'):
        res, fl = [], []
        for x in nl:
            c, fx = O.op_compare(f, x, 0, fpcr, mn != 'fcmeq')
            t = {'fcmgt': c == 2, 'fcmge': c in (6, 2), 'fcmeq': c == 6, 'fcmle': c in (6, 8), 'fcmlt': c == 8}[mn]
            res.append(-1 if t else 0); fl.append(fx)
        return join(res, sbits), functools_or(fl)
    elif mn in ('fcvtn', 'fcvtn2'):
        g = 'h' if dbits == 16 else 's'
        out, fl = zip(*[O.op_convert(f if sbits != 16 else 'h', g, x, fpcr) for x in nl])
        low = join(list(out), dbits)
        return ((d & ((1 << 64) - 1)) | (low << 64) if mn.endswith('2') else low), functools_or(fl)
    elif mn in ('fcvtl', 'fcvtl2'):
        src = nl[dcnt:] if mn.endswith('2') else nl[:dcnt]
        g = 's' if dbits == 32 else 'd'
        fsrc = 'h' if sbits == 16 else 's'
        out, fl = zip(*[O.op_convert(fsrc, g, x, fpcr) for x in src])
        return join(list(out), dbits), functools_or(fl)
    if res is None: return None
    return join(res, sbits), 0

def functools_or(fl):
    r = 0
    for x in fl: r |= x
    return r

def across(mn, ops, word, fpcr, n):
    if not re.match(r"[bhsd]0$", ops[0]): return None
    cnt, bits = parse_vec(ops[1])
    nl = lanes_of(n, cnt, bits)
    if mn in ('fmaxnmv', 'fminnmv', 'fmaxv', 'fminv'):
        if bits == 16: return None
        num = 'nm' in mn; mx = mn.startswith('fmax')
        g = lambda x, y: O.op_maxmin('s', x, y, fpcr, mx, num)
        r1, f1 = g(nl[0], nl[1]); r2, f2 = g(nl[2], nl[3]); r, f3 = g(r1, r2)
        return r, f1 | f2 | f3
    uns = mn[0] == 'u'
    vals = [x if uns else sgn(x, bits) for x in nl]
    if mn in ('saddlv', 'uaddlv'): return sum(vals) & ((1 << (2 * bits)) - 1), 0
    if mn == 'addv': return sum(vals) & ((1 << bits) - 1), 0
    if mn in ('smaxv', 'umaxv'): return max(vals) & ((1 << bits) - 1), 0
    if mn in ('sminv', 'uminv'): return min(vals) & ((1 << bits) - 1), 0
    return None

def rand_int(rnd, bits):
    k = rnd.randrange(8)
    mk = (1 << bits) - 1
    if k == 0: return 0
    if k == 1: return mk
    if k == 2: return 1 << (bits - 1)
    if k == 3: return (1 << (bits - 1)) - 1
    if k == 4: return rnd.choice([1, 2, 3, mk - 1])
    return rnd.getrandbits(bits)

def rand_vec(rnd, fp=None):
    if fp:
        f, cnt = fp
        bits = 32 if f == 's' else 64
        return join([O.rand_val(f, rnd) if rnd.randrange(3) else rnd.choice(O.specials(f)) for _ in range(128 // bits)], bits)
    bits = rnd.choice([8, 16, 32, 64])
    return join([rand_int(rnd, bits) for _ in range(128 // bits)], bits)

def words(rnd, count):
    ws = []
    for _ in range(count):
        c = rnd.randrange(14)
        q = rnd.getrandbits(1); u = rnd.getrandbits(1)
        if c < 5:
            ws.append(0x0E200400 | q << 30 | u << 29 | rnd.getrandbits(2) << 22 | 2 << 16 | rnd.randrange(32) << 11 | 1 << 5)
        elif c == 5:
            ws.append(0x0E000400 | q << 30 | u << 29 | rnd.randrange(32) << 16 | rnd.randrange(16) << 11 | 1 << 5)
        elif c in (6, 7):
            ws.append(0x0F000400 | q << 30 | u << 29 | rnd.randrange(8) << 16 | rnd.randrange(16) << 12 | rnd.getrandbits(1) << 11 | rnd.randrange(32) << 5)
        elif c == 8:
            ws.append(0x0E000800 | q << 30 | rnd.getrandbits(2) << 22 | 2 << 16 | rnd.randrange(8) << 12 | 1 << 5)
        elif c in (10, 11):
            ws.append(0x0E200800 | q << 30 | u << 29 | rnd.getrandbits(2) << 22 | rnd.randrange(32) << 12 | 1 << 5)
        elif c == 12:
            ws.append(0x0E300800 | q << 30 | u << 29 | rnd.getrandbits(2) << 22 | rnd.randrange(32) << 12 | 1 << 5)
        else:
            ws.append(0x2E000000 | q << 30 | 2 << 16 | rnd.randrange(16) << 11 | 1 << 5)
    return sorted(set(ws))

def disassemble(ws):
    src = "\n".join(" ".join("0x%02x" % ((w >> (8 * k)) & 255) for k in range(4)) for w in ws) + "\n"
    r = subprocess.run(["llvm-mc", "-triple=aarch64", "-mattr=+v8.5a,+fullfp16", "--disassemble"], input=src, capture_output=True, text=True)
    insn = [l.strip() for l in r.stdout.splitlines() if l.strip() and not l.strip().startswith(".text")]
    bad = set()
    for m in re.finditer(r"<stdin>:(\d+):\d+: warning: (.*)", r.stderr):
        bad.add(int(m.group(1)) - 1)  # invalid or unpredictable: not used as a vector
    out, it = [], iter(insn)
    for idx, w in enumerate(ws):
        if idx in bad:
            continue
        out.append((w, next(it)))
    return out

def main():
    count = int(sys.argv[1]) if len(sys.argv) > 1 else 4000
    rnd = random.Random(int(sys.argv[2]) if len(sys.argv) > 2 else 1)
    ws = words(rnd, count)
    skipped = 0
    for w, text in disassemble(ws):
        mn = text.split()[0]
        isfp = mn.startswith('f') or mn.startswith('fac')
        arr = re.search(r"\.\d+([sd])", text)
        for rep in range(3 if isfp else 2):
            f = arr.group(1) if (isfp and arr) else None
            fpcr = rnd.choice(O.fpcr_choices(f or 's', rnd, True)) if isfp else 0
            n = rand_vec(rnd, (f, 0) if f else None); m = rand_vec(rnd, (f, 0) if f else None); d = rand_vec(rnd, (f, 0) if f else None)
            if mn in ('cmeq', 'cmgt', 'cmge', 'cmhi', 'cmhs', 'cmtst', 'mla', 'mls', 'saba', 'uaba') and rnd.getrandbits(1): m = n
            x1 = rnd.getrandbits(64)
            if (w >> 30) & 1 == 0:  # 64-bit forms: the unused half of the sources is junk the CPU must ignore
                pass
            exp = expect(w, text, fpcr, x1, n, m, d)
            if exp is None: skipped += 1; continue
            v0, x0, fpsr = exp
            mk = (1 << 64) - 1
            print("%08x %x %x %x %x %x %x %x %x -> %x %x %x %x" % (w, fpcr, x1, n & mk, n >> 64, m & mk, m >> 64, d & mk, d >> 64, v0 & mk, v0 >> 64, x0, fpsr))
    sys.stderr.write("simd oracle: skipped %d (not covered)\n" % skipped)

if __name__ == '__main__':
    main()
