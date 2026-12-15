#!/usr/bin/env python3
# Differential test of NEXUS's AArch32 execution against QEMU's (qemu-arm, user mode), an independent
# implementation of the same architecture. NEXUS has no AArch32 hardware oracle (the arm64 CI
# runners execute AArch64 only), so this is the external reference for 32-bit code.
#
# Random instruction words are classified by NEXUS (a32_dump) and disassembled by LLVM; the ones
# that only read and write registers and flags are kept (no branches or other PC writes, no memory
# access, no system instructions). One program holds many tests. Each test loads a random state
# (R0-R14, APSR.NZCVQ/GE, FPSCR, D0-D31) from a table, executes the instruction, and stores the
# resulting state to an output table; the program then writes the output table with write(2) and
# exits. The identical image runs under qemu-arm (as a static Linux executable) and on the NEXUS
# interpreter (tools/a32_flat_run, which supplies the same two system calls); outputs must match.
#   a32_qemu_check.py <a32_dump> <a32_flat_run> <qemu-arm | none> [count] [seed]
# With "none" only the NEXUS side runs (a check of the harness where QEMU is not installed).
import random, re, struct, subprocess, sys, tempfile, os, collections

dump, runner, qemu = sys.argv[1], sys.argv[2], sys.argv[3]
count = int(sys.argv[4]) if len(sys.argv) > 4 else 3000
seed = int(sys.argv[5]) if len(sys.argv) > 5 else 1
rnd = random.Random(seed)

def word():
    w = rnd.getrandbits(32)
    r = rnd.random()
    w = (w & 0x0FFFFFFF) | (rnd.randrange(15) << 28)                      # a valid condition
    if r < 0.25:   # VFP data processing (coprocessors 10/11, CDP space)
        w = (w & ~0x0F000E10) | 0x0E000A00 | (rnd.randrange(2) << 8)
    elif r < 0.45: # Advanced SIMD data processing 1111 001x
        w = 0xF2000000 | (w & 0x01FFFFFF)
    elif r < 0.50: # Armv8 unconditional VFP (VSEL, VMAXNM, VRINT*, VCVT*)
        w = (w & 0x00FFFFFF & ~0xE00) | 0xFE000A00
    elif r < 0.75: # data processing and multiplies (bits 27:26 = 00)
        w &= ~0x0C000000
    else:          # media instructions (011x xxx1) and the rest
        w = (w & ~0x0E000010) | 0x06000010
    return w

# ---- candidates: NEXUS implements them, LLVM agrees they are valid, they touch registers only
cands = sorted({word() for _ in range(count * 40)})
mine = {}
out = subprocess.run([dump], input="\n".join("%08x" % w for w in cands) + "\n", capture_output=True, text=True, check=True).stdout
for l in out.splitlines():
    w, cls, name = l.split(" ", 2)
    mine[int(w, 16)] = (cls, name)
cands = [w for w in cands if mine[w][0] == "ok"]

def llvm_text(batch):
    src = "\n".join(" ".join("0x%02x" % ((w >> (8 * k)) & 255) for k in range(4)) for w in batch) + "\n"
    r = subprocess.run(["llvm-mc", "-triple=armv8a-none-eabi", "-mattr=+crc,+crypto", "--disassemble"], input=src, capture_output=True, text=True)
    insn = [l.strip() for l in r.stdout.splitlines() if l.strip() and not l.strip().startswith(".text")]
    bad, unpred = set(), set()
    for m in re.finditer(r"<stdin>:(\d+):\d+: warning: (.*)", r.stderr):
        (bad if "invalid instruction" in m.group(2) else unpred).add(int(m.group(1)) - 1)
    # every accepted word must have produced exactly one line, or the texts would be misaligned
    assert len(insn) == len(batch) - len(bad), "LLVM output does not line up with the input"
    res, it = {}, iter(insn)
    for i, w in enumerate(batch):
        t = None if i in bad else next(it, None)
        res[w] = None if i in unpred else t  # UNPREDICTABLE encodings are not compared
    return res

EXCLUDE = re.compile(r"^(b|bl|bx|blx|bxj|ldr|str|ldm|stm|push|pop|vld|vst|vpush|vpop|svc|bkpt|udf|hvc|smc|srs|rfe|mrs|msr|cps|setend|"
                     r"clrex|ldrex|strex|lda|stl|pld|pli|dmb|dsb|isb|sev|wfe|wfi|yield|hint|nop|mcr|mrc|mrrc|mcrr|cdp|ldc|stc|vmrs|vmsr|"
                     r"swp|esb|csdb|ssbb|pssbb|dbg|eret|sb|tt)")
