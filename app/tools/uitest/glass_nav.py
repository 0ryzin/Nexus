# UI test (CI): the glass bottom bar (0.9.8): off by default; on, the bar is translucent and
# blurred but never fully clear; the transparency (also 0%) is kept per user across a restart.
#   python3 glass_nav.py <NEXUS binary> <portable data folder>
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
    try:
        async with async_playwright() as pw:
            b = await pw.chromium.launch(executable_path="/usr/bin/google-chrome")
            pg = await b.new_page(viewport={"width": 1280, "height": 800})
            await H.enter(pg)
            check(not await pg.evaluate("document.body.classList.contains('glass-nav')"), "off by default")
            await pg.evaluate("(async () => { await themePatch({ glassNav: true, glassLevel: 100 }); S.profile.theme.glassNav = true; S.profile.theme.glassLevel = 100; applyTheme(); return 1; })()")
            await pg.wait_for_timeout(300)
            st = await pg.evaluate("(() => { const s = getComputedStyle(document.querySelector('#hints')); return [document.body.classList.contains('glass-nav'), s.backdropFilter, s.backgroundColor]; })()")
            check(st[0] and "blur" in st[1], f"on: blurred ({st[1]})")
            alpha = st[2].split(",")[-1].strip(" )") if st[2].startswith("rgba") or "/" in st[2] else "1"
            try: a = float(alpha.split("/")[-1])
            except ValueError: a = 1.0
            check(0.05 <= a < 0.6, f"translucent but never clear at the most see-through ({st[2]})")
            await pg.evaluate("(async () => { await themePatch({ glassLevel: 0 }); return 1; })()")
            await pg.reload(); await H.enter(pg)
            th = await pg.evaluate("S.profile.theme")
            check(th.get("glassNav") is True and th.get("glassLevel") == 0, f"kept after a restart, 0% included ({th.get('glassNav')}, {th.get('glassLevel')})")
            check(await pg.evaluate("document.body.classList.contains('glass-nav')"), "applied again at start")
            await pg.screenshot(path="/tmp/glass.png")
            await b.close()
    finally:
        p.terminate()
    print("ALL PASSED" if not fails else f"{len(fails)} FAILED")
    sys.exit(1 if fails else 0)
asyncio.run(main())
