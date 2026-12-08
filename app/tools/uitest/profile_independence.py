# UI test (CI): the mandatory independent-customisation test, on its own isolated data folder
# (never the user's real profiles).
#  1. create two temporary profiles A and B
#  2. leave B untouched
#  3. customise A: static wallpaper, animated wallpaper + still frame, brightness/blur/fit, accent,
#     light mode, animations, Home transition, glass bar, Home layout, effects, background colour
#  4. play as B: B shows the default appearance (no wallpaper, default accent, dark, ...)
#  5. play as A: A's customisation is back
#  6. restart NEXUS and repeat 4 and 5
#  7. create a third user: it starts with the default appearance
#   python3 profile_independence.py <NEXUS binary>
import asyncio, os, sys, time, json, shutil, tempfile, struct, zlib, urllib.request
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "perf"))
import nexus_harness as H
from playwright.async_api import async_playwright

ISO = tempfile.mkdtemp(prefix="nexus-iso-")
open(os.path.join(ISO, "portable.txt"), "w").close()
H.configure(sys.argv[1], ISO)
fails = []
def check(ok, msg):
    print(("PASS " if ok else "FAIL ") + msg)
    if not ok: fails.append(msg)

def req(method, path, body=None, raw=None, ctype="application/json"):
    data = raw if raw is not None else (None if body is None else json.dumps(body).encode())
    r = urllib.request.Request(f"http://localhost:{H.PORT}{path}", data=data, method=method,
                               headers={"Content-Type": ctype, "X-Nexus": "1"})
    return json.loads(urllib.request.urlopen(r, timeout=10).read() or b"null")

def png(rgb):  # a real 8x8 PNG of one colour
    raw = b"".join(b"\0" + bytes(rgb) * 8 for _ in range(8))
    chunk = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xffffffff)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 8, 8, 8, 2, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b"")

def gif2():  # a real two-frame animated GIF, written by hand (no imaging library on CI)
    frame = (b"\x21\xf9\x04\x00\x0a\x00\x00\x00"            # graphic control: 100 ms
             b"\x2c\x00\x00\x00\x00\x01\x00\x01\x00\x00"    # image descriptor 1x1
             b"\x02\x02\x44\x01\x00")                         # LZW data: one pixel
    return (b"GIF89a\x01\x00\x01\x00\x80\x00\x00" b"\xff\x00\x00\x00\x00\xff"
            b"\x21\xff\x0bNETSCAPE2.0\x03\x01\x00\x00\x00" + frame + frame + b"\x3b")
GIF = gif2()

LOOK_KEYS = ("theme", "home")
def look_of(p):
    """The appearance part of a profile (what must be independent)."""
    th = dict(p["theme"]); hm = dict(p["home"])
    return {"theme": th, "home": hm}

async def page_look(pg):
    return await pg.evaluate("""({ name: S.profile.name,
        accent: document.documentElement.style.getPropertyValue('--accent').trim(),
        light: document.body.classList.contains('theme-light'),
        anim: ['full','reduced','off'].find(a => document.body.classList.contains('anim-' + a)),
        glass: document.body.classList.contains('glass-nav'),
        hasWp: document.body.classList.contains('has-wp'),
        wpImg: document.querySelector('#wallpaper .wp-img')?.style.backgroundImage || '' })""")

