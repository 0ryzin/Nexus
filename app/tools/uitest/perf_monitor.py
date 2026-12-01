# UI test (CI): the performance monitor's settings and preview (0.9.8).
#   1. Position: top, bottom or a floating box; Detail: compact, standard, detailed;
#   2. the floating box is dragged with the mouse in the preview and its place is saved as
#      fractions of the picture (bottom left = 0, 1), and it is shown there again;
#   3. double-click minimises it to the frame rate and back;
#   4. detailed adds average and 1% low frame rate (N/A without a game: never invented).
#   python3 perf_monitor.py <NEXUS binary> <portable data folder>
import asyncio, os, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "perf"))
import nexus_harness as H
from playwright.async_api import async_playwright

H.configure(sys.argv[1], sys.argv[2])
fails = []
def check(ok, msg):
    print(("PASS " if ok else "FAIL ") + msg)
    if not ok: fails.append(msg)

def pm():
    return H.api("/api/settings")["perfMonitor"] if "perfMonitor" in H.api("/api/settings") else H.api("/api/state")["settings"]["perfMonitor"]

async def open_page(pg, patch=None):
    if patch is not None:
        await pg.evaluate(f"(async () => {{ await saveSettings({{ perfMonitor: {patch} }}); return 1; }})()")
    await pg.evaluate("(() => { showSettings('perf'); return 1; })()")
    await pg.wait_for_timeout(1800)

async def main():
    p, _ = H.start()
    try:
        async with async_playwright() as pw:
            b = await pw.chromium.launch(executable_path="/usr/bin/google-chrome")
            pg = await b.new_page(viewport={"width": 1280, "height": 800})
            pg.on("pageerror", lambda e: print("PAGEERR", str(e)[:300]))
            await H.enter(pg)
            await open_page(pg)
            rows = await pg.evaluate("document.querySelector('#settings, .settings, body').innerText")
            check("Docked at the top" in rows and "Detail" in rows, "Position and Detail are offered")
            await open_page(pg, "{ position: 'float', density: 'standard', minimised: false, floatX: 0.98, floatY: 0.03, metrics: ['fps','cpu'] }")
            box = await pg.evaluate("(() => { const s = document.querySelector('.perf-stage').getBoundingClientRect(), p = document.querySelector('.perf-preview').getBoundingClientRect(); return [s.left, s.top, s.width, s.height, p.left, p.top, p.width, p.height]; })()")
            sl, st, sw, sh, px, py, pw_, ph = box
            check(px + pw_ > sl + sw - 0.05 * sw and py < st + 0.2 * sh, f"floating box starts at the top right ({box})")
            # drag to the bottom left
            await pg.mouse.move(px + pw_ / 2, py + ph / 2)
            await pg.mouse.down()
            for k in range(1, 11):
                await pg.mouse.move(px + pw_ / 2 - k * sw / 10, py + ph / 2 + k * sh / 10)
                await pg.wait_for_timeout(20)
            await pg.mouse.up()
            await pg.wait_for_timeout(600)
            s = await pg.evaluate("(async () => (await api('/api/state')).settings.perfMonitor)()")
            check(s["floatX"] < 0.05 and s["floatY"] > 0.95, f"dropped at the bottom left: saved {s['floatX']}, {s['floatY']}")
            await open_page(pg)
            box2 = await pg.evaluate("(() => { const s = document.querySelector('.perf-stage').getBoundingClientRect(), p = document.querySelector('.perf-preview').getBoundingClientRect(); return [p.left - s.left, s.bottom - p.bottom]; })()")
            check(box2[0] < 6 and box2[1] < 6, f"shown at its saved place again ({box2})")
            # double-click: frame rate only, and back
            await pg.dblclick(".perf-preview"); await pg.wait_for_timeout(1500)
            s = await pg.evaluate("(async () => (await api('/api/state')).settings.perfMonitor)()")
            labels = []
            for _ in range(30):
                labels = await pg.evaluate("[...document.querySelectorAll('.perf-preview .hud-seg i')].map(i => i.textContent)")
                if labels: break
                await pg.wait_for_timeout(100)
            if not labels: print("DEBUG", await pg.evaluate("[document.querySelector('.perf-preview')?.outerHTML?.slice(0,300), S.screen]"))
            check(s.get("minimised") is True and labels == ["FPS", "FRAME"], f"double-click minimises to the frame rate ({labels})")
            await pg.dblclick(".perf-preview"); await pg.wait_for_timeout(1500)
            s = await pg.evaluate("(async () => (await api('/api/state')).settings.perfMonitor)()")
            check(not s.get("minimised"), "double-click again restores it")
            # detailed
            await open_page(pg, "{ position: 'top', density: 'detailed', minimised: false, metrics: ['fps','cpu'] }")
            segs = await pg.evaluate("[...document.querySelectorAll('.perf-preview .hud-seg')].map(x => [x.querySelector('i')?.textContent, x.querySelector('b')?.textContent])")
            labels = [x[0] for x in segs]
            check(labels[:4] == ["FPS", "CPU", "AVG", "1% LOW"], f"detailed adds average and 1% low ({labels})")
            check(dict(segs).get("1% LOW") == "N/A", "1% low without a game is N/A, not invented")
            await b.close()
    finally:
        p.terminate()
    print("ALL PASSED" if not fails else f"{len(fails)} FAILED")
    sys.exit(1 if fails else 0)
asyncio.run(main())
