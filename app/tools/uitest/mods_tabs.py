# UI test (CI): a game's Mods sheet has Installed / Browse GameBanana / Import tabs, reachable with
# the controller; Browse opens the full-screen GameBanana browser (answers stubbed: no network in
# CI): cards with pictures, a mod's page with its screenshots, requirements and every file, only
# installable files offered; Back returns to the grid and then to the Mods sheet.
#   python3 mods_tabs.py <NEXUS binary> <portable data folder>
import asyncio, json, os, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "perf"))
import nexus_harness as H
from playwright.async_api import async_playwright

H.configure(sys.argv[1], sys.argv[2])
fails = []
def check(ok, msg):
    print(("PASS " if ok else "FAIL ") + msg, flush=True)
    if not ok: fails.append(msg)

A, B, RIGHT, DOWN = 0, 1, 15, 13
IMG = "https://images.gamebanana.com/img/ss/mods/x.jpg"
MODS = [{"id": 100 + i, "name": f"Mod {i}", "author": "modder", "likes": i, "thumb": IMG} for i in range(15)]
MODS[0]["name"] = "Stamina Bar"
PAGE = {"id": 100, "name": "Stamina Bar", "author": "modder", "version": "1.2", "category": "UI", "summary": "Adds a stamina bar",
        "description": "Shows your stamina.", "images": [{"thumb": IMG, "full": IMG}, {"thumb": IMG, "full": IMG}],
        "requirements": [["Base UI Pack", "https://gamebanana.com/mods/1"]],
        "files": [{"id": 1, "name": "stamina.zip", "size": 1000, "zip": True}, {"id": 2, "name": "stamina-alt.7z", "size": 900, "zip": True},
                  {"id": 3, "name": "setup.exe", "size": 10, "zip": False}]}

async def main():
    p, _ = H.start()
    errs = []
    async with async_playwright() as pw:
        b = await pw.chromium.launch(executable_path="/usr/bin/google-chrome")
        pg = await b.new_page(viewport={"width": 1280, "height": 800})
        pg.on("pageerror", lambda e: errs.append(str(e)))
        # 0.9.12: pictures come through NEXUS (/api/gamebanana/img, gamebanana_img.go; tested in Go);
        # here the relay answers with a stand-in picture, and a direct load from GameBanana would fail
        await pg.route("**/api/gamebanana/img?*", lambda r: r.fulfill(status=200, content_type="image/svg+xml", body='<svg xmlns="http://www.w3.org/2000/svg" width="16" height="9"/>'))
        await pg.route("https://images.gamebanana.com/**", lambda r: r.abort())
        await pg.route("**/api/games/*/gamebanana?*", lambda r: r.fulfill(status=200, content_type="application/json", body=json.dumps(
            {"gameId": 7, "gameName": "Alpha Quest", "complete": True, "mods": MODS})))
        await pg.route("**/api/gamebanana/mod/100*", lambda r: r.fulfill(status=200, content_type="application/json", body=json.dumps(PAGE)))
        await pg.add_init_script(H.FAKE_PAD)
        await H.enter(pg)
        await pg.evaluate("window.__connectPad()")
        key = await pg.evaluate("S.games[0].key")
        await pg.evaluate(f"ModsUI.open({json.dumps(key)})"); await pg.wait_for_timeout(800)
        tabs = await pg.evaluate("[...document.querySelectorAll('.mods-tabs button')].map(b => b.textContent)")
        check(tabs == ["Installed", "Browse GameBanana", "Import"], f"tabs {tabs}")
        await pg.evaluate("(() => { Nav.setFocus(document.querySelector('.mods-tabs button')); return 1; })()")
        await pg.evaluate(f"window.__press({RIGHT}, 70)"); await pg.wait_for_timeout(200)
        await pg.evaluate(f"window.__press({A}, 70)"); await pg.wait_for_timeout(1200)
        cards = await pg.evaluate("document.querySelectorAll('.gbx .gbx-card').length")
        full = await pg.evaluate("(() => { const r = document.querySelector('.gbx').getBoundingClientRect(); return r.width >= innerWidth - 2 && r.height >= innerHeight - 2; })()")
        check(cards == 15 and full, f"full-screen browser with {cards} cards")
        imgs = await pg.evaluate("[...document.querySelectorAll('.gbx-card img')].filter(i => i.complete && i.naturalWidth > 0).length")
        check(imgs > 0, f"thumbnails shown ({imgs})")
        overlap = await pg.evaluate("""(() => { const c = [...document.querySelectorAll('.gbx-card')].slice(0, 6).map(e => e.getBoundingClientRect());
          for (let i = 0; i < c.length; i++) for (let j = i + 1; j < c.length; j++) { const a = c[i], b = c[j];
            if (a.left < b.right - 1 && b.left < a.right - 1 && a.top < b.bottom - 1 && b.top < a.bottom - 1) return true; } return false; })()""")
        check(not overlap, "cards do not overlap")
        focused = await pg.evaluate("Nav.cur && Nav.cur.classList.contains('gbx-card')")
        await pg.evaluate(f"window.__press({RIGHT}, 70)"); await pg.wait_for_timeout(200)
        moved = await pg.evaluate("Nav.cur && Nav.cur.classList.contains('gbx-card') && Nav.cur._modId")
        check(focused and moved == 101, f"controller moves between cards ({moved})")
        await pg.evaluate("(() => { Nav.setFocus(document.querySelector('.gbx-card')); return 1; })()")
        await pg.evaluate(f"window.__press({A}, 70)"); await pg.wait_for_timeout(1000)
        rows = await pg.evaluate("[...document.querySelectorAll('.gbx-files .row')].map(r => ({t: r.querySelector('.rl b, .rl span, .rl')?.textContent || r.textContent, d: r.disabled || r.classList.contains('disabled')}))")
        texts = " | ".join(r["t"] for r in rows)
        check(len(rows) == 3 and "Install stamina.zip" in texts and "Install stamina-alt.7z" in texts, f"every file listed, ZIP and 7z installable ({texts})")
        shots = await pg.evaluate("document.querySelectorAll('.gbx-shot').length")
        reqs = await pg.evaluate("document.querySelector('.gbx-reqs')?.textContent || ''")
        check(shots == 2 and "Base UI Pack" in reqs, f"screenshots ({shots}) and requirements shown")
        await pg.evaluate(f"window.__press({B}, 70)"); await pg.wait_for_timeout(700)
        back = await pg.evaluate("Nav.cur && Nav.cur._modId")
        check(back == 100 and await pg.evaluate("document.querySelectorAll('.gbx-card').length") == 15, f"Back returns to the grid on the same mod ({back})")
        await pg.evaluate(f"window.__press({B}, 70)"); await pg.wait_for_timeout(700)
        check(not await pg.evaluate("!!document.querySelector('.gbx')") and await pg.evaluate("!!document.querySelector('.mods-tabs')"), "Back again returns to the Mods sheet")
        check(not errs, f"no page errors ({errs[:2]})")
        await b.close()
    p.terminate()
    print("ALL PASSED" if not fails else f"{len(fails)} FAILED")
    sys.exit(1 if fails else 0)

asyncio.run(main())
