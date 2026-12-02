# UI test (CI): the Multiplayer screen against the test engine's in-memory room. It opens from the
# Home shortcut bar, shows the idle choices, hosts a session (through the API, as the dialogs do),
# shows the player list and the invite code, checks a damaged invite is refused, and closes it.
#   python3 multiplayer.py <NEXUS binary> <portable data folder>
import asyncio, os, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "perf"))
import nexus_harness as H
from playwright.async_api import async_playwright

H.configure(sys.argv[1], sys.argv[2])
fails = []
def check(ok, msg):
    print(("PASS " if ok else "FAIL ") + msg)
    if not ok: fails.append(msg)

async def main():
    p, _ = H.start()
    async with async_playwright() as pw:
        b = await pw.chromium.launch(executable_path="/usr/bin/google-chrome")
        pg = await b.new_page(viewport={"width": 1280, "height": 800})
        errs = []
        pg.on("pageerror", lambda e: errs.append(str(e)))
        await H.enter(pg)
        check(await pg.evaluate("homeDockItems().some(x => x.id === 'multiplayer')"), "Multiplayer is in the shortcut bar")
        await pg.evaluate("homeDockItems().find(x => x.id === 'multiplayer').run()"); await pg.wait_for_timeout(700)
        txt = await pg.evaluate("document.querySelector('.sheet')?.textContent || ''")
        check("Host a session" in txt and "Join with an invite code" in txt and "Join by address" in txt, "idle screen offers host, invite and address")
        check("only games that support local wireless" in txt, "says which games can use it")
        g = await pg.evaluate("S.games.find(x => x.titleId)")
        check(g is not None, "the fixture has a game with a title ID")
        st = H.api("/api/multiplayer")
        check(st["role"] == "none" and st["engine"] is True, "no session at first")
        r = H.api("/api/multiplayer/host", {"name": "UI test", "gameKey": g["key"], "password": "", "visible": False, "nickname": "Tom", "max": 4})
        check(r["role"] == "host" and r["state"] == "connected", f"hosting ({r['role']}, {r['state']})")
        await pg.wait_for_timeout(2500)
        txt = await pg.evaluate("document.querySelector('.sheet')?.textContent || ''")
        check("you are hosting" in txt and "Player 1 (host)" in txt and "Tom" in txt, "the screen shows the session and the host as Player 1")
        check("Make an invite code" in txt and "Close the session" in txt, "invite and close are offered")
        try:
            H.api("/api/multiplayer/invite/check", {"invite": "NXMP1-ZZZ"}); bad = False
        except Exception: bad = True
        check(bad, "a damaged invite is refused")
        H.api("/api/multiplayer/leave", {})
        await pg.wait_for_timeout(2500)
        txt = await pg.evaluate("document.querySelector('.sheet')?.textContent || ''")
        check("Host a session" in txt, "back to the idle screen after closing")
        check(not errs, f"no page errors {errs}")
        await b.close()
    p.terminate()
    print("FAILED" if fails else "ALL PASSED")
    sys.exit(1 if fails else 0)

asyncio.run(main())
