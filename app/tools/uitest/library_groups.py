# UI test (CI): library groups (0.9.8). A group made in All Software, a game added to it
# (Options › Organise), the group chip lists only its games, rename, and deleting the group leaves
# every game in the library. Groups are the user's folders (the same as on Home).
#   python3 library_groups.py <NEXUS binary> <portable data folder>
import asyncio, os, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "perf"))
import nexus_harness as H
from playwright.async_api import async_playwright

H.configure(sys.argv[1], sys.argv[2])
fails = []
def check(ok, msg):
    print(("PASS " if ok else "FAIL ") + msg)
    if not ok: fails.append(msg)

async def answer_input(pg, text):
    await pg.wait_for_selector(".dialog input", timeout=5000)
    await pg.fill(".dialog input", text)
    await pg.evaluate("(() => { [...document.querySelectorAll('.dialog button')].find(b => /Create|Save/.test(b.textContent)).click(); return 1; })()")
    await pg.wait_for_timeout(600)

async def pick(pg, text):
    await pg.wait_for_selector(".list-pick button", timeout=5000)
    ok = await pg.evaluate(f"(() => {{ const b = [...document.querySelectorAll('.list-pick button')].find(b => b.textContent.includes({text!r})); if (!b) return 0; b.click(); return 1; }})()")
    await pg.wait_for_timeout(700)
    return ok

async def visible(pg):
    return await pg.evaluate("[...document.querySelectorAll('#lib-grid .lib-item')].map(i => i._game.key)")

async def main():
    p, _ = H.start()
    try:
        async with async_playwright() as pw:
            b = await pw.chromium.launch(executable_path="/usr/bin/google-chrome")
            pg = await b.new_page(viewport={"width": 1280, "height": 800})
            await H.enter(pg)
            await pg.evaluate("(() => { showLibrary(); return 1; })()"); await pg.wait_for_timeout(800)
            every = await visible(pg)
            check(len(every) >= 2, f"the library lists the games ({len(every)})")
            chips = await pg.evaluate("[...document.querySelectorAll('#lib-groups .chip')].map(c => c.textContent.trim())")
            check(chips[0] == "All" and "New group" in chips[-1], f"group bar: All … New group ({chips})")
            await pg.evaluate("(() => { [...document.querySelectorAll('#lib-groups .chip')].pop().click(); return 1; })()")
            await answer_input(pg, "Racing")
            check(await visible(pg) == [], "a new, empty group is shown")
            # add the first game through its Options › Organise
            await pg.evaluate("(() => { S.libGroup = ''; renderLibrary(); return 1; })()")
            key = every[0]
            await pg.evaluate(f"(() => {{ homeOrganise('{key}'); return 1; }})()")
            check(await pick(pg, "Add to a group"), "Organise offers Add to a group")
            check(await pick(pg, "Racing"), "the group can be chosen")
            await pg.evaluate("(() => { [...document.querySelectorAll('#lib-groups .chip')].find(c => c.textContent.includes('Racing')).click(); return 1; })()")
            await pg.wait_for_timeout(400)
            check(await visible(pg) == [key], "the group lists only its game")
            # rename
            gid = await pg.evaluate("S.libGroup")
            await pg.evaluate(f"(() => {{ libGroupMenu('{gid}'); return 1; }})()")
            await pick(pg, "Rename")
            await answer_input(pg, "Racers")
            chips = await pg.evaluate("[...document.querySelectorAll('#lib-groups .chip')].map(c => c.textContent.trim())")
            check(any(c.startswith("Racers") for c in chips), f"renamed ({chips})")
            # delete: every game stays
            await pg.evaluate(f"(() => {{ libGroupMenu('{gid}'); return 1; }})()")
            await pick(pg, "Delete group")
            await pg.evaluate("(() => { [...document.querySelectorAll('.dialog button')].find(b => b.textContent === 'Delete').click(); return 1; })()")
            await pg.wait_for_timeout(800)
            check(sorted(await visible(pg)) == sorted(every), "after deleting the group every game is still in the library")
            check(len(H.api("/api/games") if isinstance(H.api("/api/games"), list) else H.api("/api/games").get("games", [])) >= len(every), "no game was removed")
            await b.close()
    finally:
        p.terminate()
    print("ALL PASSED" if not fails else f"{len(fails)} FAILED")
    sys.exit(1 if fails else 0)
asyncio.run(main())
