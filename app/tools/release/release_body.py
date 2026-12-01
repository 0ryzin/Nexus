#!/usr/bin/env python3
"""Composes the GitHub release page for a NEXUS version.

The page has a download section for Windows (the only platform NEXUS is released for) followed
by the release notes from docs/releases/v<version>.md and links to earlier releases. The
download row is generated from the ZIP that was actually built, with its SHA-256, so the page
can never list a package that does not exist. After publishing, the workflow checks that the
asset really is downloadable (see verify_release.py).

Usage: release_body.py --version 0.4.0 --repo owner/Name --zip out/NEXUS-0.4.0-Windows-x64.zip
                       --notes docs/releases/v0.4.0.md --out out/release-body.md
                       [--linux-dir out/linux]

With --linux-dir the page also offers Linux AMD64 (an AppImage and a tar.gz; the Steam Deck uses
these). Both files and their .sha256 files must be in that folder, or no page is made. ARM64 is
offered only when both of its files are there too (0.9.8 ships AMD64 only); a half ARM64 set
stops the page. Every package must come from the same NEXUS commit (RELEASE.json inside the ZIP
and the tar.gz files), or no page is made.

The page opens with a download selector: one section per platform, each package with its own
download button, so nobody has to search the asset list. --manifest also writes downloads.json
(the same mapping, for tools and the NEXUS updater). There are no PGO variants.
"""
import argparse, glob, hashlib, io, json, os, re, sys, tarfile, zipfile

REQUIRED_SECTIONS = ["New Features", "Improvements", "Bug Fixes", "Known Issues", "Future Development"]
# other platforms are not advertised in any form (not even as planned) until they are released
FORBIDDEN = re.compile(r"\b(linux|macos|mac os|steam deck|android|ios|iphone|ipad)\b", re.I)


FORBIDDEN_WITH_LINUX = re.compile(r"\b(macos|mac os|android|ios|iphone|ipad)\b", re.I)

LINUX = [  # (file name pattern, architecture, package, who it is for, arch id)
    ("NEXUS-{v}-Linux-amd64.AppImage", "AMD64 (x86_64)", "AppImage", " (PCs, Steam Deck)", "amd64"),
    ("NEXUS-{v}-Linux-amd64.tar.gz", "AMD64 (x86_64)", "tar.gz", " (PCs, Steam Deck)", "amd64"),
    ("NEXUS-{v}-Linux-arm64.AppImage", "ARM64 (aarch64)", "AppImage", "", "arm64"),
    ("NEXUS-{v}-Linux-arm64.tar.gz", "ARM64 (aarch64)", "tar.gz", "", "arm64"),
]
REQUIRED_ARCH = "amd64"


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def linux_files(d, version):
    out = []
    for pat, arch, kind, who, aid in LINUX:
        name = pat.format(v=version)
        p = os.path.join(d, name)
        if not os.path.isfile(p):
            if aid == REQUIRED_ARCH:
                sys.exit(f"{p} does not exist: Linux AMD64 is offered only with both downloads")
            sibling = [x for x in LINUX if x[4] == aid and x[0] != pat][0][0].format(v=version)
            if os.path.isfile(os.path.join(d, sibling)):
                sys.exit(f"{p} does not exist but {sibling} does: an architecture is offered only with both packages")
            continue
        if kind == "AppImage" and not os.access(p, os.X_OK):
            sys.exit(f"{p} is not executable")
        sha = sha256(p)
        sf = p + ".sha256"
        if not os.path.isfile(sf) or not open(sf).read().startswith(sha):
            sys.exit(f"{sf} is missing or does not match")
        out.append({"name": name, "arch": arch, "aid": aid, "kind": kind, "who": who, "sha": sha, "path": p,
                    "bytes": os.path.getsize(p), "mb": os.path.getsize(p) / (1 << 20)})
    return out


def release_json(path):
    """RELEASE.json from a ZIP or tar.gz package (None for an AppImage: built by the same job as
    its tar.gz)."""
    if path.endswith(".zip"):
        with zipfile.ZipFile(path) as z:
            n = [x for x in z.namelist() if x.endswith("RELEASE.json") and x.count("/") <= 1]
            return json.loads(z.read(n[0])) if n else {}
    if path.endswith(".tar.gz"):
        with tarfile.open(path, "r:gz") as t:
            for m in t:
                if m.name.endswith("RELEASE.json") and m.name.count("/") <= 1:
                    return json.load(t.extractfile(m))
        return {}
    return None


def same_commit(paths):
    """The one NEXUS commit every package was built from; stops when they differ."""
    commits = {}
    for p in paths:
        r = release_json(p)
        if r is None:
            continue
        c = r.get("commit") or ""
        if not c:
            sys.exit(f"{os.path.basename(p)} has no NEXUS commit in RELEASE.json")
        commits[os.path.basename(p)] = c
    if len(set(commits.values())) != 1:
        sys.exit("the packages come from different commits: " + ", ".join(f"{k}={v[:10]}" for k, v in commits.items()))
    return next(iter(commits.values()))


