#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Generates the floating-point oracle vectors and runs test_fp and test_fpinsn on them.
#   run_fp_tests.py <test_fp> <test_fpinsn> [count] [seed]
import os, subprocess, sys, tempfile
tools = os.path.dirname(os.path.abspath(__file__))
test_fp, test_insn = sys.argv[1], sys.argv[2]
count = sys.argv[3] if len(sys.argv) > 3 else "3000"
seed = sys.argv[4] if len(sys.argv) > 4 else "1"
rc = 0
with tempfile.TemporaryDirectory() as d:
    for script, binary, arg in (("fp_oracle.py", test_fp, count), ("fp_insn_oracle.py", test_insn, str(max(10, int(count) // 40)))):
        path = os.path.join(d, script + ".vec")
        with open(path, "w") as f:
            subprocess.run([sys.executable, "-I", os.path.join(tools, script), arg, seed], stdout=f, check=True)
        r = subprocess.run([binary, path])
        rc |= r.returncode
sys.exit(rc)