texts = {}
for k in range(0, len(cands), 20000):
    texts.update(llvm_text(cands[k:k + 20000]))
def usable(w):
    t = texts.get(w)
    if not t: return False
    mn = t.split()[0]
    base = re.sub(r"(eq|ne|hs|cs|lo|cc|mi|pl|vs|vc|hi|ls|ge|lt|gt|le|al)?(\.[a-z0-9.]+)?$", "", mn)
    if EXCLUDE.match(mn) or EXCLUDE.match(base): return False
    ops = t[len(mn):]
    if re.search(r"\bpc\b", ops): return False  # reads or writes the PC
    return True
tests = [w for w in cands if usable(w)]
rnd.shuffle(tests)
tests = tests[:count]
STATES = 3  # each instruction runs on this many random states
tests = [w for w in tests for _ in range(STATES)]

# ---- random states
SPECIAL64 = [0, 1 << 63, 0x3FF0000000000000, 0xBFF0000000000000, 0x7FF0000000000000, 0xFFF0000000000000,
             0x7FF8000000000000, 0x7FF0000000000001, 0x000FFFFFFFFFFFFF, 0x0010000000000000, 0x7FEFFFFFFFFFFFFF,
             0x41E0000000000000, 0xC1E0000000200000]
SPECIAL32 = [0, 0x80000000, 0x3F800000, 0xBF800000, 0x7F800000, 0xFF800000, 0x7FC00000, 0x7F800001, 0x00000001,
             0x807FFFFF, 0x00800000, 0x7F7FFFFF, 0x4F000000, 0xCF000001, 0x3F000000]
NAN64 = [0x7FF8000000000000, 0x7FF0000000000001, 0xFFF4000000000000, 0x7FFFFFFFFFFFFFFF]
NAN32 = [0x7FC00000, 0x7F800001, 0xFFA00000, 0x7FFFFFFF]
def rand_d():
    r = rnd.random()
    if r < 0.08: return rnd.choice(NAN64)
    if r < 0.12: return rnd.choice(NAN32) | (rnd.choice(NAN32) << 32)
    if r < 0.25: return rnd.choice(SPECIAL64)
    if r < 0.35: return rnd.choice(SPECIAL32) | (rnd.choice(SPECIAL32) << 32)
    if r < 0.5:  # ordinary floats
        return struct.unpack("<Q", struct.pack("<ff", rnd.uniform(-1000, 1000), rnd.uniform(-4, 4)))[0]
    if r < 0.6: return struct.unpack("<Q", struct.pack("<d", rnd.uniform(-1e6, 1e6)))[0]
    return rnd.getrandbits(64)
def rand_r():
    r = rnd.random()
    if r < 0.25: return rnd.choice([0, 1, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 0x8000, 0xFFFF, 0x7FFF, 0x80, 0xFF, 0x7F,
                                     0x7F7F7F7F, 0x80808080, 0xFFFF8000, 0x00007FFF, 0x80007FFF])
    if r < 0.35: return rnd.randrange(64)
    return rnd.getrandbits(32)
def rand_state():
    d = [rand_d() for _ in range(32)]
    # FPSCR: NZCV, QC, AHP, DN, FZ, RMode, cumulative IDC/IXC/UFC/OFC/DZC/IOC (Len/Stride 0)
    fpscr = rnd.getrandbits(32) & 0xFFC0009F & ~(0x37 << 16)
    apsr = (rnd.getrandbits(5) << 27) | (rnd.getrandbits(4) << 16)
    r = [rand_r() for _ in range(15)]
    return struct.pack("<32Q", *d) + struct.pack("<II", fpscr, apsr) + struct.pack("<15I", *r)
IN_SIZE = 256 + 8 + 60
OUT_SIZE = 14 * 4 + 12 + 256

# ---- the program
CODE = 0x10000
asm = [".syntax unified", ".arm", ".text", ".globl _start", "_start:"]
for i, w in enumerate(tests):
    asm += ["movw r0, #:lower16:in_%d" % i, "movt r0, #:upper16:in_%d" % i,
            "vldmia r0!, {d0-d15}", "vldmia r0!, {d16-d31}",
            "ldr r1, [r0], #4", "vmsr fpscr, r1", "ldr r1, [r0], #4", "msr APSR_nzcvqg, r1",
            "ldm r0, {r0-r14}",
            ".inst 0x%08x" % w,
            "mcr p15, 0, r0, c13, c0, 2",
            "movw r0, #:lower16:out_%d" % i, "movt r0, #:upper16:out_%d" % i,
            "stm r0, {r1-r14}",
            "mrs r1, APSR", "str r1, [r0, #56]", "vmrs r1, fpscr", "str r1, [r0, #60]",
            "mrc p15, 0, r1, c13, c0, 2", "str r1, [r0, #64]", "add r0, r0, #68",
            "vstmia r0!, {d0-d15}", "vstmia r0, {d16-d31}"]
