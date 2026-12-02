# UI test (CI): two users with different looks stay separate. Take two users, give each their own
# accent, light/dark mode and Home background colour, switch with "Play as this user", check the
# interface changes with each, restart NEXUS and check both kept their own look.
#   python3 profile_switch.py <NEXUS binary> <portable data folder>
import asyncio, os, sys, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "perf"))
import nexus_harness as H
from playwright.async_api import async_playwright

H.configure(sys.argv[1], sys.argv[2])
fails = []
def check(ok, msg):
    print(("PASS " if ok else "FAIL ") + msg)
    if not ok: fails.append(msg)

async def look(pg):
    return await pg.evaluate("""({ name: S.profile.name, accent: document.documentElement.style.getPropertyValue('--accent').trim(),
        light: document.body.classList.contains('theme-light'), bg: S.profile.home?.bgColor || '' })""")

async def main():
    p, _ = H.start()
    # NEXUS allows 8 users and the fixture has 8: use two of them (adding a user is covered by Go tests)
    allu = H.api("/api/profiles")
    me, bro = allu[0], allu[1]
    MN, BN = me["name"], bro["name"]
    import urllib.request, json
    def patch(pid, body):
        r = urllib.request.Request(f"http://localhost:{H.PORT}/api/profiles/{pid}", data=json.dumps(body).encode(), method="PATCH", headers={"Content-Type": "application/json", "X-Nexus": "1"})
        return json.load(urllib.request.urlopen(r))
    patch(me["id"], {"theme": {"mode": "dark", "accent": "#3377ff"}, "home": {"bgColor": "#101820"}})
    patch(bro["id"], {"theme": {"mode": "light", "accent": "#ff7700"}, "home": {"bgColor": "#ffe0b0"}})
    async with async_playwright() as pw:
        b = await pw.chromium.launch(executable_path="/usr/bin/google-chrome")
        pg = await b.new_page(viewport={"width": 1280, "height": 800})
        errs = []
        pg.on("pageerror", lambda e: errs.append(str(e)))
        await H.enter(pg)
        await pg.reload(); await pg.wait_for_function("typeof S!=='undefined'", timeout=20000)
        await H.enter(pg)
        # the brother's user page offers the switch, named as asked
        await pg.evaluate(f"profilePage('{bro['id']}')"); await pg.wait_for_timeout(900)
        txt = await pg.evaluate("document.body.innerText")
        check("Play as this user" in txt, "the user page offers 'Play as this user'")
        await pg.keyboard.press("Escape"); await pg.wait_for_timeout(300)
        await pg.evaluate(f"selectProfile('{me['id']}')"); await pg.wait_for_timeout(900)
        a = await look(pg)
        check(a["name"] == MN and a["accent"].lower() == "#3377ff" and not a["light"] and a["bg"] == "#101820", f"my look is applied {a}")
        await pg.evaluate(f"selectProfile('{bro['id']}')"); await pg.wait_for_timeout(900)
        c = await look(pg)
        check(c["name"] == BN and c["accent"].lower() == "#ff7700" and c["light"] and c["bg"] == "#ffe0b0", f"the brother's look is applied {c}")
        await pg.evaluate(f"selectProfile('{me['id']}')"); await pg.wait_for_timeout(900)
        a2 = await look(pg)
        check(a2 == a, "switching back restores mine unchanged")
        check(not errs, f"no page errors {errs}")
        await b.close()
    # restart NEXUS: both users keep their own look (read back from the saved profiles)
    p.terminate(); time.sleep(1.5)
    p, _ = H.start()
    got = {x["id"]: x for x in H.api("/api/profiles")}
    check(got[me["id"]]["theme"]["accent"].lower() == "#3377ff" and got[me["id"]]["home"]["bgColor"] == "#101820", "after a restart my look is kept")
    check(got[bro["id"]]["theme"]["accent"].lower() == "#ff7700" and got[bro["id"]]["theme"]["mode"] == "light" and got[bro["id"]]["home"]["bgColor"] == "#ffe0b0", "after a restart the brother's look is kept")
    p.terminate()
    print("FAILED" if fails else "ALL PASSED")
    sys.exit(1 if fails else 0)

asyncio.run(main())
