"""Finds a window by its colour on the X server of $DISPLAY and clicks in it through XTest, as a
user's pointer would (runtime/tools/wine_smoke.sh: the instance's screen of the Windows worker
under wine, drawn in an Xvfb).

    python3 tests/windows/xscreen.py RRGGBB DX DY SECONDS

Waits up to SECONDS for a pixel of colour RRGGBB, the first in reading order (the top left corner
of the area of that colour), and clicks DX, DY pixels right of and below it. Prints where it found
the colour; exits 1 when it did not, 2 without an X server (libX11 and libXtst through ctypes,
nothing to install).
"""

import ctypes
import sys
import time


class XImage(ctypes.Structure):
    _fields_ = [("width", ctypes.c_int), ("height", ctypes.c_int), ("xoffset", ctypes.c_int),
                ("format", ctypes.c_int), ("data", ctypes.POINTER(ctypes.c_char)), ("byte_order", ctypes.c_int),
                ("bitmap_unit", ctypes.c_int), ("bitmap_bit_order", ctypes.c_int), ("bitmap_pad", ctypes.c_int),
                ("depth", ctypes.c_int), ("bytes_per_line", ctypes.c_int), ("bits_per_pixel", ctypes.c_int)]


def main():
    if len(sys.argv) != 5:
        print(__doc__.strip().splitlines()[3].strip(), file=sys.stderr)
        return 2
    colour = int(sys.argv[1], 16)
    dx, dy, seconds = int(sys.argv[2]), int(sys.argv[3]), float(sys.argv[4])
    try:
        x11 = ctypes.CDLL("libX11.so.6")
        xtest = ctypes.CDLL("libXtst.so.6")
    except OSError as error:
        print(f"xscreen: {error}", file=sys.stderr)
        return 2
    x11.XOpenDisplay.restype = ctypes.c_void_p
    x11.XDefaultRootWindow.restype = ctypes.c_ulong
    x11.XDefaultRootWindow.argtypes = [ctypes.c_void_p]
    x11.XGetImage.restype = ctypes.POINTER(XImage)
    x11.XGetImage.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_int, ctypes.c_int, ctypes.c_uint,
                              ctypes.c_uint, ctypes.c_ulong, ctypes.c_int]
    for name in ("XDisplayWidth", "XDisplayHeight"):
        getattr(x11, name).argtypes = [ctypes.c_void_p, ctypes.c_int]
    for name in ("XFlush", "XCloseDisplay"):
        getattr(x11, name).argtypes = [ctypes.c_void_p]
    xtest.XTestFakeMotionEvent.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_ulong]
    xtest.XTestFakeButtonEvent.argtypes = [ctypes.c_void_p, ctypes.c_uint, ctypes.c_int, ctypes.c_ulong]
    display = x11.XOpenDisplay(None)
    if not display:
        print("xscreen: no X server ($DISPLAY)", file=sys.stderr)
        return 2
    width, height = x11.XDisplayWidth(display, 0), x11.XDisplayHeight(display, 0)
    root = x11.XDefaultRootWindow(display)
    # A 32-bit ZPixmap of a 24-bit visual, little-endian: B, G, R, X.
    want = bytes((colour & 0xff, (colour >> 8) & 0xff, (colour >> 16) & 0xff))
    found = None
    until = time.monotonic() + seconds
    while found is None and time.monotonic() < until:
        image = x11.XGetImage(display, root, 0, 0, width, height, 0xffffffff, 2)  # ZPixmap
        if image and image.contents.bits_per_pixel == 32:
            line = image.contents.bytes_per_line
            data = ctypes.string_at(image.contents.data, line * height)
            at = 0
            while found is None:
                at = data.find(want, at)
                if at < 0:
                    break
                if at % 4 == 0:
                    found = ((at % line) // 4, at // line)
                at += 1
        if found is None:
            time.sleep(0.25)
    if found is None:
        print(f"xscreen: no pixel of {sys.argv[1]} in {seconds:g} s")
        x11.XCloseDisplay(display)
        return 1
    x, y = found[0] + dx, found[1] + dy
    print(f"xscreen: {sys.argv[1]} at {found[0]},{found[1]}; click at {x},{y}")
    xtest.XTestFakeMotionEvent(display, 0, x, y, 0)
    x11.XFlush(display)
    time.sleep(0.05)
    xtest.XTestFakeButtonEvent(display, 1, 1, 0)
    x11.XFlush(display)
    time.sleep(0.08)
    xtest.XTestFakeButtonEvent(display, 1, 0, 0)
    x11.XFlush(display)
    x11.XCloseDisplay(display)
    return 0


if __name__ == "__main__":
    sys.exit(main())
