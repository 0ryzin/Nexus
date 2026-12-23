"""Makes a private testing package as one ZIP file, outside GitHub, from an earlier NEXUS package.

The production engine (Engine/) is taken from the earlier package as it is, byte for byte. That is allowed only while it
matches this repository: the same engine/patches, engine.lock and interface version; its files are checked against its
engine.json. NEXUS itself, its documents and the independent engine are new.

  Windows:  private_package.py windows --version 0.9.14 --base <0.9.13 NEXUS folder> --bin NEXUS.exe
                --independent-engine nexus_engine.dll --out out/
  Linux:    private_package.py linux --arch amd64 --version 0.9.14 --base <0.9.13 NEXUS folder> --bin nexus
                --independent-engine nexus_engine.so --base-appimage <0.9.13 AppImage> --out out/

The Linux ZIP holds the AppImage: the libraries (GTK, WebKitGTK, GStreamer) are those of the earlier AppImage. Without
--base-appimage it holds the NEXUS folder, which needs WebKitGTK 4.1 from the system. For ARM64, --base is a folder whose
Engine/ was built from the same source for ARM64, with its engine.json.
Needs patchelf, squashfs-tools and git.
"""
import argparse, json, os, shutil, subprocess, sys, tempfile, zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import make_linux as ml
import make_release as mr

TOP = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
PATCHES = os.path.join(TOP, "engine", "patches")
ZIP_ARCH = {"amd64": "x86_64", "arm64": "arm64"}


def check_engine(folder):
    """The earlier package's engine is whole and belongs to this source."""
    m = json.load(open(os.path.join(folder, "engine.json"), encoding="utf-8"))
    lock = dict(l.split("=", 1) for l in open(os.path.join(ml.REPO, "engine.lock")).read().split() if "=" in l)
    if m["api"] != ml.nexus_api_version():
        sys.exit(f"the earlier engine has interface {m['api']}, NEXUS needs {ml.nexus_api_version()}")
    if m["patchset"] != ml.patchset_sha(PATCHES) or m["upstreamBase"] != lock["upstreamBase"]:
        sys.exit("the earlier engine was not made from this repository's engine/patches and engine.lock")
    for name, want in m["files"].items():
        if ml.sha256(os.path.join(folder, *name.split("/"))) != want:
            sys.exit(f"the earlier engine's file {name} is damaged")
    return m


def documents(folder):
    """What the tester reads, in the package's first folder."""
    shutil.copy2(os.path.join(TOP, "docs", "stage2", "TESTING_0.9.14.md"), os.path.join(folder, "INSTALL_AND_TEST.md"))
    shutil.copy2(os.path.join(TOP, "CHANGELOG.md"), os.path.join(folder, "CHANGELOG.md"))


def sources(root, base):
    """The corresponding source (GPL) of the production engine and of the independent one."""
    d = os.path.join(root, "Source", "engine")
    os.makedirs(d, exist_ok=True)
    shutil.copy2(os.path.join(base, "Source", "engine", "nexus-engine-source.tar.gz"), d)
    subprocess.check_call(["git", "-C", TOP, "archive", "--format=tar.gz", "-o", os.path.join(d, "nexus-independent-engine-source.tar.gz"),
                           "HEAD", "engine", "LICENSE"] if os.path.exists(os.path.join(TOP, "LICENSE")) else
                          ["git", "-C", TOP, "archive", "--format=tar.gz", "-o", os.path.join(d, "nexus-independent-engine-source.tar.gz"), "HEAD", "engine"])


def zip_folder(folder, path):
    """A ZIP that keeps who may execute what (Linux), with one first folder."""
    if os.path.exists(path):
        os.remove(path)
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as z:
        for d, dirs, files in os.walk(folder):
            dirs.sort()
            for f in sorted(files):
                p = os.path.join(d, f)
                kind = zipfile.ZIP_STORED if f.endswith((".AppImage", ".gz", ".zip")) else zipfile.ZIP_DEFLATED
                z.write(p, os.path.relpath(p, os.path.dirname(folder)), compress_type=kind)
    with zipfile.ZipFile(path) as z:
        if z.testzip():
            sys.exit("the ZIP file is damaged")


def windows(a):
    engine = os.path.join(a.base, "Engine")
    m = check_engine(engine)
    tmp = tempfile.mkdtemp(prefix="nexus-private-")
    ezip = os.path.join(tmp, "engine.zip")
    with zipfile.ZipFile(ezip, "w", zipfile.ZIP_STORED) as z:
        for d, _, files in os.walk(engine):
            for f in files:
                z.write(os.path.join(d, f), os.path.relpath(os.path.join(d, f), engine))
    version = open(os.path.join(TOP, "engine", "nexus", "VERSION")).read().strip()
    sys.argv = ["make_release.py", "--version", a.version, "--exe", a.bin, "--engine", ezip, "--engine-patches", PATCHES,
                "--capture", os.path.join(a.base, "nexus_capture.dll"), "--independent-engine", a.independent_engine,
                "--independent-version", version, "--out", tmp]
    mr.main()
    with zipfile.ZipFile(os.path.join(tmp, f"NEXUS-{a.version}-Windows-x64.zip")) as z:
        z.extractall(os.path.join(tmp, "x"))
    root = os.path.join(tmp, "x", "NEXUS")
    sources(root, a.base)
    documents(root)
    check_engine(os.path.join(root, "Engine"))
    out = os.path.join(a.out, f"NEXUS-{a.version}-Windows-x64.zip")
    zip_folder(root, out)
    shutil.rmtree(tmp)
    return out


