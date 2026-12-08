# UI test (CI): the startup animation after the "OOT Launch" animation was removed (0.9.13).
#   - Settings has no animation chooser and no OOT background option; the NEXUS animation's own
#     options (length, sound, colour) and the preview are there
#   - an old settings file that chose OOT Launch loads: its other startup values are kept, the
#     removed keys are dropped (the file is backed up first) and the NEXUS animation plays
#   - nothing of the removed animation is served or requested
#   python3 startup_animation.py <NEXUS binary> <portable data folder>
import asyncio, glob, json, os, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "perf"))
import nexus_harness as H
from playwright.async_api import async_playwright
import urllib.request, urllib.error

H.configure(sys.argv[1], sys.argv[2])
fails = []
def check(ok, msg):
    print(("PASS " if ok else "FAIL ") + msg)
    if not ok: fails.append(msg)

def status(path):
    try: return urllib.request.urlopen(f"http://localhost:{H.PORT}{path}", timeout=5).status
    except urllib.error.HTTPError as e: return e.code

def settings_file():
    f = glob.glob(os.path.join(H.D, "**", "settings.json"), recursive=True)
    f = [x for x in f if os.sep + "Settings" + os.sep in x]
    return f[0] if f else None

async def main():
    p, _ = H.start()
    path = settings_file()
    check(bool(path), f"found the settings file ({path and os.path.relpath(path, H.D)})")
    p.terminate(); p.wait()

    # an installation that chose OOT Launch before it was removed
    old = json.load(open(path))
    old.setdefault("startup", {}).update({"enabled": True, "animation": "oot", "ootHome": True, "style": "short", "color": "#2860c8", "sound": False})
    with open(path, "w") as f: json.dump(old, f)
    p, _ = H.start()
    st = H.api("/api/state")["settings"]["startup"]
    check("animation" not in st and "ootHome" not in st, f"the removed settings are gone from the state {sorted(st)}")
    check(st["style"] == "short" and st["color"] == "#2860c8" and st["sound"] is False, f"the user's other startup choices are kept {st}")
    on_disk = json.load(open(path))["startup"]
    check("animation" not in on_disk and "ootHome" not in on_disk, "the settings file was rewritten without them")
    bak = path + ".before-oot-removal"
    check(os.path.isfile(bak) and json.load(open(bak))["startup"].get("animation") == "oot", "the old file was kept once as a backup")
    H.api("/api/settings", {"startup": {"enabled": True, "sound": True}})
    check(not any(k in H.api("/api/state")["settings"]["startup"] for k in ("animation", "ootHome")), "a settings change does not bring them back")
    H.api("/api/settings", {"startup": {"animation": "oot", "ootHome": True}})
    check(not any(k in json.load(open(path))["startup"] for k in ("animation", "ootHome")), "an old client sending them is ignored")

    check(status("/bootoot.js") == 404 and status("/assets/sounds/oot_launch.wav") == 404, "the removed animation's script and sound are not served")

    errs, reqs = [], []
    async with async_playwright() as pw:
        b = await pw.chromium.launch(executable_path="/usr/bin/google-chrome")
        ctx = await b.new_context(viewport={"width": 1280, "height": 720})
        pg = await ctx.new_page()
        pg.on("pageerror", lambda e: errs.append(str(e)))
        pg.on("request", lambda r: reqs.append(r.url))
        pg.on("requestfailed", lambda r: reqs.append("FAILED " + r.url))
        await pg.goto(f"http://localhost:{H.PORT}/")
        await pg.wait_for_function("document.querySelector('#boot')", timeout=10000)
        has = await pg.evaluate("({ oot: !!document.querySelector('#boot.oot, #boot [class*=oot]'), logo: !!document.querySelector('#boot-logo'), fn: typeof Boot.goOOT, hook: typeof ootHomeWallpaper })")
        check(not has["oot"] and has["logo"] and has["fn"] == "undefined" and has["hook"] == "undefined", f"the NEXUS animation plays; nothing of the removed one exists {has}")
        await pg.wait_for_function("!document.querySelector('#boot')", timeout=15000)
        await pg.wait_for_timeout(600)
        check(await pg.evaluate("S.screen") in ("home", "who"), "the NEXUS animation ends in Home")
        check(not [r for r in reqs if "oot" in r.lower().replace("boot", "").replace("root", "")], f"nothing of the removed animation is requested {[r for r in reqs if 'oot' in r.lower().replace('boot','')][:3]}")

        # Settings: no chooser, no OOT background row; the NEXUS options and the preview remain
        await pg.evaluate("goHome()"); await pg.wait_for_timeout(300)
        await pg.evaluate("showSettings('general')"); await pg.wait_for_timeout(700)
        rows = await pg.evaluate("[...document.querySelectorAll('#set-panel .row')].map(r => r.querySelector('.rl > span')?.firstChild?.textContent)")
        check("Startup animation" not in rows and "OOT Launch background on Home" not in rows, f"no animation chooser and no OOT background option {rows}")
        check(all(r in rows for r in ("Play startup animation", "Length", "Startup sound", "Background colour", "Preview startup animation")), "the NEXUS animation's options and the preview are there")
        text = await pg.evaluate("document.querySelector('#set-panel').textContent")
        check("OOT" not in text and "Ocarina" not in text, "no mention of OOT Launch in the settings page")
        await pg.evaluate("setTimeout(() => Boot.preview(), 50)")
        await pg.wait_for_function("document.querySelector('#boot-logo')", timeout=5000)
        await pg.wait_for_function("!document.querySelector('#boot')", timeout=15000)
        check(True, "the preview plays the NEXUS animation and ends")
        await ctx.close(); await b.close()
    H.api("/api/settings", {"startup": {"enabled": False}})
    p.terminate()
    check(not errs, f"no script errors {errs}")
    sys.exit(1 if fails else 0)

asyncio.run(main())
