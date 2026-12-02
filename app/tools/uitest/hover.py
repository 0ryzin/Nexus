# UI test (CI): mouse hover behaves like keyboard navigation: it plays the move sound once per
# element entered, runs the bump animation, does not repeat while the pointer stays on the element,
# returns to normal when the pointer leaves, and keyboard navigation still plays its sound.
#   python3 hover.py <NEXUS binary> <portable data folder>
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
        await pg.evaluate("window.__snd = []; const o = Sound.play.bind(Sound); Sound.play = (n, v) => { window.__snd.push(n); return o(n, v); }")
        # two dock items, found by position
        boxes = await pg.evaluate("""[...document.querySelectorAll('#home [data-nav]')].filter(e => e.offsetParent).slice(0, 6)
            .map(e => { const r = e.getBoundingClientRect(); return [Math.round(r.x + r.width / 2), Math.round(r.y + r.height / 2)]; })""")
        check(len(boxes) >= 2, f"found {len(boxes)} items on Home")
        (x1, y1), (x2, y2) = boxes[0], boxes[1]
        await pg.mouse.move(x1 - 3, y1 - 3); await pg.mouse.move(x1, y1); await pg.wait_for_timeout(120)
        n1 = await pg.evaluate("window.__snd.filter(n => n === 'move').length")
        check(n1 == 1, f"entering an item plays the move sound once ({n1})")
        anim = await pg.evaluate("(() => { const e = Nav.cur; return e ? getComputedStyle(e).animationName : '' })()")
        check("navbump" in anim, f"the hover bump animation runs on the item ({anim})")
        for dx in (1, 2, 3, 2, 1):  # stays on the same element
            await pg.mouse.move(x1 + dx, y1)
        await pg.wait_for_timeout(120)
        n2 = await pg.evaluate("window.__snd.filter(n => n === 'move').length")
        check(n2 == 1, f"moving inside the same item does not repeat it ({n2})")
        await pg.mouse.move(x2, y2); await pg.wait_for_timeout(120)
        n3 = await pg.evaluate("window.__snd.filter(n => n === 'move').length")
        check(n3 == 2, f"a second item plays it again ({n3})")
        await pg.mouse.move(640, 790); await pg.wait_for_timeout(450)
        left = await pg.evaluate("document.querySelectorAll('#home [data-nav].focus, #home [data-nav].bump').length")
        check(left == 0, f"leaving returns the items to normal ({left} still marked)")
        before = await pg.evaluate("window.__snd.filter(n => n === 'move').length")
        await pg.keyboard.press("ArrowRight"); await pg.wait_for_timeout(150)
        after = await pg.evaluate("window.__snd.filter(n => n === 'move').length")
        check(after > before, "keyboard navigation still plays the move sound")
        check(not errs, f"no page errors {errs}")
        await b.close()
    p.terminate()
    print("FAILED" if fails else "ALL PASSED")
    sys.exit(1 if fails else 0)

asyncio.run(main())
