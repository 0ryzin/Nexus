# End-to-end test (Linux, X11): the real NEXUS application with the real independent engine
# (engine/nexus) and a small guest program as the game, started from the library as a user does.
# Chrome shows the interface in an app window on the X display, and the engine draws the game inside
# that window (NEXUS_DEV_WINDOW stands for the NEXUS window's handle). What is checked is read from
# the screen; keys are typed through the X server.
#
#   xvfb-run -s "-screen 0 1280x720x24" python3 independent_engine.py \
#       <NEXUS binary> <empty folder> <nexus_engine.so> <game_test.nro, or the game in another form> [screenshot folder]
import asyncio, ctypes, hashlib, json, os, shutil, subprocess, sys, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "perf"))
BIN, D, ENGINE, GAME = sys.argv[1:5]
SHOTS = sys.argv[5] if len(sys.argv) > 5 else None
os.environ["NEXUS_FAKE_ENGINE"] = "0"
import nexus_harness as H
from playwright.async_api import async_playwright

fails = []
def check(ok, msg):
    print(("PASS " if ok else "FAIL ") + msg, flush=True)
    if not ok: fails.append(msg)

from xscreen import *
sound_and_pad(D)
from xscreen import X, T, dpy, root
def shot(name):
    if SHOTS: subprocess.run(["import", "-window", "root", os.path.join(SHOTS, name + ".png")])
def tree(path): # every file below, by content
    return {os.path.relpath(os.path.join(d, f), path): hashlib.sha256(open(os.path.join(d, f), "rb").read()).hexdigest() for d, _, fs in os.walk(path) for f in fs}
def state(): return H.api("/api/state")["emulator"]["state"]


def pads(): return [p["name"] for p in H.api("/api/controllers")["pads"] if p["connected"]]

