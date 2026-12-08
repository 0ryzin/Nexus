# UI test (CI): NEXUS has no Mii Maker of its own any more (0.9.13). The user's Miis page is only
# the way into the Switch's own Mii Maker (from the firmware) plus import, default and delete.
#   python3 mii_removed.py <NEXUS binary> <portable data folder>
import asyncio, os, sys, urllib.request, urllib.error
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "perf"))
import nexus_harness as H
from playwright.async_api import async_playwright

H.configure(sys.argv[1], sys.argv[2])
fails = []
def check(ok, msg):
    print(("PASS " if ok else "FAIL ") + msg)
    if not ok: fails.append(msg)

def code(method, path, body=b""):
    rq = urllib.request.Request(f"http://localhost:{H.PORT}{path}", data=None if method == "GET" else body, method=method,
                                headers={"Content-Type": "application/json", "X-Nexus": "1"})
    try: return urllib.request.urlopen(rq, timeout=5).status
    except urllib.error.HTTPError as e: return e.code

async def main():
    p, _ = H.start()
    uid = H.api("/api/profiles")[0]["id"]
    errs = []
    check(code("GET", "/mii3d.js") == 404, "the 3D Mii script is not served")
    check(code("POST", f"/api/profiles/{uid}/miis", b'{"name":"x"}') in (404, 405), "there is no route to create or edit a Mii in NEXUS")
    d = H.api(f"/api/profiles/{uid}/miis")
    check("base" not in d and "limits" not in d and "nameMax" not in d, f"the Miis API no longer carries the editor's data {sorted(d)}")
    async with async_playwright() as pw:
        b = await pw.chromium.launch(executable_path="/usr/bin/google-chrome")
        ctx = await b.new_context(viewport={"width": 1280, "height": 760})
        pg = await ctx.new_page()
        pg.on("pageerror", lambda e: errs.append(str(e)))
        await H.enter(pg)
        gone = await pg.evaluate("({ ed: typeof MiiUI.editor, view: typeof MiiUI.viewer, face: typeof MiiUI.face, m3: typeof Mii3D, scripts: [...document.scripts].map(s => s.src).filter(s => /mii/i.test(s)) })")
        check(gone["ed"] == "undefined" and gone["view"] == "undefined" and gone["face"] == "undefined" and gone["m3"] == "undefined", f"no editor, viewer, face drawing or 3D module {gone}")
        check(len(gone["scripts"]) == 1 and gone["scripts"][0].endswith("/mii.js"), f"only the small Miis page script is loaded {gone['scripts']}")
        await pg.evaluate(f"MiiUI.page('{uid}')"); await pg.wait_for_timeout(900)
        btns = await pg.evaluate("[...document.querySelectorAll('.sd-actions .btn')].map(b => b.textContent.trim())")
        check("Open the Mii Maker" in btns and "Import Mii database…" in btns, f"the Miis page opens the firmware Mii Maker and imports {btns}")
        check(not any("New Mii" in x or "editor" in x.lower() for x in btns), "no 'New Mii' or basic editor button")
        text = await pg.evaluate("document.body.textContent")
        check("basic editor" not in text and "NEXUS editor" not in text and "in 3D" not in text, "no mention of a NEXUS editor or 3D figure")
        check(await pg.evaluate("!document.querySelector('canvas.mii-3d')"), "no 3D Mii canvas")
        await ctx.close(); await b.close()
    check(code("POST", f"/api/profiles/{uid}/miis/maker") != 404, "the firmware Mii Maker route is still there")  # last: it starts the stand-in applet
    p.terminate()
    check(not errs, f"no script errors {errs}")
    sys.exit(1 if fails else 0)

asyncio.run(main())
