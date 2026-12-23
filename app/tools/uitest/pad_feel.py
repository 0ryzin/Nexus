# UI test: a controller's sticks and vibration (padfeel.js, padfeel.go) with the stand-in engine, whose controller does what
# a file says.
#
#   python3 pad_feel.py <NEXUS binary> <portable data folder> [screenshot folder]
import asyncio, json, os, sys, tempfile
from playwright.async_api import async_playwright
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "perf"))
from nexus_harness import *
configure(sys.argv[1], sys.argv[2])
SHOTS = sys.argv[3] if len(sys.argv) > 3 else None
LIVE = os.path.join(tempfile.mkdtemp(), "live.json")
os.environ["NEXUS_FAKE_PAD_LIVE"] = LIVE
def pad(lx=0.0, ly=0.0, rx=0.0, ry=0.0, lt=0.0, connected=True):
    with open(LIVE + ".new", "w") as f: json.dump({"connected": connected, "raw": [lx, ly, rx, ry], "sticks": [lx, ly, rx, ry], "triggers": [lt, 0]}, f)
    os.replace(LIVE + ".new", LIVE)

async def main():
    pad()
    p, _ = start()
    bad = 0
    def check(cond, msg):
        nonlocal bad
        print(("PASS " if cond else "FAIL ") + msg, flush=True)
        bad += not cond
    def feel(): return next(k for k in api("/api/controllers?profile=")["pads"] if "Xbox" in k["name"]).get("feel")
    async with async_playwright() as pw:
        b = await pw.chromium.launch(executable_path="/usr/bin/google-chrome")
        pg = await b.new_page(viewport={"width": 1280, "height": 760})
        errors = []
        pg.on("pageerror", lambda e: errors.append(str(e)))
        await enter(pg)
        d = api("/api/controllers?profile=")
        check(d["canFeel"] and len(d["pads"]) == 2, "the engine has controller settings")
        await pg.evaluate("""async () => { const d = await api('/api/controllers?profile=');
            padFeelSheet(d.pads.find(p => p.name.includes('Xbox')), d.feelDefault); }""")
        pad(0.5, 0.5, lt=0.6)
        await pg.wait_for_function("document.querySelector('.pf-stick small')?.textContent === '71%' && document.querySelector('.pf-trigger.on')", timeout=4000)
        check(True, "the page shows what the controller does")
        if SHOTS: await pg.screenshot(path=os.path.join(SHOTS, "pad-feel.png"))
        await pg.evaluate("""() => { const i = document.querySelectorAll('.sheet input[type=range]')[0]; i.value = 25; i.dispatchEvent(new Event('input')); }""")
        await pg.wait_for_timeout(600)
        f = feel()
        check(f and f["sticks"][0]["inner"] == 0.25 and f["sticks"][1]["inner"] == 0.1 and f["trigger"] == 0.3, f"the left dead zone is kept: {f}")
        pad(0.1, 0, 0, -0.05)
        await pg.get_by_text("Calibrate the sticks").click()
        await pg.get_by_role("button", name="Next").click()
        await pg.wait_for_function("document.querySelector('.dialog h2').textContent.startsWith('Turn')", timeout=6000)
        await pg.get_by_role("button", name="Done").click()
        check(await pg.locator(".dialog").count() == 1, "not done before both sticks went all around")
        for x, y in ((0.9, 0), (0, 1), (-0.7, 0), (0, -1)):
            pad(x, y, y, x)
            await pg.wait_for_timeout(160)
        if SHOTS: await pg.screenshot(path=os.path.join(SHOTS, "pad-calibrate.png"))
        pad(0.1, 0, 0, -0.05)
        await pg.get_by_role("button", name="Done").click()
        await pg.wait_for_function("!document.querySelector('.dialog')", timeout=3000)
        await pg.wait_for_timeout(300)
        s = feel()["sticks"]
        near = lambda a, b: all(abs(x - y) < 0.01 for x, y in zip(a, b))
        check(near(s[0]["centre"], [0.1, 0]) and near(s[0]["low"], [-0.7, -1]) and near(s[0]["high"], [0.9, 1]) and near(s[1]["centre"], [0, -0.05]) and near(s[1]["high"], [1, 0.9]) and s[0]["inner"] == 0.25,
              f"the calibration is kept: {s}")
        check(await pg.evaluate("!S.sticksBusy"), "the sticks move the selection again")
        await pg.get_by_text("Restore defaults").click()
        await pg.wait_for_timeout(400)
        check(feel() is None, "the defaults again")
        pad(connected=False)
        await pg.wait_for_function("document.querySelector('.sheet .note').textContent.includes('not connected')", timeout=3000)
        check(not errors, f"no script errors {errors}")
        await b.close()
    p.terminate(); p.wait()
    sys.exit(1 if bad else 0)
asyncio.run(main())
