#!/usr/bin/env python3
# Differential test of the NEXUS T32 decoder (A32Interpreter::ClassifyThumb) against LLVM's ARMv8-A
# Thumb disassembler, an independent implementation of the T32 encoding tables.
#   t32_decode_check.py <a32_dump binary> [count32] [seed]
# Every 16-bit encoding is checked (exhaustively, except IT, whose effect on the following
# instructions is covered by the program tests), plus `count32` random 32-bit encodings.
#
# LLVM is used in two ways. Its C API (libLLVM, LLVMDisasmInstruction) decodes each instruction on
# its own, which says whether LLVM accepts it: llvm-mc cannot do that for T32 because it decodes one
# byte stream and resynchronises unpredictably after an invalid 32-bit encoding. The accepted
# instructions are then run through llvm-mc, whose stream stays aligned, to get the text and the
# "potentially undefined" (UNPREDICTABLE) warnings. The comparison rules are those of
# a32_decode_check.py: an implemented instruction must be accepted by LLVM, an UNDEFINED one must be
# rejected or flagged, unsupported ones (VFP / Advanced SIMD / coprocessor for now, system forms) are
# counted, and UNPREDICTABLE encodings LLVM accepts silently are counted by mnemonic for review.
import collections, ctypes, glob, random, re, subprocess, sys

binary = sys.argv[1]
count32 = int(sys.argv[2]) if len(sys.argv) > 2 else 200000
seed = int(sys.argv[3]) if len(sys.argv) > 3 else 1
rnd = random.Random(seed)

def load_llvm():
    cands = sorted(glob.glob("/usr/lib/llvm-*/lib/libLLVM.so*") + glob.glob("/usr/lib/*/libLLVM*.so*") +
                   glob.glob("/usr/local/lib/libLLVM*.so*") + glob.glob("/opt/homebrew/opt/llvm/lib/libLLVM.dylib") +
                   glob.glob("C:/Program Files/LLVM/bin/LLVM-C.dll"))
    # prefer the libLLVM of the same major version as llvm-mc, so both halves of the check agree
    try:
        major = re.search(r"version (\d+)", subprocess.run(["llvm-mc", "--version"], capture_output=True, text=True).stdout).group(1)
        cands.sort(key=lambda c: ("llvm-%s/" % major in c or "LLVM-%s." % major in c or ".so.%s" % major in c))
    except (OSError, AttributeError):
        pass
    for c in reversed(cands):
        try:
            lib = ctypes.CDLL(c)
            for f in ("LLVMInitializeARMTargetInfo", "LLVMInitializeARMTargetMC", "LLVMInitializeARMDisassembler"):
                getattr(lib, f)()
            return lib
        except (OSError, AttributeError):
            continue
    print("SKIP: libLLVM with the ARM target not found (needed for per-instruction T32 decoding)")
    sys.exit(77)

lib = load_llvm()
lib.LLVMCreateDisasmCPUFeatures.restype = ctypes.c_void_p
lib.LLVMCreateDisasmCPUFeatures.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p]
lib.LLVMDisasmInstruction.restype = ctypes.c_size_t
lib.LLVMDisasmInstruction.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_uint8), ctypes.c_uint64, ctypes.c_uint64, ctypes.c_char_p, ctypes.c_size_t]
dc = lib.LLVMCreateDisasmCPUFeatures(b"thumbv8a-none-eabi", b"", b"+crc", None, 0, None, None)
if not dc: sys.exit("LLVMCreateDisasm failed")
text_buf = ctypes.create_string_buffer(256)

def to_bytes(i):
    hws = [i >> 16, i & 0xFFFF] if i > 0xFFFF else [i]
    return bytes(b for hw in hws for b in (hw & 255, hw >> 8))

def accepted(i):
    b = to_bytes(i)
    arr = (ctypes.c_uint8 * len(b))(*b)
    return lib.LLVMDisasmInstruction(dc, arr, len(b), 0x1000, text_buf, 256) == len(b)

def is_it(i): return i <= 0xFFFF and (i & 0xFF00) == 0xBF00 and (i & 0xF) != 0

