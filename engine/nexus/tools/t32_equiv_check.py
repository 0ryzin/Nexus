#!/usr/bin/env python3
# Semantic test of NEXUS T32 execution: every T32 instruction NEXUS implements (all 16-bit ones and a
# random sample of 32-bit ones) is disassembled by LLVM; the text is re-assembled by llvm-mc as A32;
# where that works the pair runs through t32_vs_a32 on identical random states. Instructions whose
# behaviour depends on the instruction set by definition are excluded: anything reading or writing
# the PC (the PC reads as +4 in T32 and +8 in A32; ADR is PC-relative), branches, CBZ/CBNZ, TBB/TBH, IT, SVC, BKPT, UDF.
#   t32_equiv_check.py <a32_dump> <t32_vs_a32> [count32] [seed] [states]
import random, re, subprocess, sys

dump, runner = sys.argv[1], sys.argv[2]
count32 = int(sys.argv[3]) if len(sys.argv) > 3 else 100000
seed = int(sys.argv[4]) if len(sys.argv) > 4 else 1
states = sys.argv[5] if len(sys.argv) > 5 else "40"
sys.argv = [sys.argv[0], dump, "0", str(seed)]  # reuse the libLLVM loader of t32_decode_check.py
src = open(__file__.replace("t32_equiv_check.py", "t32_decode_check.py")).read()
_keep = (count32, seed)
exec(src[:src.index("insns = [")])
count32, seed = _keep
rnd = random.Random(seed)

cands = [h for h in range(0x10000) if (h >> 11) < 0x1D]
wide = set()
while len(wide) < count32:
    i = (rnd.randrange(0xE800, 0x10000) << 16) | rnd.getrandbits(16)
    if rnd.random() < 0.3:  # extra weight on floating point (hw1 111T 11xx, hw2 xxxx 101x)
        i = (i & ~0x0E00) | 0xEC000A00 | ((i >> 28 & 1) << 28)
    elif rnd.random() < 0.2:  # Advanced SIMD: data processing 111U 1111, element/structure load/store 1111 1001 xxx0
        i = (0xEF000000 | (i & 0x10FFFFFF)) if rnd.random() < 0.7 else (0xF9000000 | (i & 0x00EFFFFF))
    wide.add(i)
cands += sorted(wide)
out = subprocess.run([dump, "-t"], input="\n".join("%x" % i for i in cands) + "\n", capture_output=True, text=True, check=True).stdout
ok = [int(l.split()[0], 16) for l in out.splitlines() if l.split()[1] == "ok"]

skip = re.compile(r"^(b|bl|blx|bx|bxj|cbz|cbnz|tbb|tbh|it\w*|svc|bkpt|udf|trap|__brkdiv0|setend|hint|nop|yield|wfe|wfi|sev|sevl|esb|csdb|dbg)(\.[nw])?$|^b[a-z]{2}(\.[nw])?$")
pairs, texts = [], []
for i in ok:
    b = to_bytes(i)
    arr = (ctypes.c_uint8 * len(b))(*b)
    if lib.LLVMDisasmInstruction(dc, arr, len(b), 0x1000, text_buf, 256) != len(b): continue
    t = " ".join(text_buf.value.decode().split())
    mn = t.split()[0]
    if skip.match(mn) or re.search(r"\bpc\b", t) or "pc," in t or mn.startswith("pld") or mn.startswith("pli") or mn.startswith("adr"): continue
    # single-register PUSH/POP: A32 assembles them as STR/LDR (pre/post-indexed), which allow an
    # unaligned SP, while T32 PUSH/POP are STMDB/LDM and need word alignment: not equivalent.
    if mn in ("push", "pop", "push.w", "pop.w") and "," not in t: continue
    pairs.append(i); texts.append(t)

# assemble the texts as A32; map results back by line (error lines are reported by number)
asm = "\n".join(t.replace(".w ", " ").replace(".n ", " ") for t in texts) + "\n"
r = subprocess.run(["llvm-mc", "-triple=armv8a-none-eabi", "-mattr=+crc", "-show-encoding"], input=asm, capture_output=True, text=True)
errs = {int(m.group(1)) - 1 for m in re.finditer(r"<stdin>:(\d+):\d+: error", r.stderr)}
encs = re.findall(r"@ encoding: \[([^\]]*)\]", r.stdout)
good = [k for k in range(len(texts)) if k not in errs]
if len(encs) != len(good): sys.exit("llvm-mc output does not line up (%d encodings for %d lines)" % (len(encs), len(good)))
lines = []
import collections
uncovered = collections.Counter(texts[k].split()[0] for k in errs if k < len(texts))
for k, e in zip(good, encs):
    bs = [int(x, 16) for x in e.split(",")]
    if len(bs) != 4: continue
    a32 = bs[0] | bs[1] << 8 | bs[2] << 16 | bs[3] << 24
    if a32 >> 28 != 0xE: continue  # only unconditional (AL) A32 forms
    lines.append("%x %08x %s" % (pairs[k], a32, texts[k]))
print("no A32 equivalent (not covered here, by mnemonic):", dict(uncovered.most_common(40)))
print("floating-point pairs:", sum(1 for l in lines if l.split()[2].startswith("v")))
print("T32 implemented:", len(ok), " comparable (no PC/branch):", len(pairs), " with an A32 equivalent:", len(lines))
res = subprocess.run([runner, states], input="\n".join(lines) + "\n", capture_output=True, text=True)
mism = [l for l in res.stdout.splitlines() if l.startswith("MISMATCH")]
by = {}
for l in mism:
    mn = l.split()[3]
    by.setdefault(mn, []).append(l)
for mn, ls in sorted(by.items(), key=lambda x: -len(x[1]))[:60]:
    print("%-10s x%-5d %s" % (mn, len(ls), ls[0]))
print(res.stdout.splitlines()[-1])
sys.exit(1 if mism else 0)