def button(label, url):
    # GitHub release pages keep <a> and <kbd>: a link in a key cap reads as a button
    return f'<a href="{url}"><kbd>⬇ {label}</kbd></a>'


def vkey(v):
    return tuple(int(x) for x in re.findall(r"\d+", v)[:3])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--version", required=True)
    ap.add_argument("--repo", required=True)
    ap.add_argument("--zip", required=True)
    ap.add_argument("--notes", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--linux-dir")
    ap.add_argument("--manifest", help="also write downloads.json here")
    a = ap.parse_args()
    linux = linux_files(a.linux_dir, a.version) if a.linux_dir else []

    if not os.path.isfile(a.zip):
        sys.exit(f"{a.zip} does not exist: no release page without the package")
    name = os.path.basename(a.zip)
    if name != f"NEXUS-{a.version}-Windows-x64.zip":
        sys.exit(f"unexpected package name {name}")
    h = hashlib.sha256()
    with open(a.zip, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    sha = h.hexdigest()
    size_mb = os.path.getsize(a.zip) / (1 << 20)
    sha_file = a.zip + ".sha256"
    if not os.path.isfile(sha_file) or not open(sha_file).read().startswith(sha):
        sys.exit("the .sha256 file is missing or does not match the ZIP")

    notes = open(a.notes, encoding="utf-8").read().strip()
    for sec in REQUIRED_SECTIONS:
        if not re.search(rf"^##+\s+{re.escape(sec)}\s*$", notes, re.M):
            sys.exit(f"release notes lack the section '{sec}'")
    # "Future Development" is the one place other devices may be mentioned, in general terms
    body_wo_future = re.split(r"^##+\s+Future Development\s*$", notes, flags=re.M)[0]
    forbidden = FORBIDDEN_WITH_LINUX if linux else FORBIDDEN
    m = forbidden.search(body_wo_future)
    if m:
        sys.exit(f"release notes mention '{m.group(0)}': that platform is not released")
    future = re.split(r"^##+\s+Future Development\s*$", notes, flags=re.M)[1]
    if re.search(r"\b(macos|mac os)\b" if linux else r"\b(linux|macos|mac os|steam deck)\b", future, re.I):
        sys.exit("Future Development must not name an unreleased platform")

    commit = same_commit([a.zip] + [f["path"] for f in linux])
    base = f"https://github.com/{a.repo}/releases"
    url = f"{base}/download/v{a.version}/{name}"
    dl = lambda n: f"{base}/download/v{a.version}/{n}"
    pre = "-" in a.version
    out = []
    out.append(f"# NEXUS {a.version}{' (pre-release)' if pre else ''}")
    out.append("")
    # the selector: choose the platform, then the package
    out.append("## Choose your download")
    out.append("")
    out.append(f"Version **{a.version}** · built from commit `{commit[:10]}`{' (Windows and Linux from the same commit)' if linux else ''}.")
    out.append("")
    out.append("<details open><summary><b>Windows 10 / 11</b> (AMD64)</summary>")
    out.append("")
    out.append(button(f"Windows AMD64 · Portable ZIP · {size_mb:.0f} MB", url))
    out.append("")
    out.append("Extract the ZIP and run <code>NEXUS.exe</code>.")
    out.append("</details>")
    amd = [f for f in linux if f["aid"] == "amd64"]
    if amd:
        out.append("")
        out.append("<details open><summary><b>Linux</b> (AMD64) and <b>Steam Deck</b></summary>")
        out.append("")
        for f in amd:
            rec = " (recommended)" if f["kind"] == "AppImage" else ""
            kind, mb = f["kind"], f["mb"]
            out.append(button(f"Linux AMD64 · {kind}{rec} · {mb:.0f} MB", dl(f["name"])))
            out.append("")
        out.append("AppImage: everything inside, make it executable and run it (Steam Deck: this one). "
                   "tar.gz: extract and run <code>NEXUS/nexus</code>; it uses your system's WebKitGTK 4.1.")
        out.append("</details>")
    arm = [f for f in linux if f["aid"] == "arm64"]
    if arm:
        out.append("")
        out.append("<details><summary><b>Linux</b> (ARM64)</summary>")
        out.append("")
        for f in arm:
            kind, mb = f["kind"], f["mb"]
            out.append(button(f"Linux ARM64 · {kind} · {mb:.0f} MB", dl(f["name"])))
            out.append("")
        out.append("</details>")
    out.append("")
    if a.manifest:
        files = [{"platform": "windows", "arch": "amd64", "package": "zip", "name": name, "url": url,
                  "sha256": sha, "bytes": os.path.getsize(a.zip)}]
        files += [{"platform": "linux", "arch": f["aid"], "package": f["kind"].lower(), "name": f["name"], "url": dl(f["name"]),
                   "sha256": f["sha"], "bytes": f["bytes"], "steamDeck": f["aid"] == "amd64" and f["kind"] == "AppImage"} for f in linux]
        with open(a.manifest, "w", encoding="utf-8") as mf:
            json.dump({"version": a.version, "commit": commit, "files": files}, mf, indent=1)
    out.append("## All downloads")
    out.append("")
    out.append("| Platform | Status | Architecture | Package | Download |")
    out.append("|---|---|---|---|---|")
    out.append(f"| **Windows** 10 / 11 | ✅ Available | AMD64 (x86_64) | Portable ZIP · {size_mb:.0f} MB | **[{name}]({url})** |")
    for f in linux:
        out.append(f"| **Linux**{f['who']} | ✅ Available | {f['arch']} | {f['kind']} · {f['mb']:.0f} MB | **[{f['name']}]({base}/download/v{a.version}/{f['name']})** |")
    out.append("")
    out.append(f"{'- ' if linux else ''}SHA-256{f' ({name})' if linux else ''}: `{sha}` ([checksum file]({url}.sha256))")
    for f in linux:
        out.append(f"- SHA-256 ({f['name']}): `{f['sha']}` ([checksum file]({base}/download/v{a.version}/{f['name']}.sha256))")
    if linux:
        out.append("")
        out.append("The Steam Deck uses the same **Linux AMD64** download as any other AMD64 Linux PC; there is no separate Steam Deck build."
                   + (" Not sure which Linux file? Run `uname -m`: `x86_64` → AMD64, `aarch64` → ARM64." if arm else ""))
    out.append("")
    out.append("### Install")
    out.append("")
    out.append(f"1. **Download** [{name}]({url}).")
    out.append("2. **Extract** the whole ZIP (right-click › *Extract All…*). Do not run NEXUS from inside the ZIP.")
    out.append("3. **Open** the extracted `NEXUS` folder.")
    out.append("4. **Launch** `NEXUS.exe`.")
    out.append("")
    out.append("To update an existing copy, use *Settings › Updates* in NEXUS, or replace your NEXUS folder with the new one. "
               "Your users, saves, screenshots, recordings and settings (in `%APPDATA%\\NEXUS`) are kept.")
    out.append("")
    out.append("NEXUS.exe is **not code-signed** (NEXUS has no code-signing certificate yet). Windows SmartScreen may "
               "therefore show *Windows protected your PC* the first time; *More info* shows the file name. Check the "
               "SHA-256 above if you want to confirm the download is intact. The file's *Details* tab lists "
               "*Nexus Development* as the company; that is the program's own description, not a verified signature.")
    out.append("")
    if linux:
        out.append("### Install on Linux")
        out.append("")
        out.append("**AppImage (recommended):** download it, make it executable (`chmod +x NEXUS-*.AppImage`, or *Properties › Permissions › Is executable*), and run it. "
                   "Everything NEXUS needs is inside; nothing is installed. Your data is kept in `~/.local/share/NEXUS`.")
        out.append("")
        out.append("**tar.gz:** extract it (`tar xzf NEXUS-*.tar.gz`) and run `NEXUS/nexus`. It uses your system's WebKitGTK 4.1 "
                   "(`libwebkit2gtk-4.1-0` on Debian/Ubuntu, `webkit2gtk-4.1` on Arch and Fedora); `README-Linux.txt` inside explains more.")
        out.append("")
        out.append("**Steam Deck:** in Desktop Mode, put the AMD64 AppImage somewhere permanent (for example `~/Applications`), make it executable, "
                   "right-click it › *Add to Steam*, then start NEXUS from your library in Gaming Mode. NEXUS opens full screen, and you return to it when you close a game. "
                   "Keep Steam Input on.")
        out.append("")
        out.append("Linux needs glibc 2.39 or newer (Ubuntu 24.04, Fedora 40, Arch, SteamOS 3.6 or newer) and a Vulkan driver (Mesa or NVIDIA). "
                   "On Linux, NEXUS tells you about new versions; download them from this page.")
        out.append("")
    out.append("### System requirements")
    out.append("")
    out.append("- Windows 10 (64-bit, version 1903 or later) or Windows 11. Screen recording of only the game's sound needs Windows 11.")
    out.append("- A 64-bit Intel or AMD processor (x86-64).")
    out.append("- A graphics card and driver with Vulkan 1.3 (recommended) or OpenGL 4.6.")
    out.append("- Microsoft Edge WebView2 Runtime (included with Windows 11 and current Windows 10).")
    out.append("- Your own legally obtained games, console keys and firmware. NEXUS does not include any.")
    out.append("")
    out.append("---")
    out.append("")
    out.append("<!-- nexus:notes -->")  # NEXUS's update dialog shows what follows this marker
    out.append(notes)
    out.append("")
    hist = sorted({os.path.basename(p)[1:-3] for p in glob.glob(os.path.join(os.path.dirname(a.notes), "v*.md"))},
                  key=vkey, reverse=True)
    hist = [v for v in hist if v != a.version and vkey(v) < vkey(a.version)]
    if hist:
        out.append("## Release history")
        out.append("")
        for v in hist:
            out.append(f"- [NEXUS {v}]({base}/tag/v{v})")
        out.append("")
    os.makedirs(os.path.dirname(os.path.abspath(a.out)), exist_ok=True)
    with open(a.out, "w", encoding="utf-8") as f:
        f.write("\n".join(out))
    print(f"{a.out}: {name}, {size_mb:.0f} MB, sha256 {sha[:12]}…")


if __name__ == "__main__":
    main()
