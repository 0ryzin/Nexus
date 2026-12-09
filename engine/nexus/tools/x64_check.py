#!/usr/bin/env python3
# Checks the NEXUS x86-64 encoder against LLVM's assembler: every line of x64_dump ("<hex>\t<Intel
# syntax>") is assembled by llvm-mc and the bytes must be identical.
#   x64_check.py <x64_dump>
import re, subprocess, sys
lines = subprocess.run([sys.argv[1]], capture_output=True, text=True, check=True).stdout.splitlines()
pairs = [l.split("\t", 1) for l in lines]
src = ".intel_syntax noprefix\n" + "\n".join(t for _, t in pairs) + "\n"
r = subprocess.run(["llvm-mc", "-triple=x86_64", "-show-encoding"], input=src, capture_output=True, text=True)
if r.returncode or "error" in r.stderr:
    sys.exit("llvm-mc failed:\n" + r.stderr[:3000])
encs = re.findall(r"encoding: \[([^\]]*)\]", r.stdout)
if len(encs) != len(pairs): sys.exit("llvm-mc produced %d encodings for %d lines" % (len(encs), len(pairs)))
bad = 0
for (mine, text), e in zip(pairs, encs):
    ref = "".join("%02x" % int(x, 16) for x in e.split(",") if x.startswith("0x"))
    if "A" in e:  # unresolved fixups (the .+0 branches): compare the opcode bytes only
        ref = "".join("%02x" % int(x, 16) for x in e.split(",") if x.strip().startswith("0x"))
        if not mine.startswith(ref): bad += 1; print("MISMATCH %-40s nexus %s llvm %s" % (text, mine, e))
        continue
    if mine != ref:
        bad += 1
        if bad <= 40: print("MISMATCH %-40s nexus %s llvm %s" % (text, mine, ref))
print("x86-64 encodings checked: %d, mismatching: %d" % (len(pairs), bad))
sys.exit(1 if bad else 0)
