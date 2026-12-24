# The Windows desktop as the end-to-end tests see it: windows, pixels, keys typed into the window in front.
import ctypes, ctypes.wintypes as wt, struct, zlib
from common import *

U, G = ctypes.WinDLL("user32"), ctypes.WinDLL("gdi32")
K = ctypes.WinDLL("kernel32")
K.OpenProcess.restype = ctypes.c_void_p; K.K32GetProcessMemoryInfo.argtypes = [ctypes.c_void_p, ctypes.c_void_p, wt.DWORD]; K.CloseHandle.argtypes = [ctypes.c_void_p]
G.DeleteDC.argtypes = G.DeleteObject.argtypes = [ctypes.c_void_p]
U.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4)) # real pixels
U.GetDC.restype = G.CreateCompatibleDC.restype = G.CreateCompatibleBitmap.restype = G.SelectObject.restype = ctypes.c_void_p
U.GetDC.argtypes = [ctypes.c_void_p]; U.ReleaseDC.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
G.GetPixel.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int]; G.GetPixel.restype = ctypes.c_uint32
G.CreateCompatibleDC.argtypes = [ctypes.c_void_p]; G.CreateCompatibleBitmap.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int]
G.SelectObject.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
G.BitBlt.argtypes = [ctypes.c_void_p] + [ctypes.c_int] * 4 + [ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_uint32]
G.GetDIBits.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_uint, ctypes.c_uint, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_uint]
for f in (U.IsWindowVisible, U.SetForegroundWindow, U.BringWindowToTop): f.argtypes = [ctypes.c_void_p]
for f in (U.GetClientRect, U.ClientToScreen, U.GetWindowThreadProcessId): f.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
PROC = ctypes.WINFUNCTYPE(ctypes.c_bool, ctypes.c_void_p, ctypes.c_void_p)

def windows(pid):
    out = []
    def each(w, _):
        p = wt.DWORD()
        U.GetWindowThreadProcessId(w, ctypes.byref(p))
        if p.value == pid and U.IsWindowVisible(w): out.append(w)
        return True
    U.EnumWindows(PROC(each), None)
    return out
def size(w):
    r = wt.RECT(); U.GetClientRect(w, ctypes.byref(r))
    return r.right, r.bottom
def origin(w):
    p = wt.POINT(0, 0); U.ClientToScreen(w, ctypes.byref(p))
    return p.x, p.y
def pixel(x, y):
    dc = U.GetDC(None); c = G.GetPixel(dc, x, y); U.ReleaseDC(None, dc)
    return "%02x%02x%02x" % (c & 255, c >> 8 & 255, c >> 16 & 255)
def focus(w):
    U.keybd_event(0x12, 0, 0, 0); U.SetForegroundWindow(w); U.keybd_event(0x12, 0, 2, 0) # (Alt: allowed to change the window in front)
    U.BringWindowToTop(w)
def key_down(name, down):
    vk = {"Return": 0x0D, "space": 0x20, "semicolon": 0xBA}.get(name) or ord(name.upper())
    U.keybd_event(vk, U.MapVirtualKeyW(vk, 0), 0 if down else 2, 0)
def mouse_moved(dx, dy): U.mouse_event(1, dx, dy, 0, 0) # by so much, as the mouse itself reports it
class CURSORINFO(ctypes.Structure): _fields_ = [("cbSize", wt.DWORD), ("flags", wt.DWORD), ("hCursor", ctypes.c_void_p), ("pos", wt.POINT)]
def mouse_state(): # where the cursor may go, and whether it has a picture (after it moved: windows choose it then)
    mouse_moved(1, 0); mouse_moved(-1, 0); time.sleep(0.05)
    r = wt.RECT(); U.GetClipCursor(ctypes.byref(r))
    c = CURSORINFO(cbSize=ctypes.sizeof(CURSORINFO)); U.GetCursorInfo(ctypes.byref(c))
    return (r.right - r.left, r.bottom - r.top), (U.GetSystemMetrics(0), U.GetSystemMetrics(1)), bool(c.hCursor and c.flags & 1)
def mouse_free(): # the cursor is seen and may go anywhere on the screen (a window that fills the screen confines it to nothing less)
    clip, screen, seen = mouse_state()
    return seen and clip[0] >= screen[0] and clip[1] >= screen[1]
_other = None
def leave(): # another program comes to the front
    global _other
    if _other is None:
        import subprocess
        _other = subprocess.Popen(["notepad.exe"])
        for _ in range(100):
            time.sleep(0.1)
            if U.FindWindowW("Notepad", None): break
    U.FindWindowW.restype = ctypes.c_void_p
    focus(U.FindWindowW("Notepad", None))
def left_closed():
    if _other: _other.kill()
def grab(): # the screen: width, height, four bytes for each pixel (blue, green, red, -)
    w, h = U.GetSystemMetrics(0), U.GetSystemMetrics(1)
    dc = U.GetDC(None); m = G.CreateCompatibleDC(dc); b = G.CreateCompatibleBitmap(dc, w, h); G.SelectObject(m, b)
    G.BitBlt(m, 0, 0, w, h, dc, 0, 0, 0x00CC0020)
    head = ctypes.create_string_buffer(struct.pack("<IiiHHIIiiII", 40, w, -h, 1, 32, 0, 0, 0, 0, 0, 0) + bytes(16)); px = ctypes.create_string_buffer(w * h * 4)
    G.GetDIBits(m, b, 0, h, px, head, 0)
    G.DeleteDC(m); G.DeleteObject(b); U.ReleaseDC(None, dc)
    return w, h, px.raw
def memory(pid): # MB of the process
    class Counters(ctypes.Structure): _fields_ = [("cb", wt.DWORD), ("faults", wt.DWORD)] + [(n, ctypes.c_size_t) for n in ("peak", "now", "a", "b", "c", "d", "e", "f")]
    c = Counters(); c.cb = ctypes.sizeof(c)
    p = K.OpenProcess(0x1000 | 0x10, False, pid)
    ok = K.K32GetProcessMemoryInfo(p, ctypes.byref(c), c.cb); K.CloseHandle(p)
    return c.now >> 20 if ok else 0
def screenshot(path):
    w, h, px = grab()
    raw = bytearray()
    for y in range(h):
        row = px[y * w * 4:(y + 1) * w * 4]; line = bytearray(w * 3)
        line[0::3], line[1::3], line[2::3] = row[2::4], row[1::4], row[0::4]
        raw += b"\0" + line
    def chunk(t, d): return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
    open(path, "wb").write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(bytes(raw))) + chunk(b"IEND", b""))
