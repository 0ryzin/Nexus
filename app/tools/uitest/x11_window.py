# Test helper (Linux CI): opens a 640x360 X11 window that changes colour every frame and prints
# its window number, standing in for the engine's game window when testing recording
# (capture_linux_test.go). Runs until killed.   python3 x11_window.py
import ctypes, ctypes.util, sys, time
x = ctypes.cdll.LoadLibrary(ctypes.util.find_library("X11") or "libX11.so.6")
x.XOpenDisplay.restype = ctypes.c_void_p
x.XDefaultScreen.argtypes = [ctypes.c_void_p]
x.XRootWindow.argtypes = [ctypes.c_void_p, ctypes.c_int]; x.XRootWindow.restype = ctypes.c_ulong
x.XCreateSimpleWindow.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_int, ctypes.c_int, ctypes.c_uint, ctypes.c_uint, ctypes.c_uint, ctypes.c_ulong, ctypes.c_ulong]
x.XCreateSimpleWindow.restype = ctypes.c_ulong
x.XMapWindow.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
x.XDefaultGC.argtypes = [ctypes.c_void_p, ctypes.c_int]; x.XDefaultGC.restype = ctypes.c_void_p
x.XSetForeground.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_ulong]
x.XFillRectangle.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_uint, ctypes.c_uint]
x.XFlush.argtypes = [ctypes.c_void_p]
x.XUnmapWindow.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
d = x.XOpenDisplay(None)
if not d:
    sys.exit("no display")
s = x.XDefaultScreen(d)
w = x.XCreateSimpleWindow(d, x.XRootWindow(d, s), 0, 0, 640, 360, 0, 0, 0)
x.XMapWindow(d, w); x.XFlush(d)
gc = x.XDefaultGC(d, s)
print(w, flush=True)
i = 0
while True:
    i += 1
    x.XSetForeground(d, gc, ((i * 7) % 256) << 16 | ((i * 3) % 256) << 8 | 0x40)
    x.XFillRectangle(d, w, gc, 0, 0, 640, 360)
    x.XFlush(d)
    time.sleep(1 / 60)
