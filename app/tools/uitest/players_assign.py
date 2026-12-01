# UI test (CI): Switch-style player assignment (0.9.8), with the test engine's two controllers
# (an Xbox controller and a DualSense).
#   1. Controllers shows Player slots: one per player set plus one to add the next;
#   2. choosing a controller for a slot, the D-pad and A work; one controller plays one player
#      (picking another player's controller swaps the two);
#   3. Remove Player 1 moves the later players up;
#   4. during a game (paused on Home): the banner has Players; the game's request (1-2 players)
#      is shown, the slots stop at 2, and a change reaches the running game at once.
#   python3 players_assign.py <NEXUS binary> <portable data folder>
import asyncio, os, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "perf"))
import nexus_harness as H
from playwright.async_api import async_playwright

H.configure(sys.argv[1], sys.argv[2])
os.environ["NEXUS_FAKE_ASK_PLAYERS"] = "1-2"
fails = []
def check(ok, msg):
    print(("PASS " if ok else "FAIL ") + msg)
    if not ok: fails.append(msg)
A, DOWN, RIGHT = 0, 13, 15

async def press(pg, b, n=1):
    for _ in range(n):
        await pg.evaluate(f"window.__press({b}, 70)")
    await pg.wait_for_timeout(180)

async def slots(pg):
    return await pg.evaluate("[...document.querySelectorAll('.pl-slot')].map(s => s.querySelector('.pl-name').textContent.trim())")

async def pick(pg, slot, text):
    """Open a slot and choose the entry containing text (mouse)."""
    await pg.evaluate(f"document.querySelectorAll('.pl-slot')[{slot}].click()"); await pg.wait_for_timeout(400)
    items = await pg.evaluate("[...document.querySelectorAll('.list-pick button')].map(b => b.textContent)")
    ok = await pg.evaluate(f"(() => {{ const b = [...document.querySelectorAll('.list-pick button')].find(b => b.textContent.includes({text!r})); if (!b) return 0; b.click(); return 1; }})()")
    await pg.wait_for_timeout(900)
    return ok, items

async def main():
    p, _ = H.start()
    try:
        async with async_playwright() as pw:
            b = await pw.chromium.launch(executable_path="/usr/bin/google-chrome")
            pg = await b.new_page(viewport={"width": 1280, "height": 800})
            await pg.add_init_script(H.FAKE_PAD)
            await H.enter(pg)
            await pg.evaluate("window.__connectPad()"); await pg.wait_for_timeout(500)
            await pg.evaluate("(() => { Controllers.show(); return 1; })()"); await pg.wait_for_timeout(1200)
            check(await pg.evaluate("!!Nav.cur?.classList.contains('pl-slot')"), "Controllers opens on Player 1")
            s = await slots(pg)
            check(s == ["First connected controller"], f"no players set: one slot ({s})")
            # D-pad + A: focus the slot, A opens the choice, A picks the first controller
            await pg.evaluate("(() => { Nav.setFocus(document.querySelector('.pl-slot')); return 1; })()")
            await press(pg, A); await pg.wait_for_timeout(400)
            n = await pg.evaluate("[document.querySelector('.dialog h2')?.textContent, document.querySelectorAll('.list-pick button').length]")
            check(n == ["Player 1", 2], f"A on a slot lists the connected controllers ({n})")
            names = await pg.evaluate("[...document.querySelectorAll('.list-pick button')].map(b => b.textContent)")
            # the list's order follows when each controller was last seen: DOWN picks the second
            FIRST = "DualSense" if "DualSense" in names[1] else "Xbox"
            OTHER = "Xbox" if FIRST == "DualSense" else "DualSense"
            await press(pg, DOWN)
            await press(pg, A); await pg.wait_for_timeout(900)
            s = await slots(pg)
            check(len(s) == 2 and FIRST in s[0] and s[1] == "Add a player", f"controller chosen with the D-pad: {s}")
            ok, items = await pick(pg, 1, OTHER)
            s = await slots(pg)
            check(ok and OTHER in s[1] and len(s) == 3, f"Player 2 added: {s}")
            # one controller, one player: Player 1 takes the Xbox controller -> they swap
            ok, items = await pick(pg, 0, OTHER)
            check(any("move from Player 2" in i for i in items), f"another player's controller is marked ({items})")
            s = await slots(pg)
            check(ok and OTHER in s[0] and FIRST in s[1], f"the two players swap: {s}")
            # remove Player 1: Player 2 moves up
            ok, _ = await pick(pg, 0, "Remove Player 1")
            s = await slots(pg)
            check(ok and FIRST in s[0] and s[1] == "Add a player", f"Remove Player 1, later players move up: {s}")
            ok, _ = await pick(pg, 1, OTHER)
            # during a game
            key = await pg.evaluate("S.games.find(isPlayable).key")
            await pg.evaluate(f"launchGame('{key}', true)")
            await pg.wait_for_function("S.playing && S.playing.phase === 'playing'", timeout=30000)
            sess = H.api("/api/controllers/session")
            mapped = [m["name"] for m in (sess.get("players") or {}).get("mapped", [])]
            check(sess.get("live") and len(mapped) == 2 and FIRST in mapped[0], f"the game starts with both players in order ({mapped})")
            await pg.evaluate("goHome({button:true})")
            await pg.wait_for_function("S.screen === 'home' && S.playing && S.playing.suspended", timeout=15000)
            await pg.wait_for_timeout(1500)
            has = await pg.evaluate("[...document.querySelectorAll('#banner button, .banner button')].some(b => b.textContent === 'Players')")
            check(has, "the paused-game banner has Players")
            await pg.evaluate("[...document.querySelectorAll('#banner button, .banner button')].find(b => b.textContent === 'Players').click()")
            await pg.wait_for_timeout(1300)
            note = await pg.evaluate("document.querySelector('#ctl-body').innerText")
            check("asked for 1–2 players" in note and "reach the game at once" in note, "the game's request and live changes are shown")
            ok, _ = await pick(pg, 0, "Remove Player 1")
            sess = H.api("/api/controllers/session")
            mapped = [m["name"] for m in (sess.get("players") or {}).get("mapped", [])]
            check(len(mapped) == 1 and OTHER in mapped[0], f"the change reaches the running game ({mapped})")
            # slots never pass what the game asked for: with two players there is no third slot
            ok, _ = await pick(pg, 1, FIRST)
            s = await slots(pg)
            check(ok and len(s) == 2 and "Add a player" not in s, f"no more slots than the game asked for ({s})")
            H.api("/api/emulator/stop", {})
            await b.close()
    finally:
        p.terminate()
    print("ALL PASSED" if not fails else f"{len(fails)} FAILED")
    sys.exit(1 if fails else 0)
asyncio.run(main())
