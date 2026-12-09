#!/usr/bin/env python3
# Differential test of the NEXUS A32 decoder (A32Interpreter::ClassifyArm) against LLVM's ARMv8-A
# disassembler, an independent implementation of the A32 encoding tables.
#   a32_decode_check.py <a32_dump binary> [count] [seed]
# If NEXUS classifies a word as an implemented instruction, LLVM must accept it; if NEXUS calls it
# undefined, LLVM must reject it or flag it as UNPREDICTABLE ("potentially undefined"). Words NEXUS
# reports as unsupported (VFP/NEON for now, privileged forms) are counted, not compared. Words NEXUS
# rejects as UNPREDICTABLE (a named architectural rule: PC where not allowed, should-be-zero/one
# fields, writeback overlap) are not failures when LLVM accepts them silently, because LLVM does not
# check those rules; they are counted by mnemonic so they can be reviewed.
import collections, random, re, subprocess, sys

binary = sys.argv[1]
count = int(sys.argv[2]) if len(sys.argv) > 2 else 200000
seed = int(sys.argv[3]) if len(sys.argv) > 3 else 1
rnd = random.Random(seed)

def word():
    w = rnd.getrandbits(32)
    r = rnd.random()
    if r < 0.75:   # mostly conditional instructions with a valid condition
        w = (w & 0x0FFFFFFF) | (rnd.randrange(15) << 28)
    if r < 0.15:   # extra weight on the VFP / Advanced SIMD transfer spaces (coprocessors 10 and 11)
        w = (w & ~0x0E000E00) | 0x0C000A00 | (rnd.randrange(2) << 25)
    elif r > 0.95: # ARMv8 unconditional VFP (VSEL, VMAXNM, VRINT*, VCVT*)
        w = (w & 0x00FFFFFF & ~0xE00) | 0xFE000A00
    elif r > 0.80: # Advanced SIMD: data processing 1111 001x, element/structure load/store 1111 0100 xxx0
        w = (0xF2000000 | (w & 0x01FFFFFF)) if r > 0.86 else (0xF4000000 | (w & 0x00EFFFFF))
    return w

words = sorted({word() for _ in range(count)})
mine = {}
out = subprocess.run([binary], input="\n".join("%08x" % w for w in words) + "\n", capture_output=True, text=True, check=True).stdout
for l in out.splitlines():
    w, cls, name = l.split(" ", 2)
    mine[int(w, 16)] = (cls, name)

def llvm(batch):
    src = "\n".join(" ".join("0x%02x" % ((w >> (8 * k)) & 255) for k in range(4)) for w in batch) + "\n"
    r = subprocess.run(["llvm-mc", "-triple=armv8a-none-eabi", "-mattr=+crc", "--disassemble"], input=src, capture_output=True, text=True)
    insn = [l.strip() for l in r.stdout.splitlines() if l.strip() and not l.strip().startswith(".text")]
    bad, unpred = set(), set()
    for m in re.finditer(r"<stdin>:(\d+):\d+: warning: (.*)", r.stderr):
        (bad if "invalid instruction" in m.group(2) else unpred).add(int(m.group(1)) - 1)
    res, it = {}, iter(insn)
    for i, w in enumerate(batch):
        res[w] = (None, False) if i in bad else (next(it, None), i in unpred)
    return res

fails = collections.Counter(); ex = {}; texts = {}; stats = collections.Counter(); lenient = collections.Counter()
for k in range(0, len(words), 20000):
    batch = words[k:k + 20000]
    lv = llvm(batch)
    for w in batch:
        cls, name = mine[w]
        stats[cls] += 1
        text, unpred = lv[w]
        ok = text is not None
        # UDF: an instruction whose architectural effect is "undefined": NEXUS reports it as such.
        if cls == "undefined" and (text or "").startswith("udf"): continue
        # LLVM quirk: STRD (immediate) with imm4L == 1111 is flagged as potentially undefined, as if
        # bits 3:0 were a register field; the immediate form has no such rule in the Arm ARM.
        if cls == "ok" and unpred and (w & 0x0E5000F0) == 0x004000F0 and (w & 0xF) == 0xF: continue
        if cls == "ok" and not ok: key = ("NEXUS accepts, LLVM rejects", name)
        elif cls == "ok" and unpred: key = ("NEXUS accepts an UNPREDICTABLE encoding", name)
        elif cls == "undefined" and ok and not unpred: key = ("NEXUS rejects (UNDEFINED), LLVM accepts", text.split()[0])
        elif cls == "unpredictable" and ok and not unpred:
            lenient[text.split()[0].rstrip("seqnlthigvcmp")] += 1  # documented: LLVM does not check this rule
            continue
        else: continue
        fails[key] += 1
        if key not in ex: ex[key] = w; texts[key] = text
print("words:", len(words), dict(stats))
print("UNPREDICTABLE encodings NEXUS rejects and LLVM accepts without a warning (by mnemonic, for review):",
      dict(lenient.most_common(25)))
if not fails:
    print("PASS no disagreement"); sys.exit(0)
for key, n in fails.most_common(60):
    print("FAIL %-40s %-10s x%-6d e.g. %08x  %s" % (key[0], key[1], n, ex[key], texts.get(key) or ""))
sys.exit(1)
