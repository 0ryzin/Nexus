#!/usr/bin/env python3
# Checks the NEXUS AArch64 encoder against LLVM's assembler: every line of a64_dump ("<words>\t<assembly,
# instructions separated by ;>") is assembled by llvm-mc and the words must be identical. "=<value>" lines
# are constants: the sequence is evaluated here and must produce the value.
#   a64_check.py <a64_dump>
import re, subprocess, sys
lines = [l.split("\t", 1) for l in subprocess.run([sys.argv[1]], capture_output=True, text=True, check=True).stdout.splitlines()]
code = [(w, t) for w, t in lines if not t.startswith("=")]
src = "\n".join(t.replace("; ", "\n") for _, t in code) + "\n"
r = subprocess.run(["llvm-mc", "-triple=aarch64", "-show-encoding"], input=src, capture_output=True, text=True)
if r.returncode or "error" in r.stderr:
    sys.exit("llvm-mc failed:\n" + r.stderr[:3000])
ref = ["".join("%02x" % int(b, 16) for b in reversed(e.split(","))) for e in re.findall(r"encoding: \[(0x[^\]]*)\]", r.stdout)]
bad = i = 0
for mine, text in code:
    n = text.count(";") + 1
    want = "".join(ref[i:i + n]); i += n
    if mine != want:
        bad += 1
        if bad <= 40: print("MISMATCH %-50s nexus %s llvm %s" % (text, mine, want))
if i != len(ref): sys.exit("llvm-mc produced %d words for %d" % (len(ref), i))

def bitmask(n, immr, imms, bits): # DecodeBitMasks
    length = ((n << 6) | (~imms & 0x3F)).bit_length() - 1
    size = 1 << length
    ones, rot = (imms & (size - 1)) + 1, immr & (size - 1)
    e = (1 << ones) - 1
    e = ((e >> rot) | (e << (size - rot))) & ((1 << size) - 1)
    return sum(e << k for k in range(0, bits, size))
consts = worst = 0
for mine, text in lines:
    if not text.startswith("="): continue
    consts += 1
    x = None
    words = [int(mine[k:k + 8], 16) for k in range(0, len(mine), 8)]
    worst = max(worst, len(words))
    for w in words:
        sf, imm, sh = w >> 31, w >> 5 & 0xFFFF, (w >> 21 & 3) * 16
        m = (1 << (64 if sf else 32)) - 1
        op = w >> 23 & 0xFF
        assert w & 31 == 6
        if op == 0xA5 and w >> 29 & 3 == 2: x = imm << sh
        elif op == 0x25 and w >> 29 & 3 == 0: x = ~(imm << sh) & m
        elif op == 0xE5: x = x & ~(0xFFFF << sh) | imm << sh
        elif op == 0x64 or op == 0x24: x = bitmask(w >> 22 & 1, w >> 16 & 63, w >> 10 & 63, 64 if sf else 32); assert w >> 29 & 3 == 1 and w >> 5 & 31 == 31
        else: x = None; break
    if x != int(text[1:], 16):
        bad += 1
        if bad <= 40: print("CONSTANT %s: %s gives %s" % (text, mine, x if x is None else hex(x)))
print("AArch64 encodings checked: %d, constants %d (at most %d instructions), mismatching: %d" % (len(ref), consts, worst, bad))
sys.exit(1 if bad else 0)
