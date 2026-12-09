#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Vectors for Advanced SIMD structure loads/stores (LD1-LD4, ST1-ST4, LDnR, single-element forms,
# post-index). LLVM supplies the instruction text; the expected registers, memory and written-back
# base come from the semantics written out here.
# Line: word x1 x2 mem(128 bytes hex) regs_in(12 x u128 hex, space separated) -> regs_out mem_out x1_out
import random, re, subprocess, sys
TRACK = list(range(0, 8)) + list(range(28, 32))
BASE = 0x1800

def words(rnd, count):
    ws = set()
    for _ in range(count):
        q = rnd.getrandbits(1); l = rnd.getrandbits(1); post = rnd.getrandbits(1)
        rt = rnd.choice([0, 1, 2, 3, 29, 30, 31]); rn = 1; rm = 2 if post and rnd.getrandbits(1) else (31 if post else 0)
        if rnd.getrandbits(1):  # multiple
            w = q << 30 | 0x0C000000 | post << 23 | l << 22 | rm << 16 | rnd.choice([0, 2, 4, 6, 7, 8, 10, 1, 3, 5, 9]) << 12 | rnd.getrandbits(2) << 10 | rn << 5 | rt
        else:
            w = q << 30 | 0x0D000000 | post << 23 | l << 22 | rnd.getrandbits(1) << 21 | rm << 16 | rnd.randrange(8) << 13 | rnd.getrandbits(1) << 12 | rnd.getrandbits(2) << 10 | rn << 5 | rt
        ws.add(w)
    return sorted(ws)

def disassemble(ws):
    src = "\n".join(" ".join("0x%02x" % ((w >> (8 * k)) & 255) for k in range(4)) for w in ws) + "\n"
    r = subprocess.run(["llvm-mc", "-triple=aarch64", "--disassemble"], input=src, capture_output=True, text=True)
    insn = [l.strip() for l in r.stdout.splitlines() if l.strip() and not l.strip().startswith(".text")]
    bad = {int(m.group(1)) - 1 for m in re.finditer(r"<stdin>:(\d+):\d+: warning", r.stderr)}
    it = iter(insn)
    out = []
    for idx, w in enumerate(ws):
        if idx in bad: continue
        out.append((w, next(it)))
    return out

ARR = {'8b': (8, 1), '16b': (16, 1), '4h': (4, 2), '8h': (8, 2), '2s': (2, 4), '4s': (4, 4), '1d': (1, 8), '2d': (2, 8)}

def expect(word, text, x1, x2, mem, regs):
    """regs: dict reg -> 128-bit int. -> (regs_out, mem_out, x1_out)"""
    text = text.replace('\t', ' ').strip()
    m = re.match(r"(ld|st)([1-4])(r?) *\{ *([^}]*)\}(?:\[(\d+)\])?, \[x1\](?:, (#\d+|x2))?$", text)
    if not m: return None
    load, n, rep, reglist, idx, post = m.group(1) == 'ld', int(m.group(2)), m.group(3) == 'r', m.group(4), m.group(5), m.group(6)
    names = [r.strip() for r in reglist.split(',')]
    rnums = [int(re.match(r"v(\d+)", r).group(1)) for r in names]
    arr = re.search(r"\.(\d+[bhsd])", names[0])
    regs = dict(regs); mem = bytearray(mem)
    addr = x1 - BASE
    if idx is None and not rep:
        cnt, eb = ARR[arr.group(1)]
        total = cnt * eb
        il = n if text.startswith(('ld2', 'ld3', 'ld4', 'st2', 'st3', 'st4')) else 1
        nregs = len(rnums)
        nbytes = nregs * total
        if load:
            for j, r in enumerate(rnums):
                v = 0
                for e in range(cnt):
                    off = (j * total + e * eb) if il == 1 else (e * il + j) * eb
                    v |= int.from_bytes(mem[addr + off: addr + off + eb], 'little') << (e * eb * 8)
                regs[r] = v
        else:
            for j, r in enumerate(rnums):
                for e in range(cnt):
                    off = (j * total + e * eb) if il == 1 else (e * il + j) * eb
                    mem[addr + off: addr + off + eb] = ((regs[r] >> (e * eb * 8)) & ((1 << (eb * 8)) - 1)).to_bytes(eb, 'little')
    else:
        nregs = n
        if rep:
            cnt, eb = ARR[arr.group(1)]
        else:
            eb = {'b': 1, 'h': 2, 's': 4, 'd': 8}[re.search(r"\.([bhsd])", names[0]).group(1)]
        nbytes = nregs * eb
        for j, r in enumerate(rnums):
            if rep:
                el = int.from_bytes(mem[addr + j * eb: addr + (j + 1) * eb], 'little')
                regs[r] = sum(el << (e * eb * 8) for e in range(cnt))
            elif load:
                el = int.from_bytes(mem[addr + j * eb: addr + (j + 1) * eb], 'little')
                k = int(idx)
                regs[r] = (regs[r] & ~(((1 << (eb * 8)) - 1) << (k * eb * 8))) | (el << (k * eb * 8))
            else:
                k = int(idx)
                mem[addr + j * eb: addr + (j + 1) * eb] = ((regs[r] >> (k * eb * 8)) & ((1 << (eb * 8)) - 1)).to_bytes(eb, 'little')
    x1o = x1
    if post is not None: x1o = x1 + (x2 if post == 'x2' else int(post[1:]))
    return regs, bytes(mem), x1o & ((1 << 64) - 1)

def main():
    count = int(sys.argv[1]) if len(sys.argv) > 1 else 4000
    rnd = random.Random(int(sys.argv[2]) if len(sys.argv) > 2 else 1)
    skipped = 0
    for w, text in disassemble(words(rnd, count)):
        for _ in range(2):
            x1 = BASE + 16 + rnd.randrange(0, 24)
            x2 = rnd.choice([0, 8, 16, 32, 100, rnd.randrange(0, 64)])
            mem = bytes(rnd.getrandbits(8) for _ in range(160))
            # memory image starts at BASE; the oracle addresses relative to it
            regs = {r: rnd.getrandbits(128) for r in TRACK}
            e = expect(w, text, x1, x2, mem, regs)
            if e is None: skipped += 1; continue
            ro, mo, xo = e
            # a 64-bit load zeroes the upper half of the register it writes
            if (w >> 22) & 1 and not (w >> 30) & 1 and ((w >> 24) & 1) == 0:
                for r in range(32):
                    if r in ro and ro[r] != regs[r]: ro[r] &= (1 << 64) - 1
            print("%08x %x %x %s %s -> %s %s %x" % (w, x1, x2, mem.hex(), " ".join("%032x" % regs[r] for r in TRACK),
                  " ".join("%032x" % ro[r] for r in TRACK), mo.hex(), xo))
    sys.stderr.write("simd mem oracle: skipped %d\n" % skipped)

if __name__ == '__main__':
    main()
