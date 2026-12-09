#!/usr/bin/env python3
# Independent oracle for the T32 data-processing forms that have no A32 equivalent (so
# t32_equiv_check.py cannot cover them): modified immediates (ThumbExpandImm constants, including
# the replicated patterns and their carry rule), ORN/ORNS, ADDW/SUBW, and the 16-bit flag-setting
# forms. The constant is built here from the Arm ARM's description of ThumbExpandImm and handed to
# llvm-mc as a value, so the encoding is LLVM's and the expected result is this file's.
# Output lines (tests/test_a32.cpp, "t" prefix = T32):
#   t insn r1 r2 r3 r0in flags_in -> r0 r1out flags_out
#   t32_oracle.py <count per form> <seed>
import os, random, re, subprocess, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from a32_oracle import M32, add_c, shift_c, flags_unpack, flags_pack, dp, values  # noqa: E402

def expand_imm(rnd):
    """A random ThumbExpandImm constant and whether it changes C (rotated form: C = bit 31)."""
    k = rnd.randrange(5)
    b = rnd.randrange(1, 256)
    if k == 0: return rnd.randrange(256), False               # 000000XY
    if k == 1: return (b << 16) | b, False                    # 00XY00XY
    if k == 2: return (b << 24) | (b << 8), False             # XY00XY00
    if k == 3: return b * 0x01010101, False                   # XYXYXYXY
    unrot = 0x80 | rnd.randrange(128)                         # 1bcdefgh rotated right by 8..31
    r = rnd.randrange(8, 32)
    return ((unrot >> r) | (unrot << (32 - r))) & M32, True

lines = []  # (asm, expected fn)

