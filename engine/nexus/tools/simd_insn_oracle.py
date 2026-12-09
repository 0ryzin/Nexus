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
ARR = {'1b': (1, 8), '1h': (1, 16), '1s': (1, 32), '8b': (8, 8), '16b': (16, 8), '4h': (4, 16), '8h': (8, 16), '2s': (2, 32), '4s': (4, 32), '2d': (2, 64), '1d': (1, 64)}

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

def op_mulx(f, a, b, fpcr):
    ta, fa = O.unpack(f, a, fpcr); tb, fb = O.unpack(f, b, fpcr)
    kinds = {ta[0], tb[0]}
    if ('inf' in kinds and 'zero' in kinds and not (kinds & {'qnan', 'snan'})):
        E, F, bias, _ = O.info(f)
        sign = ta[1] ^ tb[1]
        return (sign << (E + F)) | ((bias + 1) << F), fa | fb
    return O.op_mul(f, a, b, fpcr)

def op_step(mn, f, a, b, fpcr):
    E, F, bias, _ = O.info(f)
    sb = 1 << (E + F)
    a2 = a ^ sb
    ta, fa = O.unpack(f, a2, fpcr); tb, fb = O.unpack(f, b, fpcr)
    kinds = {ta[0], tb[0]}
    if kinds & {'qnan', 'snan'}: return O.op_mul(f, a2, b, fpcr)
    if kinds == {'inf', 'zero'} and ta[0] != tb[0]:
        c = 1 << (F - 1)
        return ((bias + 1) << F, fa | fb) if mn == 'frecps' else ((bias << F) | c, fa | fb)
    if 'inf' in kinds: return ((ta[1] ^ tb[1]) << (E + F)) | (((1 << E) - 1) << F), fa | fb
    if mn == 'frecps': return O.op_fma(f, (bias + 1) << F, a2, b, fpcr)
    # (3 + a*b)/2 == 1.5 + a*(b/2); b/2 is exact when b is a normal number with exponent field > 1
    ex = (b >> F) & ((1 << E) - 1)
    if ex <= 1 or ex == (1 << E) - 1: return None
    return O.op_fma(f, (bias << F) | (1 << (F - 1)), a2, b - (1 << F), fpcr)

def fp_lane(mn, f, a, b, d, fpcr):
    if mn == 'fadd': return O.op_add(f, a, b, fpcr)
    if mn == 'fsub': return O.op_add(f, a, b, fpcr, sub=True)
    if mn == 'fmul': return O.op_mul(f, a, b, fpcr)
    if mn == 'fmulx': return op_mulx(f, a, b, fpcr)
    if mn in ('frecps', 'frsqrts'): return op_step(mn, f, a, b, fpcr)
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
IMPLEMENTED_FP = {'frecps', 'frsqrts', 'fmulx', 'fadd', 'fsub', 'fmul', 'fdiv', 'fmla', 'fmls', 'fabd', 'fmax', 'fmin', 'fmaxnm', 'fminnm', 'faddp', 'fmaxp', 'fminp', 'fmaxnmp', 'fminnmp', 'fcmeq', 'fcmge', 'fcmgt', 'facge', 'facgt'}

def scalar_expect(word, mn, rest, fpcr, n, m, d):
    """Scalar Advanced SIMD forms are lane 0 of the vector semantics with a one-element arrangement.
    Returns False if the text is not a scalar form."""
    ops = [o.strip() for o in re.split(r",\s*(?![^\[]*\])", rest)]
    if not ops or not re.match(r"[bhsd]\d+$", ops[0]): return False
    if mn in ('fmov', 'ldr', 'str', 'mov') and not (mn == 'mov' and len(ops) == 2 and ops[1].startswith('v') and '[' in ops[1]): return False
    if mn in ('fcvtzs', 'fcvtzu', 'scvtf', 'ucvtf', 'fcvtns', 'fcvtnu', 'fcvtms', 'fcvtmu', 'fcvtas', 'fcvtau', 'fcvtps', 'fcvtpu') and len(ops) >= 2 and re.match(r"[wx]\d+$", ops[1]): return False
    x0 = X0_INIT
    if mn in ('addp', 'faddp', 'fmaxp', 'fminp', 'fmaxnmp', 'fminnmp') and ops[1].startswith('v'):
        if ops[1].endswith('.2h'): return None
        cnt, bits = parse_vec(ops[1])
        l = lanes_of(n, cnt, bits)
        if mn == 'addp': return (l[0] + l[1]) & ((1 << 64) - 1), x0, 0
        f = 's' if bits == 32 else 'd'
        if bits == 16: return None
        if mn == 'faddp': r, fl = O.op_add(f, l[0], l[1], fpcr)
        else: r, fl = O.op_maxmin(f, l[0], l[1], fpcr, 'max' in mn, 'nm' in mn)
        return r, x0, fl
    def conv(o):
        mm = re.match(r"([bhsd])(\d+)$", o)
        return "v%s.1%s" % (mm.group(2), mm.group(1)) if mm else o
    mn2 = 'dup' if mn == 'mov' else mn
    ops2 = [conv(o) for o in ops]
    return expect(word, mn2 + ' ' + ", ".join(ops2), fpcr, 0, n, m, d)