insns = [h for h in range(0x10000) if (h >> 11) < 0x1D and not is_it(h)]
wide = set()
while len(wide) < count32:
    i = (rnd.randrange(0xE800, 0x10000) << 16) | rnd.getrandbits(16)
    if rnd.random() < 0.15:  # extra weight on floating point: hw1 111T 11xx, hw2 xxxx 101x
        i = (i & ~0x0E00) | 0xEC000A00 | ((i >> 28 & 1) << 28)
    elif rnd.random() < 0.2:  # Advanced SIMD: data processing 111U 1111, element/structure load/store 1111 1001 xxx0
        i = (0xEF000000 | (i & 0x10FFFFFF)) if rnd.random() < 0.7 else (0xF9000000 | (i & 0x00EFFFFF))
    wide.add(i)
insns += sorted(wide)

mine = {}
out = subprocess.run([binary, "-t"], input="\n".join("%x" % i for i in insns) + "\n", capture_output=True, text=True, check=True).stdout
for l in out.splitlines():
    w, cls, name = l.split(" ", 2)
    mine[int(w, 16)] = (cls, name)

acc = [i for i in insns if accepted(i)]
lv = {i: (None, False) for i in insns}
for k in range(0, len(acc), 20000):
    batch = acc[k:k + 20000]
    src = "\n".join(" ".join("0x%02x" % b for b in to_bytes(i)) for i in batch) + "\n"
    r = subprocess.run(["llvm-mc", "-triple=thumbv8a-none-eabi", "-mattr=+crc", "--disassemble"], input=src, capture_output=True, text=True)
    text = [l.strip() for l in r.stdout.splitlines() if l.strip() and not l.strip().startswith(".text")]
    bad, unpred = set(), set()
    for m in re.finditer(r"<stdin>:(\d+):\d+: warning: (.*)", r.stderr):
        (bad if "invalid instruction" in m.group(2) else unpred).add(int(m.group(1)) - 1)
    if bad or len(text) != len(batch):
        sys.exit("llvm-mc stream lost alignment (%d invalid, %d of %d decoded): cannot compare" % (len(bad), len(text), len(batch)))
    for j, i in enumerate(batch):
        lv[i] = (text[j], j in unpred)

def fmt(i): return "%04x %04x" % (i >> 16, i & 0xFFFF) if i > 0xFFFF else "%04x" % i

fails = collections.Counter(); ex = {}; texts = {}; stats = collections.Counter(); lenient = collections.Counter()
for i in insns:
    cls, name = mine[i]
    stats[cls] += 1
    text, unpred = lv[i]
    ok = text is not None
    mn = (text or "").split()[0] if text else ""
    # UDF (16-bit and 32-bit permanently undefined): NEXUS reports its effect, "undefined"
    # (LLVM prints the UDF #imm8 values the toolchains use as "trap" and "__brkdiv0".)
    if cls == "undefined" and (mn.startswith("udf") or mn in ("trap", "__brkdiv0")): continue
    # The Arm ARM lists LDRSH-shaped encodings with Rt = PC in the non-writeback forms as unallocated
    # memory hints to be treated as NOP (A6.3.8); LLVM rejects them.
    if cls == "ok" and name == "nop" and i > 0xFFFF and ((i >> 16) & 0xFF70) == 0xF930 and (i & 0xF000) == 0xF000: continue
    if cls == "ok" and not ok: key = ("NEXUS accepts, LLVM rejects", name)
    elif cls == "ok" and unpred: key = ("NEXUS accepts an UNPREDICTABLE encoding", name)
    elif cls == "undefined" and ok and not unpred: key = ("NEXUS rejects (UNDEFINED), LLVM accepts", mn)
    elif cls == "unpredictable" and ok and not unpred:
        lenient[mn.split(".")[0]] += 1
        continue
    else: continue
    fails[key] += 1
    if key not in ex: ex[key] = i; texts[key] = text
print("instructions:", len(insns), "(16-bit exhaustive + %d 32-bit)" % count32, dict(stats))
print("UNPREDICTABLE encodings NEXUS rejects and LLVM accepts without a warning (by mnemonic, for review):",
      dict(lenient.most_common(30)))
if not fails:
    print("PASS no disagreement"); sys.exit(0)
for key, n in fails.most_common(80):
    print("FAIL %-40s %-10s x%-6d e.g. %-10s %s" % (key[0], key[1], n, fmt(ex[key]), texts.get(key) or ""))
sys.exit(1)
