#!/usr/bin/env python3
# Differential test of NEXUS's Maxwell instruction decoder against envytools' envydis (MIT), an
# independent disassembler used here only as a reference (it is built for the test, never linked
# into NEXUS; see docs/stage2/SHADERS.md).
#
# Random 64-bit words (biased towards the opcode map's top bits) are decoded by both. Checked:
#  * identity: the same instruction, or both reject the word;
#  * operands of the common two-source forms (register / constant buffer / immediate): destination,
#    first source and the second operand as envydis prints it.
#   shader_decode_check.py <shader_dump> <envydis> [count] [seed]
import collections, random, re, subprocess, sys

dump, envydis = sys.argv[1], sys.argv[2]
count = int(sys.argv[3]) if len(sys.argv) > 3 else 100000
seed = int(sys.argv[4]) if len(sys.argv) > 4 else 1
rnd = random.Random(seed)

# The top 16 bits NEXUS's table knows, to bias the words towards real instructions.
TWO_SOURCE = {"FADD", "FMUL", "FMNMX", "DADD", "DMUL", "DMNMX", "IADD", "IMUL", "IMNMX", "SHL", "SHR", "BFE", "SEL", "POPC",
              "FLO", "MOV", "RRO", "F2F", "F2I", "I2F", "I2I", "ISCADD"}
FLOAT_IMM = {"FADD", "FMUL", "FMNMX", "F2F", "F2I", "RRO", "DADD", "DMUL", "DMNMX"}  # immediates printed as the encoded top bits
table = [l.split() for l in subprocess.run([dump], input="\n".join("%016x" % (t << 48) for t in range(0x10000)) + "\n",
         capture_output=True, text=True, check=True).stdout.splitlines()]
tops = [int(f[0][:4], 16) for f in table if f[1] != "INVALID"]
two = [int(f[0][:4], 16) for f in table if f[1] in TWO_SOURCE]
words = []
for _ in range(count):
    w = rnd.getrandbits(64)
    x = rnd.random()
    if x < 0.55:
        w = (rnd.choice(tops) << 48) | (w & 0xFFFFFFFFFFFF)
    elif x < 0.9:  # two-source forms with the modifier bits envydis rejects cleared
        w = (rnd.choice(two) << 48) | (w & 0x00007FFFFFFFFFFF)
    words.append(w)

mine = {}
out = subprocess.run([dump], input="\n".join("%016x" % w for w in words) + "\n", capture_output=True, text=True, check=True).stdout
for l in out.splitlines():
    f = l.split()
    d = dict(kv.split("=", 1) for kv in f[3:])
    mine[int(f[0], 16)] = (f[1], f[2], d)

SCHED = 0x001FFC00FD4007EF
def envy(batch):
    seq = []
    for k in range(0, len(batch), 3):
        seq.append(SCHED)
        seq += batch[k:k + 3]
    while len(seq) % 4: seq.append(0x50B0000000070F00)  # NOP padding
    # GM20B is SM 5.3: SM 5.2 plus the half-precision instructions envydis files under SM 6.0
    r = subprocess.run([envydis, "-m", "gm107", "-V", "sm52", "-F", "sm60op", "-n", "-W"], input=" ".join("0x%016x" % w for w in seq), capture_output=True, text=True)
    res, i = {}, 0
    lines = [l for l in r.stdout.splitlines() if l.strip()]
    for idx, l in enumerate(lines):
        if idx % 4 == 0: continue
        m = re.match(r"\s*([0-9a-f]+): ([0-9a-f]{8}) ([0-9a-f]{8})\s+(.*)$", l)
        w = int(m.group(3) + m.group(2), 16)
        res[w] = m.group(4)
        addrs[w] = int(m.group(1), 16)
    return res

texts, addrs = {}, {}
for k in range(0, len(words), 30000):
    texts.update(envy(words[k:k + 30000]))

def envy_name(t):
    toks = t.split()
    if toks[0] == "not": toks = toks[2:]
    elif toks[0].startswith("$p") or toks[0] == "never": toks = toks[1:]
    return toks[0]

# NEXUS name -> envydis name
ALIAS = {"S2R": "mov", "ALD": "ld", "AST": "st", "LDC": "ld", "LDL": "ld", "LDS": "ld", "STL": "st", "STS": "st",
         "ATOM.CAS": "atom", "ATOMS.CAS": "atoms", "LEA.HI": "lea", "SHF.L": "shf", "SHF.R": "shf"}
def nexus_as_envy(n):
    if n in ALIAS: return ALIAS[n]
    return n.lower().replace(".b", "")

BRANCH = {"BRA", "BRX", "SSY", "PBK", "PCNT", "CAL", "PRET", "PLONGJMP"}