def expect(word, text, fpcr, x1, n, m, d):
    """-> (v0, x0, fpsr) or None if this text is not covered"""
    text = text.replace('\t', ' ').strip()
    mn, _, rest = text.partition(' ')
    t0 = scalar_expect(word, mn, rest, fpcr, n, m, d)
    if t0 is not False: return t0
    ops = [o.strip() for o in re.split(r",\s*(?![^\[]*\])", rest)]
    q = (word >> 30) & 1
    v0, x0, fpsr = None, X0_INIT, 0
    TD = ('saddl','uaddl','saddw','uaddw','ssubl','usubl','ssubw','usubw','addhn','raddhn','subhn','rsubhn','sabal','uabal','sabdl','uabdl','smlal','umlal','smlsl','umlsl','smull','umull','sqdmlal','sqdmlsl','sqdmull','pmull')
    base_mn = mn[:-1] if mn.endswith('2') and mn[:-1] in TD else mn
    if base_mn in TD and len(ops) == 3 and '[' not in ops[2]:
        t = three_diff(mn, ops, word, n, m, d)
        return None if t is None else (t[0], x0, t[1])
    SHI = ('sshr','ushr','ssra','usra','srshr','urshr','srsra','ursra','sri','shl','sli','sqshlu','sqshl','uqshl','shrn','rshrn','sqshrun','sqrshrun','sqshrn','uqshrn','sqrshrn','uqrshrn','sshll','ushll','sxtl','uxtl','scvtf','ucvtf','fcvtzs','fcvtzu')
    base_mn = mn[:-1] if mn.endswith('2') and mn[:-1] in SHI else mn
    if base_mn in SHI and len(ops) in (2, 3) and re.match(r"v\d+\.\d+[bhsd]$", ops[0]) and (len(ops) == 2 or ops[2].startswith('#')):
        t = shift_imm(mn, ops, word, fpcr, n, d)
        return None if t is None else (t[0], x0, t[1])
    IDX = ('mul','mla','mls','smlal','umlal','smlsl','umlsl','smull','umull','sqdmlal','sqdmlsl','sqdmull','sqdmulh','sqrdmulh','fmla','fmls','fmul','fmulx')
    base_mn = mn[:-1] if mn.endswith('2') and mn[:-1] in IDX else mn
    if base_mn in IDX and len(ops) == 3 and re.match(r"v\d+\.\d+[bhsd]$", ops[0]) and '[' in ops[2]:
        t = indexed(mn, ops, word, fpcr, n, m, d)
        return None if t is None else (t[0], x0, t[1])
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
                    t = fp_lane(mn, f, nl[k], ml[k], dl[k], fpcr)
                    if t is None: return None
                    r, fl = t; res.append(r); fl_all |= fl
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
    if mn in ('tbl', 'tbx'):
        m_ = re.search(r"\{ *([^}]*)\}", rest)
        names = [x.strip() for x in m_.group(1).split(',')]
        first = int(re.match(r"v(\d+)", names[0]).group(1))
        idxreg = int(re.search(r"v(\d+)\.\d+b$", rest.strip()).group(1))
        if first != 1 or len(names) > 2 or idxreg not in (0, 2): return None
        regs_ = {1: n, 2: m, 0: d}
        cnt = 8 << q
        idxv = regs_[idxreg]
        idx = lanes_of(idxv, 16, 8)[:cnt]
        tab = lanes_of(n, 16, 8) + (lanes_of(m, 16, 8) if len(names) == 2 else [])
        dd = lanes_of(d, 16, 8)
        return join([tab[x] if x < len(tab) else (dd[k] if mn == 'tbx' else 0) for k, x in enumerate(idx)], 8), x0, 0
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

