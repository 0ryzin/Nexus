# What the end-to-end tests share on every system.
import asyncio, hashlib, json, os, shutil, time

BLUE, GREEN, YELLOW = "2040c0", "20c040", "c0c020" # the guest program's colours (engine/nexus/guest/game_test.c)

async def until(f, s=10):
    end = time.time() + s
    while time.time() < end:
        if f(): return True
        await asyncio.sleep(0.05)
    return bool(f())
def folder(D, ENGINE, GAME):
    """A NEXUS folder with only the independent engine, and a game folder with the guest program."""
    os.makedirs(D, exist_ok=True)
    open(D + "/portable.txt", "w").close()
    e = D + "/Engine/independent"
    os.makedirs(e, exist_ok=True)
    lib = "nexus_engine.dll" if os.name == "nt" else "nexus_engine.so"
    shutil.copy(ENGINE, e + "/" + lib)
    sha = hashlib.sha256(open(ENGINE, "rb").read()).hexdigest()
    json.dump({"version": "0.1.0-test", "api": 2, "files": {lib: sha}}, open(e + "/engine.json", "w"))
    games = os.path.abspath(D + "/Games")
    os.makedirs(games, exist_ok=True)
    shutil.copy(GAME, games + "/Colour Test.nro")
