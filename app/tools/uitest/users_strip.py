# UI test (CI): Settings > Users shows the users as icons with a round + beside them (0.9.8).
#   1. the strip lists every user and a + while there are fewer than eight;
#   2. the D-pad reaches the +, and A on it starts "add a user";
#   3. with eight users there is no +, and the note says eight is the most;
#   4. the profile page has no Play sessions card, and its table is Game / Play time / Last played.
#   python3 users_strip.py <NEXUS binary> <portable data folder>
import asyncio, os, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "perf"))
import nexus_harness as H
from playwright.async_api import async_playwright

H.configure(sys.argv[1], sys.argv[2])
fails = []
def check(ok, msg):
    print(("PASS " if ok else "FAIL ") + msg)
    if not ok: fails.append(msg)
A, B, RIGHT = 0, 1, 15

async def press(pg, b, n=1):
    for _ in range(n):
        await pg.evaluate(f"window.__press({b}, 70)")
    await pg.wait_for_timeout(180)

async def open_users(pg):
    await pg.evaluate("(() => { showSettings('users'); return 1; })()"); await pg.wait_for_timeout(700)

async def main():
    p, _ = H.start()
    try:
        async with async_playwright() as pw:
            b = await pw.chromium.launch(executable_path="/usr/bin/google-chrome")
            pg = await b.new_page(viewport={"width": 1280, "height": 800})
            await pg.add_init_script(H.FAKE_PAD)
            await H.enter(pg)
            await pg.evaluate("window.__connectPad()"); await pg.wait_for_timeout(500)
            await open_users(pg)
            n = await pg.evaluate("S.profiles.length")
            items = await pg.evaluate("document.querySelectorAll('.users-strip .us-item:not(.us-add)').length")
            check(items == n, f"strip lists every user ({items} of {n})")
            check(await pg.evaluate("!!document.querySelector('.users-strip .us-add')"), "a round + is shown with fewer than eight users")
            check(await pg.evaluate("document.querySelector('.users-strip .us-add').getBoundingClientRect().width > 20"), "the + is visible")
            await pg.evaluate("(() => { Nav.setFocus(document.querySelector('.users-strip .us-item')); return 1; })()")
            for _ in range(10):
                if await pg.evaluate("!!Nav.cur?.classList.contains('us-add')"): break
                await press(pg, RIGHT)
            check(await pg.evaluate("!!Nav.cur?.classList.contains('us-add')"), "D-pad reaches the +")
            await press(pg, A); await pg.wait_for_timeout(500)
            check(await pg.evaluate("Nav.top()?.name === 'setup'"), "A on + starts adding a user")
            await pg.evaluate("(() => { Nav.top()?.close?.(); return 1; })()"); await pg.wait_for_timeout(400)
            # fill up to eight users through the API
            while len(H.api("/api/profiles")) < 8:
                H.api("/api/profiles", {"name": f"U{len(H.api('/api/profiles'))}"})
            await pg.evaluate("(async () => { S.profiles = await (await fetch('/api/profiles')).json(); return 1; })()"); await pg.wait_for_timeout(300)
            await open_users(pg)
            check(await pg.evaluate("!document.querySelector('.users-strip .us-add')"), "no + with eight users")
            note = await pg.evaluate("[...document.querySelectorAll('.note')].map(n => n.textContent).join(' ')")
            check("the most it supports" in note, "the note explains eight is the most")
            # profile page: give the user some play time first
            pid = await pg.evaluate("S.profile.id"); key = await pg.evaluate("S.games[0].key")
            H.api(f"/api/profiles/{pid}/playtime", {"key": key, "hours": 1, "minutes": 5})
            await pg.evaluate("(() => { profilePage(S.profile.id); return 1; })()"); await pg.wait_for_timeout(800)
            txt = await pg.evaluate("document.body.innerText")
            check("1 h" in txt or "1h" in txt or "65" in txt, "the play time shows on the profile page")
            check("Play sessions" not in txt, "no Play sessions on the profile page")
            heads = await pg.evaluate("[...document.querySelectorAll('.pp-table3 .th span')].map(e => e.textContent.trim())")
            check(heads == ["Game", "Play time", "Last played"], f"per-game table columns {heads}")
            await b.close()
    finally:
        p.terminate()
    print("ALL PASSED" if not fails else f"{len(fails)} FAILED")
    sys.exit(1 if fails else 0)
asyncio.run(main())
