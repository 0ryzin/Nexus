#!/usr/bin/env python3
# Generates A32 and T32 oracle vectors (several seeds) and replays them on the interpreter.
#   run_a32_tests.py <test_a32 binary> <count per form> <seeds>
import os, subprocess, sys, tempfile
binary, count, seeds = sys.argv[1], sys.argv[2], int(sys.argv[3])
tools = os.path.dirname(os.path.abspath(__file__))
rc = 0
with tempfile.TemporaryDirectory() as d:
    for s in range(1, seeds + 1):
        path = os.path.join(d, "v%d.txt" % s)
        with open(path, "w") as f:
            subprocess.run([sys.executable, "-I", os.path.join(tools, "a32_oracle.py"), count, str(s)], stdout=f, check=True)
            subprocess.run([sys.executable, "-I", os.path.join(tools, "t32_oracle.py"), count, str(s)], stdout=f, check=True)
        rc |= subprocess.run([binary, path]).returncode
sys.exit(rc)
