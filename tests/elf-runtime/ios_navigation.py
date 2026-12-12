"""Check five settled Settings captures from the 1280x720 Simulator viewer on macOS."""
import argparse
from pathlib import Path
import struct
import subprocess
import tempfile


def capture(png, bmp):
    # sips decodes the PNG without requiring a third-party image library.
    subprocess.run(["sips", "-s", "format", "bmp", png, "--out", bmp],
                   stdout=subprocess.DEVNULL, check=True)
    data = bmp.read_bytes()
    offset, _, width, height, planes, bits, compression = struct.unpack_from("<IIiiHHI", data, 10)
    if (data[:2] != b"BM" or (width, abs(height), planes, bits, compression) != (1280, 720, 1, 24, 0)
            or len(data) < offset + 720 * 1280 * 3):
        raise ValueError(f"{png}: expected a 1280x720 viewer capture")
    # Sample the green channel of the list. Ignore the clock, back button,
    # bottom search field and pillarboxes. BMP rows can be stored bottom up.
    def row(y, x):
        return offset + ((y if height < 0 else 719 - y) * width + x) * 3

    pixels = bytearray()
    for y in range(55, 635):
        start = row(y, 482)
        pixels.extend(data[start + 1:start + 315 * 3:3])

    # A rounded gray placeholder has edges. Only count detail inside the
    # central 18x18 of each 23x23 icon, excluding the Account header.
    detailed = 0
    for center in (235, 279, 323, 367, 411, 455, 499, 572):
        patch = b"".join(data[row(y, 502):row(y, 520)] for y in range(center - 9, center + 9))
        for channel in range(3):
            values = sorted(patch[channel::3])
            if values[-12] - values[11] >= 40:
                detailed += 1
                break
    return pixels, detailed


def difference(a, b):
    return sum(abs(x - y) > 32 for x, y in zip(a, b))


def check(frames, require_icons):
    root, general, back, general2, back2 = [pixels for pixels, _ in frames]
    for name, pixels in (("Settings", root), ("General", general)):
        if sum(x < 100 for x in pixels) < 500 or sum(x > 225 for x in pixels) < len(pixels) * 0.8:
            raise ValueError(f"{name}: expected a populated light-mode list")
    separation = difference(root, general)
    if separation < 4000:
        raise ValueError("first open did not produce a distinct General page")
    for step, frame, expected in (("back 1", back, root), ("open 2", general2, general),
                                  ("back 2", back2, root)):
        changed = difference(frame, expected)
        print(f"{step}: {changed} changed pixels relative to reference (page difference {separation})")
        if changed > separation // 4:
            page = "Settings" if expected is root else "General"
            raise ValueError(f"{step}: page does not match the first {page} capture")
    icons = [frames[index][1] for index in (0, 2, 4)]
    print(f"Settings icon slots with detail (of 8): {icons}")
    if require_icons and min(icons) != 8:
        raise ValueError("one or more Settings icon slots still lack detail")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("settings", "general", "back", "general2", "back2"):
        parser.add_argument(name, type=Path)
    parser.add_argument("--require-icons", action="store_true", help="also reject blank Settings icon slots")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as folder:
        try:
            paths = (args.settings, args.general, args.back, args.general2, args.back2)
            frames = [capture(path, Path(folder) / f"{i}.bmp") for i, path in enumerate(paths)]
            check(frames, args.require_icons)
        except ValueError as error:
            parser.error(str(error))
