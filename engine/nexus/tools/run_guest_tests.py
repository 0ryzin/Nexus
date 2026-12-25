#!/usr/bin/env python3
# Runs a purpose-built guest program on NEXUS (tools/nexus_run) and checks the result:
#   run_guest_tests.py <nexus_run> <program.nro | exefs-dir | content> <expected passes> [--aarch32] [--jit] [--keys=FILE]
#                      [SVC names that must have run...]
# The program's own checks print "ok"/"FAIL" lines and a final "NEXUS-GUEST-TEST passed=N failed=M".
import re, subprocess, sys, tempfile

runner, nro, expected = sys.argv[1], sys.argv[2], int(sys.argv[3])
flags = ("--aarch32", "--jit", "--core-threads", "--gpu-thread", "--vulkan")
required = [a for a in sys.argv[4:] if a not in flags and not a.startswith(("--keys=", "--extra=", "--firmware=", "--sd="))]
extra = [a for a in sys.argv[4:] if a in flags]
for a in sys.argv[4:]:
    if a.startswith(("--keys=", "--extra=", "--firmware=", "--sd=")): extra += a.split("=", 1)
with tempfile.TemporaryDirectory() as saves:
    r = subprocess.run([runner, nro, "--seed", "7", "--stats", "--saves", saves] + extra, capture_output=True, text=True, timeout=600)
out, err = r.stdout, r.stderr
if "--vulkan" in extra and re.search(r"no Vulkan loader found|VK_ERROR_INCOMPATIBLE_DRIVER", err): # nothing to draw with: skipped, as the other Vulkan tests
    print("skipped: " + err.strip().splitlines()[-1])
    sys.exit(77)
for l in out.splitlines():
    if l.startswith("FAIL"):
        print(l)
m = re.search(r"NEXUS-GUEST-TEST passed=(\d+) failed=(\d+)", out)
ok = True
if not m:
    print("no final result line; guest output tail:\n" + "\n".join(out.splitlines()[-10:]))
    ok = False
else:
    passed, failed = int(m.group(1)), int(m.group(2))
    print("guest checks: %d passed, %d failed (expected %d passed)" % (passed, failed, expected))
    ok &= failed == 0 and passed == expected
if "all processes exited" not in err:
    print("the process did not exit normally:", err.strip().splitlines()[-1] if err.strip() else "(no runner output)")
    ok = False
counts = dict((name, int(n)) for name, n in re.findall(r"svc 0x[0-9a-f]+ (\S+)\s+(\d+)", err))
for name in required:
    if counts.get(name, 0) == 0:
        print("SVC %s was never called: the path it guards was not exercised" % name)
        ok = False
print(err.strip().splitlines()[-1] if err.strip() else "")
sys.exit(0 if ok and r.returncode == 0 else 1)
