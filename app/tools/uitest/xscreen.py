# The X display as the end-to-end tests see it: windows, pixels, keys typed through the server.
import ctypes, subprocess, time
from common import *

X, T = ctypes.CDLL("libX11.so.6"), ctypes.CDLL("libXtst.so.6")
X.XOpenDisplay.restype = ctypes.c_void_p
X.XDefaultRootWindow.argtypes = [ctypes.c_void_p]; X.XDefaultRootWindow.restype = ctypes.c_ulong
X.XQueryTree.argtypes = [ctypes.c_void_p, ctypes.c_ulong] + [ctypes.c_void_p] * 4
X.XGetGeometry.argtypes = [ctypes.c_void_p, ctypes.c_ulong] + [ctypes.c_void_p] * 7
X.XSetInputFocus.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_int, ctypes.c_ulong]
X.XStringToKeysym.argtypes = [ctypes.c_char_p]; X.XStringToKeysym.restype = ctypes.c_ulong
X.XKeysymToKeycode.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
X.XSync.argtypes = [ctypes.c_void_p, ctypes.c_int]
T.XTestFakeKeyEvent.argtypes = [ctypes.c_void_p, ctypes.c_uint, ctypes.c_int, ctypes.c_ulong]
X.XInitThreads() # (the mouse is moved beside the rest)
dpy = X.XOpenDisplay(None)
root = X.XDefaultRootWindow(dpy)
# a window that has just gone while it is looked at is no reason to end the test (Xlib would end the process)
_ignore = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p)(lambda d, e: 0)
X.XSetErrorHandler(_ignore)


def children(w):
    r, p, n, kids = ctypes.c_ulong(), ctypes.c_ulong(), ctypes.c_uint(), ctypes.POINTER(ctypes.c_ulong)()
    X.XQueryTree(dpy, w, ctypes.byref(r), ctypes.byref(p), ctypes.byref(kids), ctypes.byref(n))
    return [kids[i] for i in range(n.value)]
def size(w):
    r, x, y, a, b, c, d = ctypes.c_ulong(), ctypes.c_int(), ctypes.c_int(), ctypes.c_uint(), ctypes.c_uint(), ctypes.c_uint(), ctypes.c_uint()
    X.XGetGeometry(dpy, w, *(ctypes.byref(v) for v in (r, x, y, a, b, c, d)))
    return a.value, b.value
def key(name, hold=0.12):
    code = X.XKeysymToKeycode(dpy, X.XStringToKeysym(name.encode()))
    T.XTestFakeKeyEvent(dpy, code, 1, 0); X.XSync(dpy, 0); time.sleep(hold)
    T.XTestFakeKeyEvent(dpy, code, 0, 0); X.XSync(dpy, 0); time.sleep(0.05)
def pixel(x=900, y=600):
    out = subprocess.run(["import", "-window", "root", "-crop", f"1x1+{x}+{y}", "-depth", "8", "rgb:-"], capture_output=True).stdout
    return out[:3].hex()
def key_down(name, down):
    T.XTestFakeKeyEvent(dpy, X.XKeysymToKeycode(dpy, X.XStringToKeysym(name.encode())), int(down), 0); X.XSync(dpy, 0)
T.XTestFakeRelativeMotionEvent.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_ulong]
def mouse_moved(dx, dy): T.XTestFakeRelativeMotionEvent(dpy, dx, dy, 0); X.XSync(dpy, 0)
X.XGrabPointer.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_int, ctypes.c_uint, ctypes.c_int, ctypes.c_int, ctypes.c_ulong, ctypes.c_ulong, ctypes.c_ulong]
X.XUngrabPointer.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
def mouse_state(): return "free" if mouse_free() else "held"
def mouse_free(): # nobody has taken the pointer
    ok = X.XGrabPointer(dpy, root, 0, 0, 1, 1, 0, 0, 0) == 0
    if ok: X.XUngrabPointer(dpy, 0); X.XSync(dpy, 0)
    return ok
def leave(): X.XSetInputFocus(dpy, 1, 0, 0); X.XSync(dpy, 0) # nobody has the keyboard
def left_closed(): pass
def focus(w):
    X.XSetInputFocus(dpy, w, 2, 0); X.XSync(dpy, 0)
def windows(pid=0): return children(root)
def origin(w): return 0, 0 # (without a window manager)
def grab(): # the screen: width, height, four bytes for each pixel (blue, green, red, -)
    w, h = size(root)
    return w, h, subprocess.run("import -window root ppm:- | convert ppm:- -depth 8 bgra:-", shell=True, capture_output=True).stdout
def memory(pid): # MB of the process and of those that it started
    total, parent = {}, {}
    for p in filter(str.isdigit, os.listdir("/proc")):
        try:
            s = dict(l.split(":\t", 1) for l in open(f"/proc/{p}/status").read().splitlines() if ":\t" in l)
            parent[int(p)] = int(s["PPid"]); total[int(p)] = int(s.get("VmRSS", "0 kB").split()[0]) // 1024
        except (OSError, ValueError, KeyError): pass
    mine = {pid}
    for _ in range(6): mine |= {p for p, q in parent.items() if q in mine}
    return sum(total[p] for p in mine if p in total)
def screenshot(path): subprocess.run(["import", "-window", "root", path])
