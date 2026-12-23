#!/usr/bin/env python3
# Runs homebrew programs (NRO files) that others wrote on NEXUS and says how each one ended. Meant for
# devkitPro's switch-examples, built with their own toolchain in CI (not part of NEXUS): programs that show
# something, take a controller's buttons and end when Plus is pressed. Original NEXUS tool.
#   run_examples.py <nexus_run> <folder with .nro files> [--expect expected.txt] [--only NAME] [--frames DIR]
# expected.txt: "<name> <how it ends>" for those that do not end normally: a part of what nexus_run says.
import argparse, os, re, shutil, signal, subprocess, sys, tempfile

ap = argparse.ArgumentParser()
ap.add_argument("run")
ap.add_argument("folder")
ap.add_argument("--expect")
ap.add_argument("--only")
ap.add_argument("--frames")
ap.add_argument("--dump", action="append", default=[]) # programs whose first draws are printed (NEXUS_DRAW_DUMP)
ap.add_argument("--timeout", type=int, default=60)
ap.add_argument("--sd") # a folder whose files each program finds on its SD card
a = ap.parse_args()
expected = {}
if a.expect:
    for l in open(a.expect):
        if l.strip() and not l.startswith("#"): expected[l.split()[0]] = l.split(None, 1)[1].strip()

DRAWS = ("graphics/deko3d/", "graphics/opengl/", "graphics/sdl2/") + ("quakespasm", "nx-hbmenu", "borealis", "space", "plutonium") # these must show more than a menu's two colours

def picture(path):
    """What a frame shows, in numbers: colours, and how much of it is not the most frequent one."""
    d = open(path, "rb").read()
    m = re.match(rb"P6\n(\d+) (\d+)\n255\n", d)
    px = memoryview(d)[m.end():]
    count = {}
    for i in range(0, len(px) - 2, 3 * 7): # (every seventh pixel)
        c = bytes(px[i:i + 3]); count[c] = count.get(c, 0) + 1
    total = sum(count.values())
    often = sorted(count, key=count.get, reverse=True)[:4]
    return "%sx%s, %d colours, %.1f%% drawn (%s)" % (m[1].decode(), m[2].decode(), len(count), 100 - 100 * max(count.values()) / total, " ".join(c.hex() for c in often))

# A program with a menu: runs of its own for each entry. (name, buttons pressed at which frame)
def entry(k): # Down k times, A; Plus leaves the entry, then the menu
    return ["0x8000@%d" % (20 + 24 * i) for i in range(k)] + ["0x1@%d" % (20 + 24 * k)] + ["0x400@%d" % f for f in range(24 * k + 160, 24 * k + 500, 40)]
# Larger programs (nexus-homebrew.yml, "apps"): buttons over some minutes, their pictures shown one after another; they are
# ended from outside. (Quake begins with recorded play, then: a menu, a new game, forward and fire.)
APPS = {"quakespasm": ["0x1@%d" % f for f in (200, 260, 320, 380)] + ["0x100@%d" % f for f in range(440, 3000, 30)] + ["0x200@%d" % f for f in range(455, 3000, 90)],
        "space": ["0x1@60", "0x1@120"] + ["0x%x@%d" % (1 << 12 + k % 4, 160 + 20 * k) for k in range(100)], # (the directions in turn)
        "plutonium": ["0x%x@%d" % (b, 60 + 30 * k) for k, b in enumerate([0x8000, 0x8000, 1, 2, 0x2000, 1, 2, 0x4000, 8, 4] * 6)],
        "nx-hbmenu": ["0x8000@%d" % f for f in range(60, 200, 30)] + ["0x400@400"],
        "borealis": ["0x8000@%d" % f for f in range(60, 400, 40)] + ["0x1@420", "0x2@520"] + ["0x4000@%d" % f for f in range(560, 700, 40)]}
# Each once with everything on one thread and once as the application runs a game: the GPU and every core on a thread of its own.
MENUS = {**{k: [("run", v), ("threads", v)] for k, v in APPS.items()}, "graphics/deko3d/deko_examples": [("%02d" % (k + 1), entry(k)) for k in range(9)]}

def functions(program, said):
    """The names of the functions that a report's addresses lie in, from the program's ELF file beside it."""
    elf = next((os.path.join(os.path.dirname(program), f) for f in os.listdir(os.path.dirname(program)) if f.endswith(".elf")), None)
    tool = next((t for t in ("llvm-symbolizer", "llvm-symbolizer-18", "llvm-symbolizer-17", "llvm-symbolizer-14") if shutil.which(t)), None)
    at = [int(x, 16) - 0x8000000 for x in re.findall(r"0x8[0-9a-f]{6}\b", said)]
    if not elf or not tool or not at: return ""
    out = subprocess.run([tool, "--obj=" + elf, "--functions=short", "--no-inlines", "--basenames"] + [hex(a if not k else a - 4) for k, a in enumerate(at)], capture_output=True, text=True).stdout
    return " < ".join(" ".join(b.split("\n")[:2]) for b in out.strip().split("\n\n"))