def main():
    count, seed = int(sys.argv[1]), int(sys.argv[2])
    rnd = random.Random(seed)
    vecs = []
    def emit(asm, fn):
        r1, r2, r3, r0 = values(rnd), values(rnd), values(rnd), values(rnd)
        fl = (rnd.getrandbits(5) << 27) | (rnd.getrandbits(4) << 16)
        vecs.append((asm, (r1, r2, r3, r0, fl), fn(r1, r2, r3, r0, fl)))
    for _ in range(count):
        # data processing, modified immediate (and the test/move forms)
        for op in ("and", "bic", "orr", "orn", "eor", "add", "adc", "sbc", "sub", "rsb"):
            for S in ("", "s"):
                imm, rot = expand_imm(rnd)
                def f(r1, r2, r3, r0, fl, op=op, S=S, imm=imm, rot=rot):
                    cin = (fl >> 29) & 1
                    sc = (imm >> 31) if rot else cin
                    if op == "orn": r, f2 = dp("orr", r1, ~imm & M32, sc, fl, S == "s")
                    else: r, f2 = dp(op, r1, imm, sc, fl, S == "s")
                    return r, r1, f2
                emit("%s%s r0, r1, #0x%x" % (op, S, imm), f)
        for op, real in (("tst", "and"), ("teq", "eor"), ("cmn", "add"), ("cmp", "sub")):
            imm, rot = expand_imm(rnd)
            def f(r1, r2, r3, r0, fl, real=real, imm=imm, rot=rot):
                sc = (imm >> 31) if rot else (fl >> 29) & 1
                _, f2 = dp(real, r1, imm, sc, fl, True)
                return r0, r1, f2
            emit("%s.w r1, #0x%x" % (op, imm), f)
        for op in ("mov", "mvn"):
            for S in ("", "s"):
                imm, rot = expand_imm(rnd)
                def f(r1, r2, r3, r0, fl, op=op, S=S, imm=imm, rot=rot):
                    n, z, c, v, q, ge = flags_unpack(fl)
                    r = imm if op == "mov" else ~imm & M32
                    if S: n, z, c = r >> 31, int(r == 0), ((imm >> 31) if rot else c)
                    return r, r1, flags_pack(n, z, c, v, q, ge)
                emit("%s%s.w r0, #0x%x" % (op, S, imm), f)
        # ORN / ORNS (register), with every shift type
        for S in ("", "s"):
            typ = rnd.choice(["lsl", "lsr", "asr", "ror", "rrx"])
            amt = 0 if typ == "rrx" else rnd.randrange(1, 32 if typ in ("lsl", "ror") else 33)
            sh = ", rrx" if typ == "rrx" else ", %s #%d" % (typ, amt)
            def f(r1, r2, r3, r0, fl, S=S, typ=typ, amt=amt):
                cin = (fl >> 29) & 1
                if typ == "rrx": b, sc = ((r2 >> 1) | (cin << 31)) & M32, r2 & 1
                else: b, sc = shift_c(r2, typ, amt, cin)
                r, f2 = dp("orr", r1, ~b & M32, sc, fl, S == "s")
                return r, r1, f2
            emit("orn%s r0, r1, r2%s" % (S, sh), f)
        # ADDW / SUBW (12-bit plain immediate, never sets flags)
        for op in ("addw", "subw"):
            imm = rnd.randrange(4096)
            emit("%s r0, r1, #%d" % (op, imm), lambda r1, r2, r3, r0, fl, op=op, imm=imm: (((r1 + imm) if op == "addw" else (r1 - imm)) & M32, r1, fl))
        # 16-bit forms: flag setting outside IT
        imm8 = rnd.randrange(256)
        emit("adds r1, #%d" % imm8, lambda r1, r2, r3, r0, fl, imm8=imm8: (r0,) + dp("add", r1, imm8, 0, fl, True))
        emit("subs r1, #%d" % imm8, lambda r1, r2, r3, r0, fl, imm8=imm8: (r0,) + dp("sub", r1, imm8, 0, fl, True))
        imm3 = rnd.randrange(8)
        emit("adds r0, r1, #%d" % imm3, lambda r1, r2, r3, r0, fl, imm3=imm3: (lambda r, f2: (r, r1, f2))(*dp("add", r1, imm3, 0, fl, True)))
        for op, mn in (("and", "ands"), ("eor", "eors"), ("orr", "orrs"), ("bic", "bics"), ("adc", "adcs"), ("sbc", "sbcs")):
            emit("%s r1, r2" % mn, lambda r1, r2, r3, r0, fl, op=op: (r0,) + dp(op, r1, r2, (fl >> 29) & 1, fl, True))
        emit("rsbs r0, r1, #0", lambda r1, r2, r3, r0, fl: (lambda r, f2: (r, r1, f2))(*dp("rsb", r1, 0, 0, fl, True)))
        emit("mvns r0, r1", lambda r1, r2, r3, r0, fl: (lambda r, f2: (r, r1, f2))(*dp("orr", 0, ~r1 & M32, (fl >> 29) & 1, fl, True)))
        emit("cmp r1, r2", lambda r1, r2, r3, r0, fl: (r0, r1, dp("sub", r1, r2, 0, fl, True)[1]))
        emit("cmn r1, r2", lambda r1, r2, r3, r0, fl: (r0, r1, dp("add", r1, r2, 0, fl, True)[1]))
        emit("tst r1, r2", lambda r1, r2, r3, r0, fl: (r0, r1, dp("and", r1, r2, (fl >> 29) & 1, fl, True)[1]))
        amt = rnd.randrange(1, 32)
        emit("lsls r0, r1, #%d" % amt, lambda r1, r2, r3, r0, fl, amt=amt: (lambda b, sc: (lambda r, f2: (r, r1, f2))(*dp("orr", 0, b, sc, fl, True)))(*shift_c(r1, "lsl", amt, (fl >> 29) & 1)))
        for typ, mn in (("lsl", "lsls"), ("lsr", "lsrs"), ("asr", "asrs"), ("ror", "rors")):
            # register-controlled shift: amount from the bottom byte of r2
            def f(r1, r2, r3, r0, fl, typ=typ):
                cin = (fl >> 29) & 1
                amt = r2 & 0xFF
                if typ == "ror":
                    if amt == 0: b, sc = r1, cin
                    else:
                        b = ((r1 >> (amt % 32)) | (r1 << (32 - amt % 32))) & M32 if amt % 32 else r1
                        sc = b >> 31
                else: b, sc = shift_c(r1, typ, amt, cin)
                n, z, c, v, q, ge = flags_unpack(fl)
                return r0, b, flags_pack(b >> 31, int(b == 0), sc, v, q, ge)
            emit("%s r1, r2" % mn, f)
        emit("muls r1, r2, r1", lambda r1, r2, r3, r0, fl: (lambda r: (r0, r, flags_pack(r >> 31, int(r == 0), *flags_unpack(fl)[2:])))((r1 * r2) & M32))
    src = ".syntax unified\n.thumb\n" + "\n".join(a for a, _, _ in vecs) + "\n"
    r = subprocess.run(["llvm-mc", "-triple=thumbv8a-none-eabi", "-show-encoding"], input=src, capture_output=True, text=True)
    if r.returncode != 0 or "error" in r.stderr: sys.exit("llvm-mc: " + r.stderr[:2000])
    encs = re.findall(r"@ encoding: \[([^\]]*)\]", r.stdout)
    assert len(encs) == len(vecs), (len(encs), len(vecs))
    for (asm, (r1, r2, r3, r0, fl), out), e in zip(vecs, encs):
        bs = [int(x, 16) for x in e.split(",")]
        insn = (bs[0] | bs[1] << 8) if len(bs) == 2 else ((bs[0] | bs[1] << 8) << 16) | (bs[2] | bs[3] << 8)
        print("t %08x %08x %08x %08x %08x %08x -> %08x %08x %08x  %s" % (insn, r1, r2, r3, r0, fl, out[0] & M32, out[1] & M32, out[2], asm))

if __name__ == "__main__":
    main()
