# What the end-to-end tests share on every system.
import array, asyncio, hashlib, json, os, shutil, time

BLUE, GREEN, YELLOW, BLACK, VIOLET = "2040c0", "20c040", "c0c020", "000000", "c020c0" # the guest program's colours (engine/nexus/guest/game_test.c)

async def until(f, s=10):
    end = time.time() + s
    while time.time() < end:
        if f(): return True
        await asyncio.sleep(0.05)
    return bool(f())
def folder(D, ENGINE, GAME, production=False):
    """A NEXUS folder with only the independent engine, and a game folder with the guest program."""
    os.makedirs(D, exist_ok=True)
    open(D + "/portable.txt", "w").close()
    e = D + "/Engine/independent"
    os.makedirs(e, exist_ok=True)
    lib = "nexus_engine.dll" if os.name == "nt" else "nexus_engine.so"
    shutil.copy(ENGINE, e + "/" + lib)
    sha = hashlib.sha256(open(ENGINE, "rb").read()).hexdigest()
    json.dump({"version": "0.1.0-test", "api": 2, "files": {lib: sha}}, open(e + "/engine.json", "w"))
    if production: # stands in for the other engine: there, but never loaded
        shutil.copy(ENGINE, D + "/Engine/" + lib)
        json.dump({"version": "0.8.0-test", "api": 2, "files": {lib: sha}}, open(D + "/Engine/engine.json", "w"))
    games = os.path.abspath(D + "/Games")
    os.makedirs(games, exist_ok=True)
    if os.path.basename(GAME) == "main.nso": # with its main.npdm: a game's ExeFS folder
        shutil.copytree(os.path.dirname(GAME), games + "/Colour Test/exefs")
        return
    form = os.path.splitext(GAME)[1]
    if form in (".nro", ".nso"):
        shutil.copy(GAME, games + "/Colour Test" + form)
        return
    # as users have games: the package, its update beside it, and the keys that open them (made up by engine/nexus/tools/mknca.py)
    update = form if form in (".nsz", ".nup", ".nca") else ".nsp"
    shutil.copy(GAME, games + "/Colour Test" + form)
    shutil.copy(os.path.join(os.path.dirname(GAME), "update" + update), games + "/Colour Test update" + update)
    os.makedirs(D + "/System/Engine/keys", exist_ok=True)
    shutil.copy(os.path.join(os.path.dirname(GAME), "test.keys"), D + "/System/Engine/keys/prod.keys")


# ---- what the engine plays, and a virtual controller (engine/nexus: audio/sink.h, input/pads_sdl.cpp) ----
SOUND = PAD = ""
def sound_and_pad(D):
    """Before NEXUS starts: its engine writes the sound to a file and takes a controller from another."""
    global SOUND, PAD
    SOUND, PAD = os.path.abspath(D) + ".sound", os.path.abspath(D) + ".pad"
    for f in (SOUND, PAD, PAD + ".rumble"):
        if os.path.exists(f): os.remove(f)
    os.environ["NEXUS_AUDIO"] = "file:" + SOUND
    os.environ["NEXUS_TEST_PAD"] = PAD
def _again(f): # (Windows: not while the engine has the file open)
    for _ in range(100):
        try: return f()
        except PermissionError: time.sleep(0.003)
    return f()
def pad(buttons=0, x=0, y=0):
    """SDL's button bits (0 south, 1 east), the left stick."""
    with open(PAD + ".new", "w") as f: f.write(f"{buttons} {x} {y} 0 0 -32768 -32768")
    _again(lambda: os.replace(PAD + ".new", PAD))
def pad_gone(): _again(lambda: os.remove(PAD))
def rumble(): return os.path.exists(PAD + ".rumble") and _again(lambda: open(PAD + ".rumble").read()).split() not in ([], ["0", "0"])
def tone():
    """Of the last 0.3 seconds played: the loudest sample and the frequency."""
    if not os.path.exists(SOUND): return 0, 0
    n = 14400 * 4
    with open(SOUND, "rb") as f:
        f.seek(max(0, os.path.getsize(SOUND) // 4 * 4 - n)); b = f.read(n)
    left = array.array("h", b[:len(b) // 4 * 4])[0::2]
    return max(left, default=0), round(sum(1 for i in range(1, len(left)) if left[i - 1] < 0 <= left[i]) * 48000 / max(1, len(left)))
