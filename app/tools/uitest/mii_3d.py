# UI test (CI): the NEXUS 3D Mii (web/mii3d.js), on an isolated portable data folder.
#  - the Mii editor shows the figure in 3D (WebGL), drawn: pixels are not empty, the skin tone is
#    in the middle of the face
#  - every editor choice changes the figure: skin tone, hair colour, hairstyle, glasses, height,
#    favourite colour change the picture; the model is rebuilt without page errors
#  - every one of the ten hairstyles and all twelve face shapes and twenty glasses build
#  - dragging turns it; the right stick turns it
#  - a saved Mii is read back with the same fields and shows in "View in 3D"
#  - no Nintendo data: the 3D code loads nothing from the network or the firmware
#   python3 mii_3d.py <NEXUS binary>
import asyncio, os, sys, tempfile, shutil, json, urllib.request
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "perf"))
import nexus_harness as H
from playwright.async_api import async_playwright

ISO = tempfile.mkdtemp(prefix="nexus-mii3d-")
open(os.path.join(ISO, "portable.txt"), "w").close()
H.configure(sys.argv[1], ISO)
fails = []
def check(ok, msg):
    print(("PASS " if ok else "FAIL ") + msg)
    if not ok: fails.append(msg)

SNAP = """(() => { const c = document.querySelector('canvas.mii-3d'); if (!c) return null;
  const t = document.createElement('canvas'); t.width = c.width; t.height = c.height; const g = t.getContext('2d');
  g.drawImage(c, 0, 0); const d = g.getImageData(0, 0, c.width, c.height).data; let filled = 0, sum = 0;
  for (let i = 0; i < d.length; i += 4) { if (d[i + 3] > 0) filled++; sum = (sum * 31 + d[i] + d[i + 1] * 3 + d[i + 2] * 7) % 1000000007; }
  return { filled, sum, w: c.width, h: c.height }; })()"""

