#!/usr/bin/env python3
# Runs a guest program twice with nexus_run (e.g. interpreter vs --jit) and requires identical guest
# output, kernel statistics and instruction count: with the deterministic scheduler and exact
# instruction counting, every scheduling decision must be the same too.
#   compare_runs.py <nexus_run> <program.nro> <flags for run B...>   (--aarch32 applies to both runs)
# The host's sound device is left out: it is retried on the host's clock, which differs between runs.
import os, subprocess, sys
env = dict(os.environ, NEXUS_AUDIO="none")
runner, nro, flags = sys.argv[1], sys.argv[2], sys.argv[3:]
common = [f for f in flags if f == "--aarch32"] # needed by both runs
a = subprocess.run([runner, nro, "--seed", "7", "--stats"] + common, capture_output=True, text=True, timeout=600, env=env)
b = subprocess.run([runner, nro, "--seed", "7", "--stats"] + flags, capture_output=True, text=True, timeout=600, env=env)
ok = a.stdout == b.stdout and a.stderr == b.stderr and a.returncode == b.returncode
print("identical" if ok else "DIFFERENT")
if not ok:
    import difflib
    for l in list(difflib.unified_diff((a.stdout + a.stderr).splitlines(), (b.stdout + b.stderr).splitlines(), lineterm=""))[:40]: print(l)
print(b.stderr.strip().splitlines()[-1] if b.stderr.strip() else "")
sys.exit(0 if ok else 1)
