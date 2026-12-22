# UI test (docs/DEVELOPMENT_NOTES.md): the console's own screens over a game. The stand-in engine
# (NEXUS_FAKE_DIALOG) opens the Switch's keyboard, then in another session an error message; the
# test answers in Chrome with the physical keyboard and with a scripted controller.
#   python3 game_dialog.py <NEXUS binary> <portable data folder> [screenshot folder]
import asyncio, os, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "perf"))
os.environ["NEXUS_FAKE_PLAY"] = "60s"
import nexus_harness as H
from playwright.async_api import async_playwright

H.configure(sys.argv[1], sys.argv[2])
SHOTS = sys.argv[3] if len(sys.argv) > 3 else None
A, B, START, DOWN = 0, 1, 9, 13
fails = []
def check(ok, msg):
    print(("PASS " if ok else "FAIL ") + msg)
    if not ok: fails.append(msg)

BOX = "document.querySelector('.layer:not(.closing) .game-dialog')"
async def shown(pg): return await pg.evaluate(f"!!{BOX}")
async def until(pg, js, ms=8000):
    try: await pg.wait_for_function(js, timeout=ms); return True
    except Exception: return False

async def session(pw, kind, errs, steps):
    os.environ["NEXUS_FAKE_DIALOG"] = kind
    p, _ = H.start()
    b = await pw.chromium.launch(executable_path="/usr/bin/google-chrome")
    ctx = await b.new_context(viewport={"width": 1280, "height": 760})
    await ctx.add_init_script(H.FAKE_PAD)
    pg = await ctx.new_page()
    pg.on("pageerror", lambda e: errs.append(str(e)))
    await H.enter(pg)
    await pg.evaluate("launchGame(S.games.find(isPlayable).key, true)")
    check(await until(pg, f"!!{BOX}", 25000), f"{kind}: the box appears over the game")
    await pg.wait_for_timeout(500)
    if SHOTS: await pg.screenshot(path=os.path.join(SHOTS, f"dialog-{kind}.png"))
    top = await pg.evaluate(f"(() => {{ const r = {BOX}.getBoundingClientRect(); return {BOX}.contains(document.elementFromPoint(r.x + r.width / 2, r.y + r.height / 2)); }})()")
    check(top, f"{kind}: nothing covers it")
    await steps(pg)
    await b.close()
    p.terminate(); p.wait()

async def keyboard(pg):
    check(await pg.evaluate(f"{BOX}.querySelector('h2').textContent + '|' + {BOX}.querySelector('input').placeholder + '|' + {BOX}.querySelector('.gd-count').textContent") == "What is your name?|Name|0 / 8", "the game's title, hint and length")
    check(await pg.evaluate("document.body.classList.contains('game-front')") is False, "NEXUS has the input")
    await pg.mouse.click(5, 5)
    await pg.keyboard.type("K"); await pg.keyboard.press("Enter")
    await pg.wait_for_timeout(400)
    check(await shown(pg) and "at least 2" in await pg.evaluate(f"{BOX}.querySelector('.gd-problem').textContent"), "a click beside it and a text that is too short do not close it")
    # NEXUS Home and back: the box returns with the game
    await pg.evaluate("suspendGame()")
    check(await until(pg, f"S.screen === 'home' && !{BOX}"), "NEXUS Home sets it aside")
    await pg.evaluate("resumeGame()")
    check(await until(pg, f"!!{BOX}"), "and it returns with the game")
    await pg.wait_for_timeout(400)
    await pg.evaluate("window.__connectPad()"); await pg.wait_for_timeout(600)
    # by controller: A on the field opens NEXUS's on-screen keyboard
    await pg.evaluate(f"window.__press({A})")
    if await until(pg, "!!OSK.target", 3000):
        for _ in range(3):
            await pg.evaluate(f"window.__press({A})"); await pg.wait_for_timeout(220)
        check(await pg.evaluate("OSK.target.value.length") >= 2, "typed with the controller: " + await pg.evaluate("OSK.target.value"))
        await pg.evaluate(f"window.__press({START})")
    else:
        check(False, "the on-screen keyboard opens for the field")
    check(await until(pg, f"!{BOX}"), "Enter answers and closes the box")
    check(await until(pg, "S.playing?.running && !S.playing.dialog && gameInFront()"), "the game is in front again")

async def error(pg):
    t = await pg.evaluate(f"{BOX}.textContent")
    check("could not reach the island" in t and "2001-0042" in t, "the message and its code")
    await pg.evaluate("window.__connectPad()"); await pg.wait_for_timeout(600)
    await pg.evaluate(f"window.__press({A})")
    check(await until(pg, f"!{BOX}") and await until(pg, "gameInFront()"), "A closes it")

async def main():
    errs = []
    async with async_playwright() as pw:
        await session(pw, "keyboard", errs, keyboard)
        await session(pw, "error", errs, error)
    check(not errs, f"no script errors {errs}")
    sys.exit(1 if fails else 0)
asyncio.run(main())