def three_diff(mn, ops, word, n, m, d):
    p2 = mn.endswith('2')
    b = mn[:-1] if p2 else mn
    dcnt, dbits = parse_vec(ops[0]); ncnt, nbits = parse_vec(ops[1]); mcnt, mbits = parse_vec(ops[2])
    uns = b[0] == 'u' or b in ('addhn', 'raddhn', 'subhn', 'rsubhn') and b[0] == 'r' and False
    if b in ('addhn', 'subhn'): uns = True
    if b in ('raddhn', 'rsubhn'): uns = True
    if b == 'pmull':
        src = lambda v, c, bt: lanes_of(v, 128 // bt, bt)[c:c + dcnt]
        off = dcnt if p2 else 0
        xs, ys = src(n, off, nbits), src(m, off, mbits)
        out = []
        for x, y in zip(xs, ys):
            acc = 0
            for k in range(8):
                if (y >> k) & 1: acc ^= x << k
            out.append(acc)
        return join(out, 16), 0
    if b in ('addhn', 'raddhn', 'subhn', 'rsubhn'):
        nl, ml = lanes_of(n, ncnt, nbits), lanes_of(m, mcnt, mbits)
        out = []
        for x, y in zip(nl, ml):
            t = x + y if 'add' in b else x - y
            if b[0] == 'r': t += 1 << (dbits - 1)
            out.append((t >> dbits) & ((1 << dbits) - 1))
        low = join(out, dbits)
        return ((d & ((1 << 64) - 1)) | (low << 64) if p2 else low), 0
    off = dcnt if p2 else 0
    ys = lanes_of(m, 128 // mbits, mbits)[off:off + dcnt]
    if b in ('saddw', 'uaddw', 'ssubw', 'usubw'): xs = lanes_of(n, dcnt, dbits)
    else: xs = lanes_of(n, 128 // nbits, nbits)[off:off + dcnt]
    dl = lanes_of(d, dcnt, dbits)
    sb = nbits if b not in ('saddw', 'uaddw', 'ssubw', 'usubw') else dbits
    out, qc = [], False
    for k in range(dcnt):
        X = xs[k] if uns else sgn(xs[k], sb) if b[0] == 's' and b not in ('smull',) or True else xs[k]
        X = xs[k] if b[0] == 'u' else sgn(xs[k], sb)
        Y = ys[k] if b[0] == 'u' else sgn(ys[k], mbits)
        D = dl[k] if b[0] == 'u' else sgn(dl[k], dbits)
        if b[1:] in ('addl', 'addw'): r = X + Y
        elif b[1:] in ('subl', 'subw'): r = X - Y
        elif b[1:] == 'abal': r = D + abs(X - Y)
        elif b[1:] == 'abdl': r = abs(X - Y)
        elif b[1:] == 'mlal': r = D + X * Y
        elif b[1:] == 'mlsl': r = D - X * Y
        elif b[1:] == 'mull': r = X * Y
        elif b in ('sqdmlal', 'sqdmlsl', 'sqdmull'):
            pr, s1 = sat(2 * X * Y, dbits, True); qc |= s1
            if b == 'sqdmull': r = pr
            else:
                r, s2 = sat(D + pr if b == 'sqdmlal' else D - pr, dbits, True); qc |= s2
        else: return None
        out.append(r)
    return join(out, dbits), (QC if qc else 0)

def indexed(mn, ops, word, fpcr, n, m, d):
    p2 = mn.endswith('2') and mn[:-1] in ('smlal', 'umlal', 'smlsl', 'umlsl', 'smull', 'umull', 'sqdmlal', 'sqdmlsl', 'sqdmull')
    b = mn[:-1] if p2 else mn
    me = re.match(r"v(\d+)\.([bhsd])\[(\d+)\]$", ops[2])
    if not me or me.group(1) != '2': return None
    ebits = {'h': 16, 's': 32, 'd': 64}[me.group(2)]
    elem = lanes_of(m, 128 // ebits, ebits)[int(me.group(3))]
    dcnt, dbits = parse_vec(ops[0]); ncnt, nbits = parse_vec(ops[1])
    if b[0] == 'f' and dbits == 16: return None
    nl = lanes_of(n, ncnt, nbits); dl = lanes_of(d, dcnt, dbits)
    if b in ('fmla', 'fmls', 'fmul', 'fmulx'):
        f = 's' if dbits == 32 else 'd'
        out, fl = [], 0
        for k in range(dcnt):
            if b == 'fmul': r, f1 = O.op_mul(f, nl[k], elem, fpcr)
            elif b == 'fmulx': r, f1 = op_mulx(f, nl[k], elem, fpcr)
            elif b == 'fmla': r, f1 = O.op_fma(f, dl[k], nl[k], elem, fpcr)
            else: r, f1 = O.op_fma(f, dl[k], nl[k] ^ (1 << (dbits - 1)), elem, fpcr)
            out.append(r); fl |= f1
        return join(out, dbits), fl
    if b in ('mul', 'mla', 'mls'):
        out = []
        for k in range(dcnt):
            p = nl[k] * elem
            out.append(p if b == 'mul' else dl[k] + p if b == 'mla' else dl[k] - p)
        return join(out, dbits), 0
    if b in ('sqdmulh', 'sqrdmulh'):
        out, qc = [], False
        for k in range(dcnt):
            pr = 2 * sgn(nl[k], dbits) * sgn(elem, dbits) + ((1 << (dbits - 1)) if b == 'sqrdmulh' else 0)
            r, s1 = sat(pr >> dbits, dbits, True); qc |= s1; out.append(r)
        return join(out, dbits), QC if qc else 0
    # long forms
    srcl = lanes_of(n, 128 // nbits, nbits)[dcnt:] if p2 else lanes_of(n, 128 // nbits, nbits)[:dcnt]
    out, qc = [], False
    uns = b[0] == 'u'
    for k in range(dcnt):
        X = srcl[k] if uns else sgn(srcl[k], nbits)
        Y = elem if uns else sgn(elem, nbits)
        D = dl[k] if uns else sgn(dl[k], dbits)
        if b[1:] == 'mlal': r = D + X * Y
        elif b[1:] == 'mlsl': r = D - X * Y
        elif b[1:] == 'mull': r = X * Y
        elif b in ('sqdmlal', 'sqdmlsl', 'sqdmull'):
            pr, s1 = sat(2 * X * Y, dbits, True); qc |= s1
            if b == 'sqdmull': r = pr
            else: r, s2 = sat(D + pr if b == 'sqdmlal' else D - pr, dbits, True); qc |= s2
        else: return None
        out.append(r)
    return join(out, dbits), QC if qc else 0

def shift_imm(mn, ops, word, fpcr, n, d):
    q = (word >> 30) & 1
    dcnt, dbits = parse_vec(ops[0]); scnt, sbits = parse_vec(ops[1])
    sh = int(ops[2].lstrip('#'), 0) if len(ops) > 2 else 0
    nl = lanes_of(n, scnt, sbits); dl = lanes_of(d, dcnt, dbits)
    m = (1 << sbits) - 1
    qc = False
    def sg(x, b=None): return sgn(x, b or sbits)
    if mn in ('sshr', 'ushr', 'ssra', 'usra', 'srshr', 'urshr', 'srsra', 'ursra'):
        out = []
        for k, x in enumerate(nl):
            v = x if mn[0] == 'u' else sg(x)
            if 'r' in mn[1:4] and mn[1:3] in ('rs', 'rs') or mn[1] == 'r': v += 1 << (sh - 1)
            v >>= sh
            if mn[1:3] in ('sr',) and mn[2] == 'r' and mn[1] == 's' and 'a' in mn: pass
            if mn in ('ssra', 'usra', 'srsra', 'ursra'): v += dl[k] if mn[0] == 'u' else sg(dl[k])
            out.append(v)
        return join(out, sbits), 0
    if mn == 'sri':
        out = []
        for k, x in enumerate(nl):
            msk = m >> sh
            out.append((dl[k] & ~msk) | ((x >> sh) & msk))
        return join(out, sbits), 0
    if mn in ('shl', 'sli'):
        out = []
        for k, x in enumerate(nl):
            v = (x << sh) & m
            if mn == 'sli': v |= dl[k] & ((1 << sh) - 1)
            out.append(v)
        return join(out, sbits), 0
    if mn in ('sqshlu', 'sqshl', 'uqshl'):
        out = []
        for x in nl:
            v = (sg(x) if mn != 'uqshl' else x) << sh
            r, s1 = sat(v, sbits, mn == 'sqshl'); qc |= s1; out.append(r)
        return join(out, sbits), QC if qc else 0
    if mn in ('shrn', 'rshrn', 'sqshrun', 'sqrshrun', 'sqshrn', 'sqrshrn', 'uqshrn', 'uqrshrn') or mn in ('shrn2', 'rshrn2', 'sqshrun2', 'sqrshrun2', 'sqshrn2', 'sqrshrn2', 'uqshrn2', 'uqrshrn2'):
        p2 = mn.endswith('2'); b = mn[:-1] if p2 else mn
        out = []
        for x in nl:
            v = x if b in ('shrn', 'rshrn', 'uqshrn', 'uqrshrn') else sg(x)
            if 'rshrn' in b or 'qrshr' in b: v += 1 << (sh - 1)
            v >>= sh
            if b in ('shrn', 'rshrn'): out.append(v & ((1 << dbits) - 1))
            elif b in ('sqshrun', 'sqrshrun'): r, s1 = sat(v, dbits, False); qc |= s1; out.append(r)
            elif b[0] == 's': r, s1 = sat(v, dbits, True); qc |= s1; out.append(r)
            else: r, s1 = sat(v, dbits, False); qc |= s1; out.append(r)
        low = join(out, dbits)
        return ((d & ((1 << 64) - 1)) | (low << 64) if p2 else low), QC if qc else 0
    if mn in ('sshll', 'ushll', 'sshll2', 'ushll2', 'sxtl', 'uxtl', 'sxtl2', 'uxtl2'):
        p2 = mn.endswith('2')
        src = lanes_of(n, 128 // sbits, sbits)[dcnt:] if p2 else lanes_of(n, 128 // sbits, sbits)[:dcnt]
        return join([((x if mn[0] == 'u' else sg(x)) << sh) for x in src], dbits), 0
    fb = {'s': 32, 'd': 64}.get(ops[0].split('.')[1][-1])
    if mn in ('scvtf', 'ucvtf', 'fcvtzs', 'fcvtzu') and fb:
        f = 's' if fb == 32 else 'd'
        out, fl = [], 0
        for x in nl:
            if mn in ('scvtf', 'ucvtf'): r, f1 = O.op_fromfixed(f, x, fpcr, sh, mn == 'ucvtf', fb, O.rmode(fpcr))
            else: r, f1 = O.op_tofixed(f, x, fpcr, sh, mn == 'fcvtzu', fb, 3)
            out.append(r); fl |= f1
        return join(out, fb), fl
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
        c = rnd.randrange(32)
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
        elif c in (14, 15):
            ws.append(0x0E200000 | q << 30 | u << 29 | rnd.getrandbits(2) << 22 | 2 << 16 | rnd.randrange(16) << 12 | 1 << 5)
        elif c in (16, 17):
            ws.append(0x0F000400 | q << 30 | u << 29 | rnd.randrange(1, 16) << 19 | rnd.randrange(8) << 16 | rnd.randrange(32) << 11 | 1 << 5)
        elif c in (18, 19, 20, 21):
            sz = rnd.getrandbits(2)
            mbit = 0 if sz >= 2 else rnd.getrandbits(1)
            ws.append(0x0F000000 | q << 30 | u << 29 | sz << 22 | rnd.getrandbits(1) << 21 | mbit << 20 | 2 << 16 | rnd.randrange(16) << 12 | rnd.getrandbits(1) << 11 | 1 << 5)
        elif c in (22, 23):
            ws.append(0x0E000000 | q << 30 | rnd.choice([0, 2]) << 16 | rnd.getrandbits(2) << 13 | rnd.getrandbits(1) << 12 | 1 << 5)
        elif c == 24:
            ws.append(0x5E200400 | u << 29 | rnd.getrandbits(2) << 22 | 2 << 16 | rnd.randrange(32) << 11 | 1 << 5)
        elif c == 25:
            ws.append(0x5E200800 | u << 29 | rnd.getrandbits(2) << 22 | rnd.randrange(32) << 12 | 1 << 5)
        elif c == 26:
            ws.append(0x5E300800 | u << 29 | rnd.getrandbits(2) << 22 | rnd.randrange(32) << 12 | 1 << 5)
        elif c == 27:
            ws.append(0x5E000400 | rnd.randrange(32) << 16 | 1 << 5)
        elif c == 28:
            ws.append(0x5E200000 | u << 29 | rnd.getrandbits(2) << 22 | 2 << 16 | rnd.randrange(16) << 12 | 1 << 5)
        elif c in (29, 30):
            ws.append(0x5F000400 | u << 29 | rnd.randrange(1, 16) << 19 | rnd.randrange(8) << 16 | rnd.randrange(32) << 11 | 1 << 5)
        elif c == 31:
            sz = rnd.getrandbits(2)
            ws.append(0x5F000000 | u << 29 | sz << 22 | rnd.getrandbits(1) << 21 | (0 if sz >= 2 else rnd.getrandbits(1)) << 20 | 2 << 16 | rnd.randrange(16) << 12 | rnd.getrandbits(1) << 11 | 1 << 5)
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