async def main():
    p, _ = H.start()
    reqs = []
    async with async_playwright() as pw:
        b = await pw.chromium.launch(executable_path="/usr/bin/google-chrome", args=["--use-gl=angle", "--use-angle=swiftshader", "--enable-unsafe-swiftshader"])
        pg = await b.new_page(viewport={"width": 1280, "height": 800})
        errs = []; pg.on("pageerror", lambda e: errs.append(str(e)))
        pg.on("request", lambda r: reqs.append(r.url))
        await pg.add_init_script(H.FAKE_PAD)
        await pg.goto(f"http://localhost:{H.PORT}/"); await pg.wait_for_timeout(2500)
        prof = H.api("/api/profiles")[0]["id"]
        await pg.evaluate(f"selectProfile('{prof}')"); await pg.wait_for_timeout(800)
        meta = H.api(f"/api/profiles/{prof}/miis")
        await pg.evaluate(f"MiiUI.meta = {json.dumps(meta)}")
        await pg.evaluate("window.__m = { id: '', name: 'Tess', fields: { ...MiiUI.meta.base.male } }; MiiUI.editor(" + json.dumps(prof) + ", window.__m, () => { window.__saved = true; })")
        await pg.wait_for_timeout(1200)
        has = await pg.evaluate("!!document.querySelector('.mii-preview canvas.mii-3d')")
        check(has, "the editor shows the Mii in 3D (WebGL)")
        if not has:
            print("no WebGL in this browser: the 2D drawing is used instead"); await b.close(); p.terminate(); sys.exit(1)
        s0 = await pg.evaluate(SNAP)
        check(s0 and s0["filled"] > 5000, f"the figure is drawn ({s0})")
        # the face's middle is the skin tone (no texture problems): read the pixel at the head
        async def centre_rgb():
            return await pg.evaluate("""(() => { const c = document.querySelector('canvas.mii-3d'); const v = c._mii3d;
              v.rotate(-v.yaw, 0); const t = document.createElement('canvas'); t.width = c.width; t.height = c.height;
              const g = t.getContext('2d'); g.drawImage(c, 0, 0); const x = Math.round(c.width / 2), y = Math.round(c.height * 0.2);
              return Array.from(g.getImageData(x, y, 1, 1).data); })()""")
        await pg.evaluate("document.body.classList.add('anim-off')")  # stop the idle turn for pixel checks
        rgb = await centre_rgb()
        check(rgb[3] > 0 and rgb[0] > rgb[2], f"skin colour on the face's front ({rgb})")
        async def change(field, value, label):
            before = await pg.evaluate(SNAP)
            await pg.evaluate(f"window.__m.fields[{field!r}] = {value}; document.querySelector('canvas.mii-3d')._mii3d.set(window.__m.fields)")
            await pg.wait_for_timeout(150)
            after = await pg.evaluate(SNAP)
            check(after["sum"] != before["sum"], f"{label} changes the figure")
        await change("facelineColor", 9, "skin tone")
        await change("hairColor", 7, "hair colour")
        await change("hairType", 34, "hairstyle")
        await change("eyeColor", 12, "eye colour")
        await change("mouthType", 1, "mouth")
        await change("beardType", 4, "beard")
        await change("glassType", 15, "sunglasses")
        await change("height", 127, "height")
        await change("favoriteColor", 5, "favourite colour")
        # every hairstyle, face shape and glasses type builds without errors
        built = await pg.evaluate("""(() => { const v = document.querySelector('canvas.mii-3d')._mii3d, f = { ...window.__m.fields }, seen = new Set(); let n = 0;
          for (let h = 0; h < 132; h++) { f.hairType = h; v.set(f); seen.add(v.style()); n++; }
          for (let s = 0; s < 12; s++) { f.facelineType = s; v.set(f); n++; }
          for (let g = 0; g < 20; g++) { f.glassType = g; v.set(f); n++; }
          for (let b = 0; b < 7; b++) { f.beardType = b; f.mustacheType = b; v.set(f); n++; }
          return { n, styles: seen.size }; })()""")
        check(built["n"] == 171 and built["styles"] == 10, f"all hairstyles, face shapes, glasses and facial hair build ({built})")
        # turning: drag, and the right stick
        y0 = await pg.evaluate("document.querySelector('canvas.mii-3d')._mii3d.yaw")
        box = await pg.evaluate("(() => { const r = document.querySelector('canvas.mii-3d').getBoundingClientRect(); return [r.x + r.width / 2, r.y + r.height / 2]; })()")
        await pg.mouse.move(*box); await pg.mouse.down(); await pg.mouse.move(box[0] + 80, box[1], steps=5); await pg.mouse.up()
        y1 = await pg.evaluate("document.querySelector('canvas.mii-3d')._mii3d.yaw")
        check(abs(y1 - y0) > 0.5, f"dragging turns the figure ({y0:.2f} -> {y1:.2f})")
        await pg.evaluate("window.__connectPad && window.__connectPad()")
        await pg.evaluate("window.__pads[0].axes[2] = 0.9"); await pg.wait_for_timeout(400); await pg.evaluate("window.__pads[0].axes[2] = 0")
        y2 = await pg.evaluate("document.querySelector('canvas.mii-3d')._mii3d.yaw")
        check(abs(y2 - y1) > 0.05, f"the right stick turns the figure ({y1:.2f} -> {y2:.2f})")
        # save, read back, view in 3D
        await pg.evaluate("[...document.querySelectorAll('.sheet button')].find(b => b.textContent === 'Save Mii').click()")
        await pg.wait_for_timeout(800)
        col = H.api(f"/api/profiles/{prof}/miis")["collection"]["miis"]
        sent = await pg.evaluate("window.__m.fields")
        check(len(col) == 1 and col[0]["name"] == "Tess" and all(col[0]["fields"].get(k) == v for k, v in sent.items() if k in ("hairType", "hairColor", "glassType", "height", "favoriteColor", "facelineColor")), "the saved Mii is read back with the same choices")
        await pg.evaluate(f"MiiUI.viewer({json.dumps(col[0])})"); await pg.wait_for_timeout(800)
        sv = await pg.evaluate(SNAP)
        check(await pg.evaluate("!!document.querySelector('.mii-view canvas.mii-3d')") and sv and sv["filled"] > 5000, "View in 3D shows the saved Mii")
        bad = [u for u in reqs if not u.startswith(f"http://localhost:{H.PORT}/") and not u.startswith("data:")]
        check(not bad, f"nothing is loaded from elsewhere ({bad[:3]})")
        mii_files = [u for u in reqs if "mii" in u.lower() and "/api/" not in u]
        check(all(u.endswith(("/mii.js", "/mii3d.js")) for u in mii_files), f"the 3D Mii uses only NEXUS's own code ({mii_files})")
        check(not errs, f"no page errors {errs}")
        await b.close()
    p.terminate()
    shutil.rmtree(ISO, ignore_errors=True)
    print("FAILED" if fails else "ALL PASSED")
    sys.exit(1 if fails else 0)

asyncio.run(main())