async def main():
    folder(D, ENGINE, GAME)
    H.configure(BIN, D)
    async with async_playwright() as pw:
        before = set(children(root))
        b = await pw.chromium.launch(executable_path="/usr/bin/google-chrome", headless=False,
                                     args=["--window-position=0,0", "--window-size=1280,720", "--kiosk", "--disable-gpu", "--no-first-run"])
        ctx = await b.new_context(no_viewport=True)
        pg = await ctx.new_page()
        errs = []
        pg.on("pageerror", lambda e: errs.append(str(e)))
        await until(lambda: any(size(w)[0] > 1000 for w in children(root) if w not in before))
        win = next(w for w in children(root) if w not in before and size(w)[0] > 1000)
        os.environ["NEXUS_DEV_WINDOW"] = str(win)
        p, _ = H.start()
        try:
            first = H.api("/api/state")["emulator"]["independent"]
            check(first.get("present") and not first.get("selected"), f"the NEXUS Engine is the one in use until the user chooses {first}")
            H.api("/api/settings", {"emulator": {"independentEngine": True}})
            p.terminate(); p.wait()
            p, _ = H.start() # the choice of the engine takes effect when NEXUS starts
            H.api("/api/library/scan", {})
            # what the production engine keeps: saves, keys, firmware (made-up files)
            nand = os.path.join(D, "System", "Engine", "nand", "user", "save", "0000000000000000", "00000000000000010000000000000001", "0100000000010000")
            os.makedirs(nand, exist_ok=True)
            open(nand + "/progress.sav", "wb").write(bytes(range(256)) * 40)
            for f, t in (("keys/prod.keys", "made_up = 00\n"), ("nand/system/Contents/registered/a.nca", "made up")):
                os.makedirs(os.path.dirname(os.path.join(D, "System", "Engine", f)), exist_ok=True)
                if f.startswith("keys/") and not GAME.endswith((".nro", ".nso")): continue # (the test's own are there)
                open(os.path.join(D, "System", "Engine", f), "w").write(t)
            kept = {k: tree(os.path.join(D, "System", "Engine", k)) for k in ("nand", "keys")}
            await H.enter(pg)
            await pg.bring_to_front()
            X.XSetInputFocus(dpy, win, 2, 0); X.XSync(dpy, 0)
            ind = H.api("/api/state")["emulator"]["independent"]
            check(ind.get("present") and ind.get("selected") and not ind.get("problem"), f"the independent engine is chosen and intact {ind}")
            shot("e2e-home")
            await pg.evaluate("launchGame(S.games.find(g => g.title.includes('Colour') && g.kind !== 'update').key, true)")
            seen = set()
            for _ in range(60):
                seen.add(await pg.evaluate("document.querySelector('.lx-status')?.textContent || ''"))
                if state().get("phase") == "playing": break
                await asyncio.sleep(0.05)
            check(any(seen - {""}), f"NEXUS's loading screen: {sorted(seen - {''})}")
            ok = await until(lambda: pixel() == BLUE, 20)
            shot("e2e-game")
            st = state()
            check(ok and st.get("embedded") and st.get("phase") == "playing", f"the game's picture is inside the NEXUS window ({pixel()}, embedded {st.get('embedded')})")
            check(len([w for w in children(root) if size(w)[0] > 300 and w not in before]) == 1, "no other window")
            if os.environ.get("NEXUS_ONLY_START"): # (one game in all the forms users have it: independent_formats.sh)
                H.api("/api/emulator/stop", {"force": False})
                check(await until(lambda: not state().get("running"), 15), "closed")
                return
            ini = open(D + "/System/Engine/config/session.ini").read() if os.path.exists(D + "/System/Engine/config/session.ini") else ""
            keys = {b: next((l.split("code:")[1].split(",")[0] for l in ini.splitlines() if l.startswith(f"player_0_button_{b}=") and "code:" in l), None) for b in ("a", "y", "plus")}
            names = {str(4 + i): chr(97 + i) for i in range(26)} | {"40": "Return", "51": "semicolon", "44": "space"} | {str(30 + i): str(i + 1) for i in range(9)}
            print("     keys of A, Y and Plus in NEXUS's settings:", keys)
            a, y, plus = (names.get(keys[b] or "") for b in ("a", "y", "plus"))
            code = X.XKeysymToKeycode(dpy, X.XStringToKeysym((a or "c").encode()))
            T.XTestFakeKeyEvent(dpy, code, 1, 0); X.XSync(dpy, 0)
            check(await until(lambda: pixel() == GREEN), f"A ({a}) by the user's own key binding")
            T.XTestFakeKeyEvent(dpy, code, 0, 0); X.XSync(dpy, 0)
            check(await until(lambda: pixel() == BLUE), "and released")
            # sound: the game's 1 kHz tone, through the console's audio renderer to the output
            await asyncio.sleep(0.6)
            low = tone()
            check(low[0] > 500 and abs(low[1] - 1000) < 15, f"the game is heard: {low[1]} Hz, loudest {low[0]}")
            T.XTestFakeKeyEvent(dpy, code, 1, 0); X.XSync(dpy, 0)
            await asyncio.sleep(1.2)
            loud = tone()
            T.XTestFakeKeyEvent(dpy, code, 0, 0); X.XSync(dpy, 0)
            check(abs(loud[0] - 2 * low[0]) <= 4, f"twice as loud while A is held ({loud[0]})")
            # a controller, plugged in while the game runs
            check(not pads(), "no controller yet")
            pad()
            check(await until(pads), f"NEXUS sees a controller {pads()}")
            await asyncio.sleep(1)
            seen_a = None
            for bit in (0, 1): # (which of the two is A is the user's layout)
                pad(1 << bit)
                if await until(lambda: pixel() == GREEN, 3): seen_a = bit
                if seen_a is not None: break
            check(seen_a is not None, f"A on the controller (button {seen_a})")
            check(await until(rumble, 3), "it vibrates")
            pad()
            check(await until(lambda: pixel() == BLUE), "and released")
            before_stick = pixel(640, 180)
            pad(0, 32767, 0)
            check(before_stick == BLACK and await until(lambda: pixel(640, 180) == BLUE), f"the left stick moves the square ({before_stick}, {pixel(640, 180)})")
            pad()
            check(await until(lambda: pixel(640, 180) == BLACK), "and back")
            pad_gone()
            check(await until(lambda: not pads()), "unplugged")
            key_down(a or "c", True)
            check(await until(lambda: pixel() == GREEN), "the keyboard still works")
            key_down(a or "c", False)
            await until(lambda: pixel() == BLUE)
            # the console's keyboard: NEXUS's own box, typed into, back in the game
            key(y or "v")
            check(await until(lambda: (state().get("dialog") or {}).get("kind") == "keyboard"), "the game asks for a name")
            await pg.wait_for_function("document.querySelector('.game-dialog input')", timeout=8000)
            await asyncio.sleep(0.8)
            shot("e2e-keyboard")
            X.XSetInputFocus(dpy, win, 2, 0); X.XSync(dpy, 0)
            await pg.keyboard.type("Zoë"); await pg.keyboard.press("Enter")
            check(await until(lambda: pixel() == YELLOW), f"the game has the typed text ({pixel()})")
            # NEXUS Home and back
            await pg.evaluate("suspendGame()")
            check(await until(lambda: pixel() not in (YELLOW, BLUE) and state().get("suspended")), "NEXUS Home shows")
            await asyncio.sleep(0.6); shot("e2e-nexus-home")
            check(tone()[0] == 0, "the paused game is silent")
            await pg.evaluate("resumeGame()")
            check(await until(lambda: pixel() == YELLOW), "and the game again")
            # stopped by NEXUS
            H.api("/api/emulator/stop", {"force": False})
            check(await until(lambda: not state().get("running"), 15) and await until(lambda: pixel() not in (YELLOW, BLUE)), "closed: back in the library")
            saves = os.path.join(D, "System", "Engine")
            now = {k: tree(os.path.join(saves, k)) for k in kept}
            check(now == kept and any("progress.sav" in f for f in kept["nand"]), f"the production engine's saves, keys and firmware are unchanged ({sum(map(len, kept.values()))} files)")
            check(os.path.isdir(saves + "/independent/save"), "its own save folder")
            users = [f.split("-")[0].lower() for f in os.listdir(os.path.join(D, "System", "UserData", "Saves"))]
            made = [f.lower() for _, dirs, _ in os.walk(saves + "/independent/save") for f in dirs]
            check(any(u in f for u in users if len(u) == 32 for f in made), f"a save for the user who plays {users} {made}")
            check(not errs, f"no script errors {errs}")
        finally:
            if fails:
                log = subprocess.run(f"tail -n 25 {D}/System/Logs/*.log", shell=True, capture_output=True, text=True).stdout
                print(log)
            p.terminate(); p.wait()
            await b.close()
    sys.exit(1 if fails else 0)
asyncio.run(main())
sys.exit(1 if fails else 0)