def appimage(root, base, out, tmp):
    """The earlier AppImage with this NEXUS folder in place of its own."""
    offset = int(subprocess.check_output([base, "--appimage-offset"], text=True))
    appdir = os.path.join(tmp, "AppDir")
    subprocess.check_call(["unsquashfs", "-q", "-n", "-o", str(offset), "-d", appdir, base], stdout=subprocess.DEVNULL)
    inside = os.path.join(appdir, "usr", "lib", "nexus")
    libraries = os.path.join(inside, "Licences", "linux-libraries")
    keep = os.path.join(tmp, "linux-libraries")
    shutil.move(libraries, keep)
    shutil.rmtree(inside)
    shutil.copytree(root, inside, symlinks=True)
    shutil.copytree(keep, os.path.join(inside, "Licences", "linux-libraries"), dirs_exist_ok=True)
    subprocess.check_call(["patchelf", "--set-rpath", "$ORIGIN:$ORIGIN/..", os.path.join(inside, "nexus")])
    shutil.copy2(os.path.join(HERE, "linux", "AppRun"), os.path.join(appdir, "AppRun"))
    os.chmod(os.path.join(appdir, "AppRun"), 0o755)
    check_engine(os.path.join(inside, "Engine"))
    image = os.path.join(tmp, "image.squashfs")
    subprocess.check_call(["mksquashfs", appdir, image, "-root-owned", "-noappend", "-comp", "zstd", "-b", "131072", "-quiet", "-no-progress"])
    with open(base, "rb") as f, open(image, "rb") as s, open(out, "wb") as o:
        o.write(f.read(offset))
        shutil.copyfileobj(s, o)
    os.chmod(out, 0o755)


def linux(a):
    m = check_engine(os.path.join(a.base, "Engine"))

    def earlier_engine(engine_dir, dest, lock, patches):
        shutil.copytree(engine_dir, dest)
        return m

    def other_processor(lib_path, dest, commit): # as make_linux.stage_independent, for a library that cannot be loaded here
        os.makedirs(dest)
        out = os.path.join(dest, "nexus_engine.so")
        shutil.copy2(lib_path, out)
        os.chmod(out, 0o755)
        n = {"name": "NEXUS independent engine", "version": open(os.path.join(TOP, "engine", "nexus", "VERSION")).read().strip(),
             "api": ml.nexus_api_version(), "commit": commit, "upstreamBase": "none (independently implemented)", "platform": "linux",
             "files": {"nexus_engine.so": ml.sha256(out)}}
        with open(os.path.join(dest, "engine.json"), "w") as f:
            json.dump(n, f, indent=2)
        return n

    ml.stage_engine = earlier_engine
    if a.arch == "arm64" and os.uname().machine != "aarch64":
        ml.stage_independent = other_processor
    a.engine_dir, a.engine_source, a.engine_patches = os.path.join(a.base, "Engine"), None, PATCHES
    st, root = ml.stage(a)
    lic = os.path.join(a.base, "Licences", "linux-libraries")
    if os.path.isdir(lic):
        shutil.copytree(lic, os.path.join(root, "Licences", "linux-libraries"), dirs_exist_ok=True)
    sources(root, a.base)
    documents(root)
    name = f"NEXUS-{a.version}-Linux-{ZIP_ARCH[a.arch]}"
    top = os.path.join(st, name)
    os.makedirs(top)
    documents(top)
    shutil.copy2(os.path.join(HERE, "linux", "72-nexus-switch2.rules"), top)
    shutil.copy2(os.path.join(root, "RELEASE.json"), top)
    if a.base_appimage:
        appimage(root, os.path.abspath(a.base_appimage), os.path.join(top, name + ".AppImage"), st)
    else:
        shutil.move(root, os.path.join(top, "NEXUS"))
    out = os.path.join(a.out, name + ".zip")
    zip_folder(top, out)
    shutil.rmtree(st)
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("system", choices=["windows", "linux"])
    ap.add_argument("--arch", default="amd64", choices=sorted(ZIP_ARCH))
    ap.add_argument("--version", required=True)
    ap.add_argument("--base", required=True)
    ap.add_argument("--base-appimage")
    ap.add_argument("--bin", required=True)
    ap.add_argument("--independent-engine", required=True)
    ap.add_argument("--out", required=True)
    a = ap.parse_args()
    if subprocess.check_output(["git", "-C", TOP, "status", "--porcelain"], text=True).strip():
        sys.exit("the source is not committed: a package must name the commit it was made from")
    os.makedirs(a.out, exist_ok=True)
    out = windows(a) if a.system == "windows" else linux(a)
    print(f"{ml.sha256(out)}  {out}  {os.path.getsize(out) / 1e6:.0f} MB")


if __name__ == "__main__":
    main()