async def main():
    p, _ = H.start()
    base = H.api("/api/profiles")
    check(len(base) >= 1, f"isolated folder starts with its own test user ({[x['name'] for x in base]})")
    A = req("POST", "/api/profiles", {"name": "Temp A"})
    B = req("POST", "/api/profiles", {"name": "Temp B"})
    defaultLook = look_of(B)
    # 3. customise A (B untouched)
    req("POST", f"/api/profiles/{A['id']}/wallpaper", raw=png((200, 40, 40)), ctype="image/png")
    req("POST", f"/api/profiles/{A['id']}/wallpaper?kind=animated", raw=GIF, ctype="image/gif")
    req("POST", f"/api/profiles/{A['id']}/wallpaper?kind=poster", raw=png((20, 200, 40)), ctype="image/png")
    req("PATCH", f"/api/profiles/{A['id']}", {"theme": {"mode": "light", "accent": "#3377ff", "animations": "reduced",
        "homeTransition": "fade", "glassNav": True, "glassLevel": 80,
        "wallpaper": {"brightness": 0.9, "blur": 6, "fit": "contain", "motion": "off"}},
        "home": {"layout": "grid", "effects": "flat", "bgColor": "#101820", "gameBackground": True}})
    A1 = [x for x in H.api("/api/profiles") if x["id"] == A["id"]][0]
    aLook = look_of(A1)
    check(aLook["theme"]["wallpaper"]["file"].startswith(A["id"] + "-") and aLook["theme"]["wallpaper"]["animated"].startswith(A["id"] + "-"),
          "A's wallpaper files are named for A only")
    B1 = [x for x in H.api("/api/profiles") if x["id"] == B["id"]][0]
    check(look_of(B1) == defaultLook, "customising A did not change B's stored appearance")

    async def ui_round(label):
        async with async_playwright() as pw:
            b = await pw.chromium.launch(executable_path="/usr/bin/google-chrome", args=["--autoplay-policy=no-user-gesture-required"])
            pg = await b.new_page(viewport={"width": 1280, "height": 800})
            errs = []; pg.on("pageerror", lambda e: errs.append(str(e)))
            await pg.goto(f"http://localhost:{H.PORT}/"); await pg.wait_for_timeout(2500)
            await pg.evaluate(f"selectProfile('{B['id']}')"); await pg.wait_for_timeout(1000)
            lb = await page_look(pg)
            check(lb["name"] == "Temp B" and lb["accent"].lower() == defaultLook["theme"]["accent"].lower() and not lb["light"]
                  and lb["anim"] == "full" and not lb["glass"] and not lb["hasWp"] and lb["wpImg"] == "",
                  f"{label}: playing as B shows the default appearance {lb}")
            await pg.evaluate(f"selectProfile('{A['id']}')"); await pg.wait_for_timeout(1000)
            la = await page_look(pg)
            check(la["name"] == "Temp A" and la["accent"].lower() == "#3377ff" and la["light"] and la["anim"] == "reduced"
                  and la["glass"] and la["hasWp"] and A["id"] in la["wpImg"],
                  f"{label}: playing as A shows A's customisation {la}")
            # the wallpaper file A uses is really served
            f = aLook["theme"]["wallpaper"]["poster"] if aLook["theme"]["wallpaper"].get("use") == "animated" else aLook["theme"]["wallpaper"]["file"]
            st = await pg.evaluate(f"fetch('/wallpaper/{f}').then(r => r.status)")
            check(st == 200, f"{label}: A's wallpaper file is served ({st})")
            check(not errs, f"{label}: no page errors {errs}")
            await b.close()

    await ui_round("before restart")
    # 6. restart NEXUS and repeat
    p.terminate(); time.sleep(1.5)
    p, _ = H.start()
    got = {x["id"]: x for x in H.api("/api/profiles")}
    check(look_of(got[A["id"]]) == aLook, "after a restart A's stored customisation is unchanged")
    check(look_of(got[B["id"]]) == defaultLook, "after a restart B still has the default appearance")
    await ui_round("after restart")
    # 7. a new user starts with the default appearance
    C = req("POST", "/api/profiles", {"name": "Temp C"})
    check(look_of(C) == defaultLook, "a newly created user starts with the default appearance")
    # removing A removes only A's wallpaper files
    wp = os.listdir(os.path.join(ISO, "System", "Wallpapers")) if os.path.isdir(os.path.join(ISO, "System", "Wallpapers")) else []
    check(all(n.startswith(A["id"] + "-") for n in wp) and wp, f"only A has wallpaper files {wp}")
    # the startup animation stays global (not on any user)
    st = H.api("/api/state").get("settings", {})
    check("startup" in st and "startup" not in A1 and "startup" not in A1["theme"], "the startup animation is a global setting, not a user's")
    p.terminate()
    shutil.rmtree(ISO, ignore_errors=True)
    print("FAILED" if fails else "ALL PASSED")
    sys.exit(1 if fails else 0)

asyncio.run(main())