def norm(op):
    # envydis prints RZ as 0x0 in some forms and constant-buffer offsets as signed 64-bit values;
    # the hardware offset field is an unsigned 16-bit byte offset
    if op == "0x0": return "0"
    m = re.match(r"c(\d+)\[0x([0-9a-f]+)\]$", op)
    if m: return "c%s[0x%x]" % (m.group(1), int(m.group(2), 16) & 0xFFFF)
    return op

def operands(t):
    # registers ($rN, with RZ printed as 0), constant-buffer references and immediates, in order
    body = t.split("[unknown")[0]
    return re.findall(r"\$r\d+|c\d+\[[^\]]*\]|-?0x[0-9a-f]+|(?<![\w$])0(?![\w])", body)

stats = collections.Counter()
bad = collections.Counter(); ex = {}
for w in words:
    t = texts.get(w)
    n, form, d = mine[w]
    envy_invalid = t is None or t.startswith("???")
    if envy_invalid or n == "INVALID":
        if envy_invalid and n == "INVALID": stats["both invalid"] += 1
        else:
            k = ("identity", n, "???" if envy_invalid else envy_name(t)); bad[k] += 1; ex.setdefault(k, "%016x %s" % (w, t))
        continue
    en = envy_name(t)
    if nexus_as_envy(n) != en:
        k = ("identity", n, en); bad[k] += 1; ex.setdefault(k, "%016x %s" % (w, t)); continue
    # envydis prints the operands, then any bits it expects to be zero as "[unknown: ...]"; a "???" in
    # the operands means it could not print one, and the word is counted but not compared
    stats["same instruction" + (", envydis flags reserved bits" if "[unknown" in t else "")] += 1
    if "???" in t.split("[unknown")[0]:
        continue
    if n in BRANCH and form == "none":
        tm = re.search(r"\b(?:bra|ssy|pbk|pcnt|cal|pret|plongjmp|brx)\b.*?(-?0x[0-9a-f]+)", t.split("[unknown")[0])
        if n == "BRX":
            pass  # register-indirect: the printed value is an offset added to a register
        elif tm:
            tgt = int(tm.group(1), 16) & 0xFFFFFFFFFFFFFFFF
            exp = (addrs[w] + 8 + int(d["br"])) & 0xFFFFFFFFFFFFFFFF
            if tgt == exp or tgt & 0xFFFFFFFF == exp & 0xFFFFFFFF: stats["branch targets match"] += 1
            else:
                k = ("branch", n, form); bad[k] += 1; ex.setdefault(k, "%016x @%x %s | nexus br=%s" % (w, addrs[w], t, d["br"]))
    if n in TWO_SOURCE and form in ("reg", "cbuf", "imm"):
        ops = operands(t)
        ops = [norm(o) for o in ops[:-1]] + ops[-1:] if form == "imm" else [norm(o) for o in ops]
        exp_b = {"reg": "$r%s" % d["rb"],
                 "cbuf": "c%d[0x%x]" % (int(d["cb"].split(":")[0]), int(d["cb"].split(":")[1])),
                 "imm": None}[form]
        rd = "$r%s" % d["rd"] if d["rd"] != "255" else "0"
        ra = "$r%s" % d["ra"] if d["ra"] != "255" else "0"
        if exp_b and exp_b.startswith("$r") and d["rb"] == "255": exp_b = "0"
        one_source = n in ("POPC", "FLO", "MOV", "RRO", "F2F", "F2I", "I2F", "I2I")
        got = ops[:2] if one_source else ops[:3]
        want = [rd] + ([] if one_source else [ra]) + ([exp_b] if exp_b else [])
        if form == "imm":
            got = ops[:len(want) + 1]
            if len(got) < len(want) + 1 or not re.match(r"-?0x[0-9a-f]+$|0$", got[-1]): ok = False
            else:
                v = int(got[-1], 16) if not got[-1].startswith("-") else -int(got[-1][1:], 16)
                imm = int(d["imm"], 16)
                if n in FLOAT_IMM: exp = (imm & 0xFFFFF) << (44 if n.startswith("D") else 12)
                else: exp = imm - (1 << 32) if imm & 0x80000000 else imm
                ok = got[:-1] == want and (v == exp or v & 0xFFFFFFFF == exp & 0xFFFFFFFF)
        else:
            ok = got == want
        if ok: stats["operands match"] += 1
        else:
            k = ("operands", n, form); bad[k] += 1; ex.setdefault(k, "%016x %s | nexus %s %s" % (w, t, n, d))

print("Maxwell decoder vs envydis:", dict(stats))
if not bad:
    print("PASS"); sys.exit(0)
for k, v in bad.most_common(60):
    print("FAIL", k, v, ex[k][:220])
sys.exit(1)
