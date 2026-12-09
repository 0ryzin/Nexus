#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Generates Advanced SIMD structure load/store vectors and runs test_simdmem on them.
#   run_simd_tests.py <test_simdmem> [count] [seed]
import os, subprocess, sys, tempfile
tools = os.path.dirname(os.path.abspath(__file__))
binary = sys.argv[1]
count = sys.argv[2] if len(sys.argv) > 2 else "3000"
seed = sys.argv[3] if len(sys.argv) > 3 else "1"
rc = 0
with tempfile.TemporaryDirectory() as d:
    for s in (seed, str(int(seed) + 1), str(int(seed) + 2)):
        path = os.path.join(d, "simd.vec")
        with open(path, "w") as f:
            subprocess.run([sys.executable, "-I", os.path.join(tools, "simd_mem_oracle.py"), count, s], stdout=f, check=True)
        rc |= subprocess.run([binary, path]).returncode
sys.exit(rc)
