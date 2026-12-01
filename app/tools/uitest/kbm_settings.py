# UI test (CI): Settings › Keyboard & mouse (0.9.8, kbm.go): the defaults are shown (W A S D,
# mouse camera); a key pressed in the capture dialog is saved; a key used twice is shown as a
# conflict; a named profile can be made and chosen for one game in its Game Settings; Restore
# default controls puts the defaults back; the per-game choice reaches the game profile.
#   python3 kbm_settings.py <NEXUS binary> <portable data folder>
import asyncio, os, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "perf"))
import nexus_harness as H
from playwright.async_api import async_playwright

H.configure(sys.argv[1], sys.argv[2])
fails = []
def check(ok, msg):
    print(("PASS " if ok else "FAIL ") + msg)
    if not ok: fails.append(msg)

ROW = "(label) => [...document.querySelectorAll('#set-panel .row')].find(r => r.querySelector('.rl > span')?.textContent === label)"

async def row_value(pg, label):
    return await pg.evaluate(f"(() => {{ const r = ({ROW})({label!r}); return r ? r.textContent : null; }})()")

async def main():
    p, _ = H.start()
    try:
        async with async_playwright() as pw:
            b = await pw.chromium.launch(executable_path="/usr/bin/google-chrome")
            pg = await b.new_page(viewport={"width": 1280, "height": 900})
            errs = []
            pg.on("pageerror", lambda e: errs.append(str(e)))
            await H.enter(pg)
            await pg.evaluate("showSettings('kbm')"); await pg.wait_for_timeout(900)
            check(await pg.evaluate("!!document.querySelector('#set-panel h2') && document.querySelector('#set-panel h2').textContent === 'Keyboard & mouse'"), "the Keyboard & mouse page opens")
            mv = await row_value(pg, "Move forward")
            check(mv is not None and mv.endswith("W"), f"Move forward defaults to W ({mv})")
            check(await row_value(pg, "Camera up") is None, "camera keys hidden while the mouse camera is on")
            check(await row_value(pg, "Mouse look") is not None, "mouse look options shown")

            # capture: press G for the B button
            label = await pg.evaluate("(async () => (await api('/api/kbm')).actions.find(a => a.id === 'button_b').label)()")
            await pg.evaluate(f"({ROW})({label!r}).click()"); await pg.wait_for_timeout(400)
            check(await pg.evaluate("!!document.querySelector('.kbm-capture')"), "the capture dialog opens")
            await pg.keyboard.press("g"); await pg.wait_for_timeout(700)
            got = await pg.evaluate("(async () => (await api('/api/kbm')).global.bindings.button_b)()")
            check(got and got.lower() == "key:g", f"the pressed key is saved ({got})")
            v = await row_value(pg, label)
            check(v is not None and v.endswith("G"), f"shown on the row ({v})")

            # a key used twice is a conflict
            la = await pg.evaluate("(async () => (await api('/api/kbm')).actions.find(a => a.id === 'button_a').label)()")
            await pg.evaluate(f"({ROW})({la!r}).click()"); await pg.wait_for_timeout(400)
            await pg.keyboard.press("g"); await pg.wait_for_timeout(700)
            warn = await pg.evaluate("[...document.querySelectorAll('#set-panel .note.warn')].map(n => n.textContent).join(' ')")
            check("Used twice" in warn and "G" in warn, f"the conflict is shown ({warn[:80]})")
            check(await pg.evaluate(f"({ROW})({la!r}).classList.contains('warn')"), "the clashing row is marked")

            # Esc in the dialog: the binding is unchanged... Esc is captured as a key, so use Cancel
            await pg.evaluate(f"({ROW})({la!r}).click()"); await pg.wait_for_timeout(400)
            await pg.evaluate("[...document.querySelectorAll('.kbm-capture button')].find(b => b.textContent === 'Cancel').click()"); await pg.wait_for_timeout(400)
            got = await pg.evaluate("(async () => (await api('/api/kbm')).global.bindings.button_a)()")
            check(got and got.lower() == "key:g", f"Cancel keeps the binding ({got})")

            # mouse button capture
            await pg.evaluate(f"({ROW})({la!r}).click()"); await pg.wait_for_timeout(400)
            box = await pg.evaluate("(() => { const r = document.querySelector('.kbm-pad').getBoundingClientRect(); return [r.x + r.width / 2, r.y + r.height / 2]; })()")
            await pg.mouse.click(box[0], box[1], button="middle"); await pg.wait_for_timeout(700)
            got = await pg.evaluate("(async () => (await api('/api/kbm')).global.bindings.button_a)()")
            check(got == "mouse:middle", f"a mouse button can be bound ({got})")

            # a named profile, chosen for one game
            await pg.evaluate("(async () => { await api('/api/kbm', { body: { name: 'Shooter', profile: (await api('/api/kbm')).global } }); return 1; })()")
            key = await pg.evaluate("S.games[0]?.key")
            check(bool(key), f"the fixture has a game ({key})")
            if key:
                await pg.evaluate(f"(async () => {{ await api('/api/games/{key}/kbm', {{ body: {{ profile: 'Shooter' }} }}); return 1; }})()")
                view = await pg.evaluate(f"(async () => await api('/api/games/{key}/settings'))()")
                check(view.get("kbmProfile") == "Shooter", f"the game uses the profile ({view.get('kbmProfile')})")
                bad = await pg.evaluate(f"(async () => {{ try {{ await api('/api/games/{key}/kbm', {{ body: {{ profile: 'Nope' }} }}); return 'saved'; }} catch (e) {{ return e.message; }} }})()")
                check(bad != "saved", f"an unknown profile is refused ({bad})")
                await pg.evaluate("(async () => { await api('/api/kbm/delete', { body: { name: 'Shooter' } }); return 1; })()")
                view = await pg.evaluate(f"(async () => await api('/api/games/{key}/settings'))()")
                check(not view.get("kbmProfile"), f"deleting the profile sends the game back to the global profile ({view.get('kbmProfile')})")

            # restore defaults
            await pg.evaluate("showSettings('kbm')"); await pg.wait_for_timeout(800)
            await pg.evaluate(f"({ROW})('Restore default controls').click()"); await pg.wait_for_timeout(400)
            await pg.evaluate("[...document.querySelectorAll('.dialog button')].find(b => b.textContent === 'Restore').click()"); await pg.wait_for_timeout(800)
            g = await pg.evaluate("(async () => (await api('/api/kbm')).global.bindings)()")
            check(g["button_a"] == "key:E" and g["button_b"] == "key:Space", f"defaults restored ({g['button_a']}, {g['button_b']})")
            check(not await pg.evaluate("[...document.querySelectorAll('#set-panel .note.warn')].length"), "no conflicts after restoring")

            # mouse camera off shows the camera keys
            await pg.evaluate(f"({ROW})('Mouse camera').click()"); await pg.wait_for_timeout(800)
            check(await row_value(pg, "Camera up") is not None, "camera keys shown with the mouse camera off")
            await pg.screenshot(path="/tmp/kbm.png", full_page=True)
            check(not errs, f"no page errors ({errs[:2]})")
            await b.close()
    finally:
        p.terminate()
    print("ALL PASSED" if not fails else f"{len(fails)} FAILED")
    sys.exit(1 if fails else 0)
asyncio.run(main())
