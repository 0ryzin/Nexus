#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# run_break_test.py <nexus_run> <break_test.nro> [flags]: what is told of a program that ends with svcBreak.
import subprocess, sys
r = subprocess.run([sys.argv[1], sys.argv[2], "--trace"] + sys.argv[3:], capture_output=True, text=True, timeout=120)
ok = True
for want in ("svcBreak (reason 0x0", "2002-0008", "SetHeapSize(", ", 0x123000,", "0xca01", "index.valid && magic == expected", "registers at the end", "Failed to create the pool", "steps:", "stack at the end:"):
    if want not in r.stderr + r.stdout:
        print("not told:", want)
        ok = False
if not ok: print((r.stderr + r.stdout)[-3000:])
sys.exit(0 if ok else 1)