results = []
programs = sorted(os.path.join(d, f) for d, _, fs in os.walk(a.folder) for f in fs if f.endswith(".nro"))
for p in programs:
    name = os.path.relpath(os.path.dirname(p), a.folder).replace(os.sep, "/")
    if name == ".": name = os.path.basename(p)[:-4]
    if a.only and a.only not in name: continue
    base = name
    for part, presses in MENUS.get(base, [("", ["0x1@30"] + ["0x400@%d" % k for k in range(75, 400, 40)])]):
      name = base + ("/" + part if part else "")
      with tempfile.TemporaryDirectory() as t:
          frames = os.path.join(a.frames, name.replace("/", "_")) if a.frames else os.path.join(t, "frames")
          os.makedirs(os.path.join(t, "sd", "switch"))
          if a.sd: shutil.copytree(a.sd, os.path.join(t, "sd"), dirs_exist_ok=True)
          cmd = [a.run, p, "--jit", "--vulkan", "--sd", os.path.join(t, "sd"), "--saves", os.path.join(t, "save"), "--frames", frames, "--frame-every", "10",
                 "--max-instructions", "40000000000" if base not in APPS else "4000000000000"] + [x for q in presses for x in ("--press", q)] + (["--gpu-thread", "--core-threads"] if part == "threads" else [])
          try:
              r = subprocess.run(["timeout", "-s", "INT", str(a.timeout)] + cmd, capture_output=True, text=True, errors="replace", timeout=a.timeout + 20, env={**os.environ, "NEXUS_AUDIO": "none", "NEXUS_DRAW_DUMP": "2" if name in a.dump else "0"})
              said = [l for l in r.stderr.splitlines() if "Vulkan device" not in l and "audio to" not in l and not l.startswith("[draw]")]
              draws = [l for l in r.stderr.splitlines() if l.startswith("[draw]")]
              if draws and os.environ.get("GITHUB_ACTIONS"):
                  text = "%0A".join(l[7:] for l in draws).replace(" 0000000000000000", " 0") # (a message holds 4 KB, a step ten of them)
                  for k in range(0, min(len(text), 8 * 3900), 3900): print("::notice title=draws::~%02d~" % (k // 3900) + text[k:k + 3900])
              end = said[-1] if said else ""
              if r.returncode == 124: end = "still running after %d seconds" % a.timeout
              notices = [l.split("notice: ", 1)[1] for l in said if "notice: " in l]
              lost = [l for l in said if " not written " in l]
              if lost: notices.insert(0, "%d frames not written: %s" % (len(lost), lost[0].split(": ", 1)[-1]))
          except subprocess.TimeoutExpired:
              end, notices = "still running after %d seconds" % a.timeout, []
          if base in APPS: # what it wrote about itself
              for d, _, fs in os.walk(os.path.join(t, "sd")):
                  for f in fs:
                      if f.endswith((".log", ".txt")) and not (a.sd and os.path.exists(os.path.join(a.sd, os.path.relpath(os.path.join(d, f), os.path.join(t, "sd"))))):
                          notices.append("%s: %s" % (f, open(os.path.join(d, f), errors="replace").read()[-900:].replace("\n", " / ")))
          shots = sorted(os.listdir(frames), key=lambda f: int(re.sub(r"\D", "", f) or 0)) if os.path.isdir(frames) else []
          path = lambda f: os.path.join(frames, f)
          colours = max((int(re.search(r"(\d+) colours", picture(path(f)))[1]) for f in shots), default=0) if name.startswith(DRAWS) else 0
          if not shots: shown = "no picture"
          elif base in APPS: # ten of its pictures, from the first to the last
              some = sorted({k * (len(shots) - 1) // 9 for k in range(10)})
              shown = " > ".join("%s %s" % (shots[k][6:-4], picture(path(shots[k])).split(", ", 1)[1].split(" (")[0]) for k in some) + "; %d pictures of %s" % (len(shots), shots[-1][6:-4])
          elif part: # what came one after another; its menu has two colours
              pics = [picture(path(f)) for f in shots]
              shown = " > ".join("%s %s" % (f[6:-4], q.split(", ", 1)[1]) for k, (f, q) in enumerate(zip(shots, pics)) if not k or q != pics[k - 1])[:300] + " (%d frames)" % len(shots)
          else: shown = picture(path(shots[-2 if len(shots) > 1 else -1]))
      fine = "all processes exited" in end
      ok = expected[name] in end if name in expected else fine
      if ok and name.startswith(DRAWS) and colours <= 2: ok, shown = False, "NOTHING DRAWN: " + shown
      if not fine: end = re.sub(r"^.*?guest instructions: ", "", re.sub(r"process \S+: ", "", end))
      if not ok and "called from" in end: end += " | " + functions(p, end)
      results.append((ok, fine, name, end, shown, notices))
      print("%s %-44s %s | %s" % ("ok  " if ok else "FAIL", name, "ended" if fine else end[:300 if ok else 1200], shown), flush=True)
      for n in notices[:6]: print("       told: " + n[:240])
bad = [r for r in results if not r[0]]
print("%d programs: %d ended normally, %d otherwise as expected, %d failures" % (len(results), sum(r[1] for r in results), sum(r[0] and not r[1] for r in results), len(bad)))
if os.environ.get("GITHUB_ACTIONS"): # where the run's page shows it (ten lines at most)
    lines = ["%s %s: %s | %s%s" % ("ok" if ok else "FAIL", n, "ended" if f else e[:220 if ok else 900], s, " | told: " + "; ".join(x[:110 if ok else 900] for x in t[:3]) if t else "") for ok, f, n, e, s, t in results]
    step = max(1, (len(lines) + 8) // 9)
    for i in range(0, len(lines), step): print("::notice title=programs::" + "%0A".join(lines[i:i + step]))
sys.exit(bool(bad) or not results)
