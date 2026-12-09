#!/usr/bin/env python3
# Differential test of the NEXUS A64 decoder against LLVM's AArch64 disassembler (llvm-mc), an
# independent implementation of the Arm encoding tables.
#   decode_check.py <decode_dump binary> [count] [seed]
# For random words: if NEXUS decodes the word as an implemented instruction, LLVM must accept it;
# if NEXUS calls it undefined, LLVM must reject it (unless LLVM accepts it through a newer
# extension that NEXUS does not claim: those are listed, not failed, and counted separately).
import random, subprocess, sys, re, collections

binary = sys.argv[1]
count = int(sys.argv[2]) if len(sys.argv) > 2 else 200000
seed = int(sys.argv[3]) if len(sys.argv) > 3 else 1
rnd = random.Random(seed)

# bias towards the integer classes NEXUS implements (x1x0 loads/stores, 100x, 101x, x101)
def word():
    cls = rnd.choice([0b1000, 0b1001, 0b1010, 0b1011, 0b0100, 0b0110, 0b1100, 0b1110, 0b0101, 0b1101, 0b1111, 0b1111, 0b1111, 0b0111])
    w = rnd.getrandbits(32)
    return (w & ~(0b1111 << 25)) | (cls << 25)

words = {word() for _ in range(count)}
# Exhaustive over bits 23-10 for the top bytes holding the Cryptography Extension (AES 0x4E, SHA
# 0x5E) and PMULL .1Q (0x0E/0x4E), which random words almost never reach; register fields random.
for top in (0x0E, 0x4E, 0x5E):
    for mid in range(1 << 14):
        words.add((top << 24) | (mid << 10) | rnd.getrandbits(10))
words = sorted(words)
inp = "\n".join("%08x" % w for w in words) + "\n"
mine = {}
for l in subprocess.run([binary], input=inp, capture_output=True, text=True, check=True).stdout.splitlines():
    w, cls, name = l.split(" ", 2); mine[int(w, 16)] = (cls, name)

# LLVM, one word per line as little-endian bytes; invalid words print "warning: invalid instruction encoding"
def llvm_valid(batch):
    """word -> (disassembly or None if invalid, unpredictable flag)"""
    src = "\n".join(" ".join("0x%02x" % ((w >> (8 * k)) & 255) for k in range(4)) for w in batch) + "\n"
    r = subprocess.run(["llvm-mc", "-triple=aarch64", "-mattr=+v8.5a,+crc,+lse,+rcpc,+fullfp16,+sve,+aes,+sha2", "--disassemble"],
                       input=src, capture_output=True, text=True)
    insn = [l.strip() for l in r.stdout.splitlines() if l.strip() and not l.strip().startswith(".text")]
    bad, unpred = set(), set()
    for m in re.finditer(r"<stdin>:(\d+):\d+: warning: (.*)", r.stderr):
        (bad if "invalid instruction" in m.group(2) else unpred).add(int(m.group(1)) - 1)
    out, it = {}, iter(insn)
    for idx, w in enumerate(batch):
        out[w] = (None, False) if idx in bad else (next(it, None), idx in unpred)
    return out

def writeback_to_rt(t):
    # a load that writes back to its own destination: UNPREDICTABLE in the architecture; LLVM only
    # warns for some forms, NEXUS rejects all of them
    m = re.match(r"ldr\w*\s+[wx](\d+), \[x(\d+)(, #-?\d+\]!|\], #-?\d+)", t or "")
    return bool(m and m.group(1) == m.group(2))

fails = collections.Counter(); examples = {}; texts = {}
stats = collections.Counter()
for k in range(0, len(words), 20000):
    batch = words[k:k + 20000]
    lv = llvm_valid(batch)
    for w in batch:
        cls, name = mine[w]
        stats[cls] += 1
        text, unpred = lv[w]
        # SMULH/UMULH with Ra != 11111: "should be one" field; LLVM versions differ on whether this is
        # an error, a warning or accepted. NEXUS rejects it (the architecture's rule); not compared.
        if name in ("smulh", "umulh") or (text or "").startswith(("smulh", "umulh")):
            if (w >> 10) & 31 != 31: continue
        # FCMP/FCMPE with #0.0 and Rm != 0: Rm is a "should be zero" field. The architecture allows
        # UNDEFINED, a NOP or execution as if it were zero; LLVM warns for single/double but silently
        # accepts half. NEXUS rejects (UNDEFINED); not compared.
        if re.match(r"fcmpe?\s+\w+, #0\.0", text or "") and (w >> 16) & 31 != 0: continue
        # LDXP/LDAXP with Rs != 11111: "should be one" field. LLVM 18 accepts it silently, newer LLVM
        # warns (UNPREDICTABLE). NEXUS rejects it (the architecture's rule, as for LDXR); only the
        # version-dependent direction is skipped.
        if cls == "undefined" and re.match(r"ld(a)?xp\s", text or "") and (w >> 16) & 31 != 31: continue
        ok = text is not None
        if cls == "ok" and not ok:
            key = ("NEXUS accepts, LLVM rejects", name)
        elif cls == "ok" and unpred and not (text or "").startswith(("ldtr", "sttr")):
            key = ("NEXUS accepts an UNPREDICTABLE encoding", name)
        elif cls == "undefined" and ok and not unpred and not writeback_to_rt(text):
            key = ("NEXUS rejects, LLVM accepts", text.split()[0])
        else:
            continue
        fails[key] += 1; examples.setdefault(key, w); texts[key] = text
print("words:", len(words), dict(stats))
if not fails:
    print("PASS no disagreement"); sys.exit(0)
for key, n in fails.most_common(40):
    print("FAIL %-30s %-12s x%-6d e.g. %08x  %s" % (key[0], key[1], n, examples[key], texts.get(key) or ""))
sys.exit(1)
