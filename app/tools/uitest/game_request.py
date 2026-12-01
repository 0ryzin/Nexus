# UI test (CI): a game asked for from outside (a game's Steam entry, --game) starts in the open
# NEXUS (0.9.8). The request is handed over the way a second start does on Windows (a request
# file the running NEXUS watches); by Title ID, and an unknown game is reported, never started.
#   python3 game_request.py <NEXUS binary> <portable data folder>
import asyncio, os, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "perf"))
import nexus_harness as H
from playwright.async_api import async_playwright

H.configure(sys.argv[1], sys.argv[2])
fails = []
def check(ok, msg):
    print(("PASS " if ok else "FAIL ") + msg)
    if not ok: fails.append(msg)

def request(id):
    p = os.path.join(sys.argv[2], "System", "game-request.txt")
    with open(p + ".new", "w") as f: f.write(id)
    os.rename(p + ".new", p)

async def main():
    p, _ = H.start()
    try:
        async with async_playwright() as pw:
            b = await pw.chromium.launch(executable_path="/usr/bin/google-chrome")
            pg = await b.new_page(viewport={"width": 1280, "height": 800})
            await H.enter(pg)
            g = await pg.evaluate("(() => { const g = S.games.find(isPlayable); return [g.key, g.titleId, g.title]; })()")
            request("nope-not-a-game")
            await pg.wait_for_timeout(2500)
            msg = await pg.evaluate("document.querySelector('.dialog')?.innerText || ''")
            check("not in your NEXUS library" in msg and not await pg.evaluate("!!S.playing"), "an unknown game is reported and nothing starts")
            await pg.evaluate("(() => { Nav.top()?.close?.(); return 1; })()")
            request(g[1])  # by Title ID
            ok = False
            for _ in range(300):
                # "Who's playing?" first when there are several users, and "No firmware installed"
                # when an earlier test removed the fixture's firmware, as for any start
                await pg.evaluate("(() => { const w = document.querySelector('.wp-layer .wp-user:not([disabled])'); if (w) w.click(); const pa = [...document.querySelectorAll('.dialog button')].find(b => b.textContent === 'Play anyway'); if (pa) pa.click(); return 1; })()")
                if await pg.evaluate(f"!!(S.playing && S.playing.gameKey === '{g[0]}')"):
                    ok = True
                    break
                await pg.wait_for_timeout(100)
            if not ok:
                print("state:", await pg.evaluate("JSON.stringify({ screen: S.screen, playing: S.playing && S.playing.gameKey, dialog: document.querySelector('.dialog')?.innerText?.slice(0, 200), layers: Nav.layers?.map(l => l.name) })"))
            check(ok, f"the requested game ({g[2]}) starts in the open NEXUS")
            check(not os.path.exists(os.path.join(sys.argv[2], "System", "game-request.txt")), "the request is used once")
            try: H.api("/api/emulator/stop", {})
            except Exception: pass
            await b.close()
    finally:
        p.terminate()
    print("ALL PASSED" if not fails else f"{len(fails)} FAILED")
    sys.exit(1 if fails else 0)
asyncio.run(main())
