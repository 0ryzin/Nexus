# A whole homebrew game in NEXUS's own window (Linux), from the library to the end, for some minutes: its picture has to be
# there and change, make way for NEXUS Home and come back, and the memory must not grow.
#
#   xvfb-run -s "-screen 0 1280x720x24" python3 native_app.py <NEXUS binary> <empty folder> <nexus_engine.so> <program.nro> <its files> <seconds>
import asyncio, os, re, shutil, subprocess, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "perf"))
BIN, D, ENGINE, GAME, FILES, SECONDS = sys.argv[1:7]
os.environ["NEXUS_FAKE_ENGINE"] = "0"
import nexus_harness as H
from xscreen import *
sound_and_pad(D)

fails, colours, grown = [], [], []
def check(ok, msg):
    print(("PASS " if ok else "FAIL ") + msg, flush=True)
    if not ok: fails.append(msg)
def state(): return H.api("/api/state")["emulator"]["state"]
def picture(): # the screen: how many colours, and what tells two pictures apart
    out = subprocess.run("import -window root ppm:- | convert ppm:- -format '%k %#' info:", shell=True, capture_output=True, text=True).stdout.split()
    return (int(out[0]), out[1]) if len(out) == 2 else (0, "")
def common(): # its most frequent colours
    out = subprocess.run("import -window root ppm:- | convert ppm:- -depth 8 -format '%c' histogram:info:", shell=True, capture_output=True, text=True).stdout
    lines = sorted((int(m[1]), m[2]) for m in re.finditer(r"^\s*(\d+):.*?#([0-9A-F]{6})", out, re.M))
    return " ".join(f"{c} {n}" for n, c in lines[:-6:-1])
def memory(): # MB of NEXUS itself, which the game runs in, and of the programs it started
    total = {}
    parent = {}
    for p in filter(str.isdigit, os.listdir("/proc")):
        try:
            s = dict(l.split(":\t", 1) for l in open(f"/proc/{p}/status").read().splitlines() if ":\t" in l)
            parent[int(p)] = int(s["PPid"]); total[int(p)] = int(s.get("VmRSS", "0 kB").split()[0]) // 1024
        except (OSError, ValueError, KeyError): pass
    mine = {proc.pid}
    for _ in range(6): mine |= {p for p, q in parent.items() if q in mine}
    return sum(total[p] for p in mine if p in total)
proc = None

async def main():
    global proc
    folder(D, ENGINE, GAME)
    # beside its name on the SD card
    shutil.copytree(FILES, D + "/System/Engine/independent/sdmc/switch/Colour Test")
    H.configure(BIN, D)
    proc, _ = H.start()
    try:
        H.api("/api/settings", {"emulator": {"independentEngine": True}, "display": {"width": 1280, "height": 720, "fullscreen": False}})
        proc.terminate(); proc.wait()
        proc, _ = H.start()
        await asyncio.sleep(8)
        H.api("/api/library/scan", {})
        await until(lambda: H.api("/api/games").get("games"), 10)
        game = H.api("/api/games")["games"][0]
        check(True, f"in the library: {game['title']}")
        home = picture()
        H.api("/api/launch", {"key": game["key"], "profileId": H.api("/api/profiles")[0]["id"], "force": True}, timeout=60)
        check(await until(lambda: state().get("phase") == "playing", 90) and state().get("embedded"), f"it plays inside NEXUS ({state().get('phase')}, embedded {state().get('embedded')})")
        early = []
        for _ in range(20): early.append(picture()[0]); await asyncio.sleep(1)
        print("PASS colours in the first seconds: " + " ".join(map(str, early)) + "; most: " + common(), flush=True)
        begin, first, seen = time.time(), memory(), set()
        focus([w for w in windows(proc.pid) if size(w)[0] > 600][0])
        ini = open(D + "/System/Engine/config/session.ini").read()
        def bound(what): # the key that the user's bindings give this button or stick direction
            line = next((l for l in ini.splitlines() if l.startswith(what + "=") and "code" in l), "")
            code = re.search(r"code[:$0]*(\d+)", line.split("right:", 1)[-1] if "stick" in what else line)
            return ({str(4 + i): chr(97 + i) for i in range(26)} | {"40": "Return", "51": "semicolon", "44": "space", "79": "Right", "80": "Left", "81": "Down", "82": "Up"}).get(code[1] if code else "", "x")
        a, turn = bound("player_0_button_a"), bound("player_0_rstick")
        print(f"PASS keys: A is {a}, held down while it plays: {turn}", flush=True)
        for _ in range(4): # its menu, single player, a new game, the way in
            key_down(a, True); await asyncio.sleep(0.3); key_down(a, False); await asyncio.sleep(1.5); early.append(picture()[0])
        print("PASS colours while starting a game: " + " ".join(map(str, early[20:])) + "; most: " + common(), flush=True)
        await asyncio.sleep(10)
        key_down(turn, True) # (from here on the picture changes all the time)
        while time.time() - begin < float(SECONDS):
            c, h = picture(); seen.add(h); colours.append(c)
            if len(colours) % 10 == 0: grown.append(memory())
            if not state().get("running"): break
            await asyncio.sleep(5)
        last = memory()
        st = state()
        check(st.get("running"), f"it still runs after {int(time.time() - begin)} seconds {'' if st.get('running') else st}")
        check(min(colours) > 256 and len(seen) > len(colours) // 2, f"{len(seen)} different pictures of {len(colours)}, {min(colours)} to {max(colours)} colours; before it {home[0]}")
        check(last < first + 150, f"memory: {first} MB at the start, {last} MB at the end ({' '.join(map(str, grown))} on the way)")
        print("PASS its status: " + ", ".join(f"{k} {v}" for k, v in st.items() if v not in (None, "", False, 0) and len(str(v)) < 90), flush=True)
        H.api("/api/emulator/suspend", {"on": True})
        await asyncio.sleep(3); a = picture(); await asyncio.sleep(3)
        H.api("/api/emulator/suspend", {"on": False})
        key_down(turn, False); key_down(turn, True); await asyncio.sleep(3); b = {picture()[1]}
        for _ in range(4): await asyncio.sleep(1); b.add(picture()[1])
        check(a[1] not in b and len(b) > 1, f"NEXUS Home over the paused game, and on ({len(b)} different pictures after it)")
        key_down(turn, False)
        H.api("/api/emulator/stop", {"force": False})
        check(await until(lambda: not state().get("running"), 20) and proc.poll() is None, "closed: NEXUS is back")
    finally:
        if fails:
            print("colours:", colours[:40])
            for r, _, files in os.walk(D + "/System"):
                for f in files:
                    if f.endswith((".log", ".json")) and ("report" in r or f.endswith(".log")): print("---", f, "".join(open(os.path.join(r, f), errors="replace").readlines()[-15:]))
        proc.terminate(); proc.wait()
    sys.exit(1 if fails else 0)
asyncio.run(main())
