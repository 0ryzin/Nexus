# End-to-end test of NEXUS's own window (Windows: WebView2; Linux: GTK and WebKitGTK, `go build -tags
# webkitgtk`) with the independent engine: the game is started, its picture has to appear inside the NEXUS window, take keys,
# follow the window's size, make way for NEXUS Home, and leave NEXUS as it was. The interface is NEXUS's
# own page in NEXUS's own window; only the start and the end come through its local interface.
#
#   xvfb-run -s "-screen 0 1280x720x24" python3 native_window.py \
#       <NEXUS binary> <empty folder> <nexus_engine.so> <game_test.nro> [screenshot folder]
import asyncio, json, os, subprocess, sys, threading, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "perf"))
BIN, D, ENGINE, GAME = sys.argv[1:5]
SHOTS = sys.argv[5] if len(sys.argv) > 5 else None
os.environ["NEXUS_FAKE_ENGINE"] = "0"
import nexus_harness as H
if os.name == "nt": from winscreen import *
else: from xscreen import *
sound_and_pad(D)

fails = []
def check(ok, msg):
    print(("PASS " if ok else "FAIL ") + msg, flush=True)
    if not ok: fails.append(msg)
def logs(d):
    out = ""
    for r, _, files in os.walk(os.path.join(d, "System")):
        for f in files:
            if f.endswith(".log"): out += "".join(open(os.path.join(r, f), errors="replace").readlines()[-40:])
    return out
where = 0 # the engine library in memory (Windows: one place for all programs that have the same file open)
def place():
    global where
    if os.name != "nt": return
    import ctypes, glob
    for f in glob.glob(D + "/**/nexus_engine.dll", recursive=True):
        try: where = where or ctypes.WinDLL(os.path.abspath(f))._handle
        except OSError as e: print("(the library:", e, ")")
def ended(e): # NEXUS went away in the middle: where, for a report that is read far from here
    time.sleep(3)
    print(f"FAIL {type(e).__name__} at line {e.__traceback__.tb_lineno if e.__traceback__ else 0}; NEXUS's exit code {proc.poll()}; the library is at {where:#x}")
    import glob
    for f in glob.glob(D + "/**/crash*.txt", recursive=True) + glob.glob(D + "/**/crash*.log", recursive=True) + [D + "/stderr.txt"]:
        if not os.path.isfile(f): continue
        lines = [l.strip() for l in open(f, errors="replace") if l.strip()]
        for i in range(0, min(len(lines), 60), 12): print("FAIL " + os.path.basename(f) + ": " + " | ".join(lines[i:i + 12])[:1500])
def shot(name):
    if SHOTS: screenshot(os.path.join(SHOTS, name + ".png"))
def state(): return H.api("/api/state")["emulator"]["state"]
def big(): return [w for w in windows(proc.pid) if size(w)[0] > 600]
proc = None