asm += ["movw r1, #:lower16:out_0", "movt r1, #:upper16:out_0", "mov r0, #1",
        "movw r2, #%d" % (OUT_SIZE * len(tests) & 0xFFFF), "movt r2, #%d" % (OUT_SIZE * len(tests) >> 16),
        "mov r7, #4", "svc #0", "mov r0, #0", "mov r7, #1", "svc #0", ".data", ".balign 8"]
for i, w in enumerate(tests):
    # each test's state depends only on the seed, the word and which of its runs this is
    rnd = random.Random((seed * 0x100000000 + w) * 8 + i % STATES)
    asm += ["in_%d:" % i, ".byte " + ",".join(str(b) for b in rand_state())]
for i in range(len(tests)):
    asm += ["out_%d:" % i, ".space %d" % OUT_SIZE]

with tempfile.TemporaryDirectory() as d:
    s, o, elf, img = (os.path.join(d, n) for n in ("t.s", "t.o", "t.elf", "t.bin"))
    open(s, "w").write("\n".join(asm) + "\n")
    subprocess.run(["llvm-mc", "-triple=armv8a-linux-gnueabihf", "-mattr=+crc,+crypto", "-filetype=obj", s, "-o", o], check=True)
    # page-aligned segments (QEMU maps them from the file); the flat image starts at CODE and
    # objcopy fills the gap before .data with zeros, so both see the same bytes at the same addresses
    subprocess.run(["ld.lld", "-static", "-z", "max-page-size=4096", "--image-base=0x%x" % (CODE - 0x1000), "-Ttext=0x%x" % CODE, "-e", "_start", o, "-o", elf], check=True)
    subprocess.run(["llvm-objcopy", "-O", "binary", elf, img], check=True)
    n = subprocess.run([runner, img, "%x" % CODE, "%x" % CODE, "0"], capture_output=True)
    if qemu == "none":
        ok = n.returncode == 0 and len(n.stdout) == OUT_SIZE * len(tests)
        print("NEXUS only (no QEMU): %d runs, %s" % (len(tests), "ran" if ok else "FAILED: %s" % n.stderr.decode()[:300]))
        sys.exit(0 if ok else 1)
    q = subprocess.run([qemu, "-cpu", "max", elf], capture_output=True)
    if q.returncode != 0:
        print("qemu failed:", q.returncode, q.stderr.decode()[:500]); sys.exit(2)
    if n.returncode != 0:
        print("NEXUS failed:", n.returncode, n.stderr.decode()[:500]); sys.exit(1)
    qo, no = q.stdout, n.stdout
    if len(qo) != OUT_SIZE * len(tests) or len(no) != len(qo):
        print("output sizes differ: qemu %d NEXUS %d expected %d" % (len(qo), len(no), OUT_SIZE * len(tests))); sys.exit(1)

names = ["r%d" % k for k in range(1, 15)] + ["APSR", "FPSCR", "r0"] + ["d%d" % k for k in range(32)]
def fields(b):
    return list(struct.unpack("<17I", b[:68])) + list(struct.unpack("<32Q", b[68:]))
fails = collections.Counter(); ex = {}
for i, w in enumerate(tests):
    a, b = fields(qo[i * OUT_SIZE:(i + 1) * OUT_SIZE]), fields(no[i * OUT_SIZE:(i + 1) * OUT_SIZE])
    if a != b:
        diff = [(names[k], a[k], b[k]) for k in range(len(a)) if a[k] != b[k]]
        mn = texts[w].split()[0]
        fails[mn] += 1
        ex.setdefault(mn, (w, texts[w], diff[:4]))
print("AArch32 vs QEMU: %d runs of %d instructions (%d distinct mnemonics)" % (len(tests), len(tests) // STATES, len({texts[w].split()[0] for w in tests})))
if not fails:
    print("PASS no difference"); sys.exit(0)
for mn, n in fails.most_common(60):
    w, t, diff = ex[mn]
    print("FAIL %-12s x%-4d e.g. %08x %-40s %s" % (mn, n, w, t, "; ".join("%s qemu %x nexus %x" % d for d in diff)))
sys.exit(1)
