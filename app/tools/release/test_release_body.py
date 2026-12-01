#!/usr/bin/env python3
"""Tests release_body.py with stand-in packages: the download selector, Linux AMD64 only (0.9.8),
no PGO variant, the same-commit check, a half ARM64 set refused, and downloads.json.
    python3 tools/release/test_release_body.py"""
import hashlib, io, json, os, subprocess, sys, tarfile, tempfile, zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
V = "0.9.8"
fails = []
def check(ok, msg):
    print(("PASS " if ok else "FAIL ") + msg)
    if not ok: fails.append(msg)

def sha(p, d):
    h = hashlib.sha256(open(p, "rb").read()).hexdigest()
    open(p + ".sha256", "w").write(f"{h}  {os.path.basename(p)}\n")

def rel(commit):
    return json.dumps({"nexus": V, "commit": commit}).encode()

def make(d, win="abc123def456", lin="abc123def456", arm=False, arm_half=False):
    os.makedirs(os.path.join(d, "linux"), exist_ok=True)
    z = os.path.join(d, f"NEXUS-{V}-Windows-x64.zip")
    with zipfile.ZipFile(z, "w") as f:
        f.writestr("NEXUS/NEXUS.exe", b"MZ"); f.writestr("NEXUS/RELEASE.json", rel(win))
    sha(z, d)
    archs = ["amd64"] + (["arm64"] if arm or arm_half else [])
    for a in archs:
        t = os.path.join(d, "linux", f"NEXUS-{V}-Linux-{a}.tar.gz")
        with tarfile.open(t, "w:gz") as f:
            b = rel(lin); ti = tarfile.TarInfo("NEXUS/RELEASE.json"); ti.size = len(b); f.addfile(ti, io.BytesIO(b))
        sha(t, d)
        if a == "arm64" and arm_half:
            continue
        ai = os.path.join(d, "linux", f"NEXUS-{V}-Linux-{a}.AppImage")
        open(ai, "wb").write(b"\x7fELF"); os.chmod(ai, 0o755); sha(ai, d)
    n = os.path.join(d, f"v{V}.md")
    open(n, "w").write("\n".join(f"## {s}\n\n- x\n" for s in ["New Features", "Improvements", "Bug Fixes", "Known Issues", "Future Development"]))
    return z, n

def run(d, z, n):
    out, man = os.path.join(d, "body.md"), os.path.join(d, "downloads.json")
    r = subprocess.run([sys.executable, os.path.join(HERE, "release_body.py"), "--version", V, "--repo", "o/Nexus", "--zip", z,
                        "--linux-dir", os.path.join(d, "linux"), "--notes", n, "--out", out, "--manifest", man], capture_output=True, text=True)
    return r, (open(out).read() if r.returncode == 0 else ""), (json.load(open(man)) if r.returncode == 0 else {})

with tempfile.TemporaryDirectory() as d:
    r, body, man = run(d, *make(d))
    check(r.returncode == 0, f"AMD64-only Linux set accepted ({r.stderr.strip()[:120]})")
    check("## Choose your download" in body and body.index("Choose your download") < body.index("## All downloads"), "the selector comes first")
    check(body.count("<kbd>⬇") == 3, f"three download buttons: Windows ZIP, AppImage, tar.gz ({body.count('<kbd>⬇')})")
    check("ARM64" not in body.split("## All downloads")[0], "no ARM64 section without ARM64 files")
    check("pgo" not in body.lower() and all("pgo" not in f["name"].lower() for f in man.get("files", [])), "no PGO variant")
    check("abc123def4" in body and man.get("commit") == "abc123def456", "the commit is shown and in downloads.json")
    names = sorted(f["name"] for f in man.get("files", []))
    check(names == sorted([f"NEXUS-{V}-Windows-x64.zip", f"NEXUS-{V}-Linux-amd64.AppImage", f"NEXUS-{V}-Linux-amd64.tar.gz"]), f"downloads.json maps every file ({names})")
    deck = [f["name"] for f in man.get("files", []) if f.get("steamDeck")]
    check(deck == [f"NEXUS-{V}-Linux-amd64.AppImage"], f"the Steam Deck download is the AMD64 AppImage ({deck})")
    check(all(f["url"].endswith("/download/v0.9.8/" + f["name"]) for f in man.get("files", [])), "every link points at the version's own file")
with tempfile.TemporaryDirectory() as d:
    r, _, _ = run(d, *make(d, lin="999999999999"))
    check(r.returncode != 0 and "different commits" in r.stderr, "packages from different commits are refused")
with tempfile.TemporaryDirectory() as d:
    r, _, _ = run(d, *make(d, arm_half=True))
    check(r.returncode != 0 and "both packages" in r.stderr, "half an ARM64 set is refused")
with tempfile.TemporaryDirectory() as d:
    r, body, _ = run(d, *make(d, arm=True))
    check(r.returncode == 0 and "Linux</b> (ARM64)" in body, "a full ARM64 set is offered")
print("ALL PASSED" if not fails else f"{len(fails)} FAILED")
sys.exit(1 if fails else 0)