def look(y=0.8): # a point of the NEXUS window away from the game's black square
    w = big()
    if not w: return ""
    a, b = size(w[0]); x0, y0 = origin(w[0])
    return pixel(x0 + a // 2, y0 + int(b * y))

async def main():
    global proc
    folder(D, ENGINE, GAME, production=True)
    H.configure(BIN, D)
    proc, _ = H.start()
    try:
        H.api("/api/settings", {"emulator": {"independentEngine": True}, "display": {"width": 960, "height": 600, "fullscreen": False}})
        proc.terminate(); proc.wait()
        proc, _ = H.start() # the choice of the engine takes effect when NEXUS starts
        check(await until(lambda: len(big()) == 1, 30), f"one NEXUS window {[size(w) for w in big()]}")
        win = big()[0]
        await until(lambda: look(0.3) not in ("000000", "ffffff"), 30) # its page has drawn something
        await asyncio.sleep(4)
        shot("native-home")
        H.api("/api/library/scan", {})
        ind = H.api("/api/state")["emulator"]["independent"]
        check(ind.get("present") and ind.get("selected") and not ind.get("problem"), f"the independent engine is chosen and intact {ind}")
        await until(lambda: H.api("/api/games").get("games"), 10)
        games = H.api("/api/games")["games"]
        key = next(g["key"] for g in games if "Colour" in g["title"] and g["kind"] != "update")
        profile = H.api("/api/profiles")[0]["id"]
        place()
        H.api("/api/launch", {"key": key, "profileId": profile, "force": True}, timeout=60)
        if SHOTS: await asyncio.sleep(0.25); shot("native-loading")
        ok = await until(lambda: look() == BLUE, 40)
        await asyncio.sleep(0.5)
        shot("native-game")
        st = state()
        check(ok and st.get("embedded") and st.get("phase") == "playing", f"the game's picture is in it ({look()}, embedded {st.get('embedded')}, {st.get('phase')})")
        check(big() == [win], f"and there is no other window {[size(w) for w in big()]}")
        check(st.get("independent") and st.get("engineName", "").startswith("NEXUS "), f"NEXUS says which engine runs it ({st.get('engineName')})")
        ini = open(D + "/System/Engine/config/session.ini").read()
        code = next(l.split("code:")[1].split(",")[0] for l in ini.splitlines() if l.startswith("player_0_button_a=") and "code:" in l)
        a = ({str(4 + i): chr(97 + i) for i in range(26)} | {"40": "Return", "51": "semicolon", "44": "space"})[code]
        focus(win)
        await asyncio.sleep(0.3)
        key_down(a, True)
        check(await until(lambda: look() == GREEN), f"A ({a}) reaches the game ({look()})")
        key_down(a, False)
        check(await until(lambda: look() == BLUE), "and its release")
        # the mouse turns the camera (the right stick) while the game has it; it is free while NEXUS is not in front, and
        # the game takes it again when NEXUS comes back, without a click
        async def turns(s=10):
            """The mouse goes to and fro while the picture is looked at (a look takes long on a slow computer, and the camera stops with the mouse)."""
            going = True
            def move():
                k = 0
                while going:
                    mouse_moved(14 if k // 10 % 2 else -14, 0)
                    k += 1
                    time.sleep(0.03)
            mover = threading.Thread(target=move); mover.start()
            seen, end = [], time.time() + s
            try:
                while time.time() < end:
                    seen.append(await asyncio.to_thread(look))
                    if seen[-1] == VIOLET: return True
            finally:
                going = False; mover.join()
            print("  seen:", *dict.fromkeys(seen))
            return False
        check(await turns(), "the mouse turns the camera")
        check(not mouse_free(), f"the game holds the mouse {mouse_state()}")
        check(await until(lambda: look() == BLUE), "and the camera stops with it")
        leave()
        check(await until(mouse_free), "another program in front: the mouse is free")
        focus(win)
        check(await until(lambda: not mouse_free()), f"NEXUS in front again: the game takes it back {mouse_state()}")
        check(await turns(), "and it turns the camera again")
        left_closed()
        await until(lambda: look() == BLUE)
        await asyncio.sleep(1)
        heard = tone()
        for _ in range(8): # (a slow computer has gaps in the sound)
            if heard[0] > 500 and abs(heard[1] - 1000) < 60: break
            await asyncio.sleep(1); heard = tone()
        check(heard[0] > 500 and abs(heard[1] - 1000) < 60, f"the game is heard: {heard[1]} Hz, loudest {heard[0]}")
        pad()
        check(await until(lambda: any(p["connected"] for p in H.api("/api/controllers")["pads"])), "a controller is plugged in")
        await asyncio.sleep(1)
        got = None
        for bit in (0, 1): # (which of the two is A is the user's layout)
            pad(1 << bit)
            if await until(lambda: look() == GREEN, 4): got = bit; break
        check(got is not None and await until(rumble, 3), f"A on the controller (button {got}), and it vibrates")
        pad()
        check(await until(lambda: look() == BLUE), "and its release")
        pad_gone()
        H.api("/api/emulator/suspend", {"on": True})
        check(await until(lambda: look() not in (BLUE, GREEN)), f"NEXUS shows again over the paused game ({look()})")
        check(await until(mouse_free), "and the mouse is free")
        await asyncio.sleep(0.5); shot("native-home-paused")
        H.api("/api/emulator/suspend", {"on": False})
        check(await until(lambda: look() == BLUE), "and the game after it")
        H.api("/api/emulator/stop", {"force": False})
        check(await until(lambda: not state().get("running"), 15) and await until(lambda: look() != BLUE), "closed: NEXUS is back")
        check(proc.poll() is None and big() == [win], "in the same window")
        H.api("/api/settings", {"emulator": {"independentEngine": False}})
        try: H.api("/api/launch", {"key": key, "profileId": profile, "force": True}, timeout=60); why = "it started"
        except Exception as e: why = str(e) + (e.read().decode() if hasattr(e, "read") else "")
        check("Close and open NEXUS again" in why and not state().get("running"), f"the other engine chosen: no game starts on this one ({why[:160]})")
        await asyncio.sleep(1); shot("native-after")
    except Exception as e:
        fails.append(str(e))
        ended(e)
    finally:
        if fails: print(logs(D))
        proc.terminate(); proc.wait()
    sys.exit(1 if fails else 0)
asyncio.run(main())
