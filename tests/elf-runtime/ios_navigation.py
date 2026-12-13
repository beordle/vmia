"""Check five settled Settings captures from the 1280x720 Simulator viewer on macOS."""
import argparse
from dataclasses import dataclass
from datetime import time
from pathlib import Path
import re
import struct
import subprocess
import tempfile


SETTINGS = {"General": 235, "Accessibility": 279, "Apple Intelligence & Siri": 323,
            "Camera": 367, "Home Screen & App Library": 411, "Search": 455,
            "StandBy": 499, "Screen Time": 572}
GENERAL = {"About": 318, "Screen Capture": 362, "Local Capture": 406, "AutoFill & Passwords": 482,
           "Dictionary": 526, "Fonts": 570, "Keyboard": 614, "Language & Region": 658}

# In the reduced 26.1 installation Settings omits Camera, and General
# includes three privacy rows above Screen Capture.
SETTINGS_NO_CAMERA = {"General": 235, "Accessibility": 279, "Apple Intelligence & Siri": 323,
                      "Home Screen & App Library": 367, "Search": 411, "StandBy": 455,
                      "Screen Time": 528, "Passcode": 602}
GENERAL_PRIVACY = {"About": 318, "Health Data": 393, "In-App Web Browsing": 437, "Photo Library": 482,
                   "Screen Capture": 526, "Local Capture": 570, "AutoFill & Passwords": 646, "Dictionary": 691}
# One scroll in the reduced installation. About is behind the translucent
# navigation bar. Keep the already visible rows as controls in the same frame.
GENERAL_SCROLLED = {name: y - 263 for name, y in GENERAL_PRIVACY.items() if name != "About"}
GENERAL_SCROLLED.update({"Fonts": 473, "Keyboard": 518, "Language & Region": 563, "VPN & Device Management": 637})


@dataclass
class Frame:
    pixels: bytes
    page: str
    missing: list
    back_detail: bool
    search_visible: bool
    slots: tuple


def decode(png, bmp):
    # sips decodes the PNG without requiring a third-party image library.
    subprocess.run(["sips", "-s", "format", "bmp", png, "--out", bmp],
                   stdout=subprocess.DEVNULL, check=True)
    return bmp.read_bytes()


def capture(png, bmp):
    return measure(decode(png, bmp), png)


def viewer_patch(data, name):
    if len(data) < 54:
        raise ValueError(f"{name}: incomplete BMP")
    offset, _, width, height, planes, bits, compression = struct.unpack_from("<IIiiHHI", data, 10)
    if (data[:2] != b"BM" or (width, abs(height), planes, bits, compression) != (1280, 720, 1, 24, 0)
            or offset < 54 or len(data) < offset + 720 * 1280 * 3):
        raise ValueError(f"{name}: expected a 1280x720 viewer capture")

    def patch(x, y, w, h):
        rows = bytearray()
        for line in range(y, y + h):
            start = offset + ((line if height < 0 else 719 - line) * width + x) * 3
            rows.extend(data[start:start + 3 * w])
        return rows

    return patch


def back_chevron(patch):
    # English light-mode layout. Look for two thin strokes meeting on the
    # left. A scrolled row can be visible behind the translucent bar.
    region = patch(498, 28, 16, 16)[1::3]
    hits = [0, 0]
    for y in range(16):
        dark = [x for x, value in enumerate(region[y * 16:(y + 1) * 16]) if value < 120]
        if not dark or dark[-1] - dark[0] > 4:
            continue
        expected = 4 + abs(y - 7.5)
        if abs((dark[0] + dark[-1]) / 2 - expected) <= 2:
            hits[y // 8] += 1
    return min(hits) >= 6


def measure(data, name):
    patch = viewer_patch(data, name)

    def ink(*region):
        return sum(v < 120 for v in patch(*region)[1::3])

    def detail(*region):
        # Exclude rounded corners and ignore a few outliers in each channel.
        pixels = patch(*region)
        for channel in range(3):
            values = sorted(pixels[channel::3])
            if values[-12] - values[11] >= 40:
                return True
        return False

    # Page identity must be independent of icon loading. Use title and row
    # text locations in the default English light-mode layout.
    title = ink(488, 66, 126, 24)
    if title > 350 and ink(534, 224, 58, 22) > 60:
        compact = (ink(534, 488, 136, 22) < 30 and ink(534, 517, 136, 22) > 100
                   and ink(534, 591, 136, 22) > 100)
        page, slots = "Settings", SETTINGS_NO_CAMERA if compact else SETTINGS
    elif (ink(615, 28, 50, 18) > 90 and ink(534, 584, 210, 24) < 30
          and all(ink(534, y - 10, 210, 20) > 60 for y in GENERAL_SCROLLED.values())):
        page, slots = "General (scrolled)", GENERAL_SCROLLED
    elif title < 100 and ink(501, 154, 79, 20) > 150 and ink(534, 349, 122, 24) > 120:
        page, slots = "General", GENERAL
    elif (title < 100 and ink(501, 154, 79, 20) > 150 and ink(534, 382, 136, 22) > 120
          and ink(534, 426, 136, 22) > 120):
        page, slots = "General", GENERAL_PRIVACY
    elif (title < 100 and ink(620, 28, 40, 18) > 90 and ink(501, 92, 52, 18) > 75
          and ink(501, 135, 83, 19) > 120 and ink(501, 180, 91, 20) > 120):
        # About: centered title, Name, iOS Version and Model Name labels.
        page, slots = "About", {}
    else:
        page, slots = "unknown", {}
    missing = [label for label, center in slots.items() if not detail(502, center - 9, 18, 18)]
    # Keep the heading and the label column. Omit the header artwork, list
    # icons, status bar and search field, which can all update independently.
    pixels = patch(482, 65, 315, 25)[1::3] + patch(534, 154, 263, 481)[1::3]
    if sum(v > 225 for v in pixels) < len(pixels) * 0.8 or sum(v < 100 for v in pixels) < 500:
        page = "unknown"
    # Search can remain over General after the second push. Check the
    # label and both glyphs independently of the title and list identity.
    def search_ink(*region):
        return sum(v < 190 for v in patch(*region)[1::3])

    search = (search_ink(536, 670, 48, 13) >= 70 and search_ink(514, 670, 17, 14) >= 20
              and search_ink(750, 668, 15, 17) >= 25)
    return Frame(bytes(pixels), page, missing, back_chevron(patch), search, tuple(slots))


def difference(a, b):
    return sum(abs(x - y) > 32 for x, y in zip(a.pixels, b.pixels))


def check(frames, require_icons=False, require_back_button=False, after_swipe=None, after_about=None,
          scrolled_general=None, initial_settings=None):
    root, general, back, general2, back2 = frames
    separation = difference(root, general)
    failures = []

    if initial_settings is not None:
        # Use captures before the first tap. Coming back from General can
        # create a different row with an already populated image cache.
        initial = initial_settings
        if (initial.page != "Settings" or root.page != "Settings" or initial.slots != root.slots
                or difference(initial, root) > separation // 4):
            failures.append("initial: expected the same Settings layout as the settled frame")
        else:
            gained = [name for name in initial.missing if name not in root.missing]
            stale = [name for name in initial.missing if name in root.missing]
            lost = [name for name in root.missing if name not in initial.missing]
            print(f"before navigation: {len(initial.missing)} initially low-detail, "
                  f"{len(gained)} gained detail, {len(stale)} stayed low-detail, {len(lost)} lost detail")
            if gained:
                print(f"  gained detail: {', '.join(gained)}")
            if lost:
                failures.append(f"before navigation: lost detail in {', '.join(lost)}")

    def report_icons(step, frame):
        if frame.missing:
            print(f"  {step}: blank or low-detail icons: {', '.join(frame.missing)}")
            if require_icons and frame.page in ("Settings", "General (scrolled)"):
                count = 8 if frame.page == "Settings" else len(GENERAL_SCROLLED)
                failures.append(f"{step}: {len(frame.missing)}/{count} {frame.page} icons lack detail")
        else:
            count = "eleven" if frame.page == "General (scrolled)" else "eight"
            print(f"  {step}: all {count} icon slots have detail")

    for step, frame, page, reference in (("start", root, "Settings", root),
                                          ("open 1", general, "General", general),
                                          ("back 1", back, "Settings", root),
                                          ("open 2", general2, "General", general),
                                          ("back 2", back2, "Settings", root)):
        changed = difference(frame, reference)
        print(f"{step}: {frame.page}, {changed} changed text-area pixels")
        if frame.page != page or changed > separation // 4:
            failures.append(f"{step}: expected {page}, observed {frame.page} ({changed} pixels changed)")
            continue
        report_icons(step, frame)
        if page == "General" and not frame.back_detail:
            print("  back button area lacks detail")
            if require_back_button:
                failures.append(f"{step}: blank back button area")
    for number, opened, returned in ((1, general, back), (2, general2, back2)):
        if opened.page == "General" and opened.search_visible:
            print(f"open {number}: Search is visible over General")
            if returned.page == "General" and not returned.search_visible:
                print(f"back {number}: Search disappeared but General remained")
    if general.page == general2.page == "General" and general.missing and not general2.missing:
        print("open 2: all General icons have detail after reopening")
    if scrolled_general is not None:
        if scrolled_general.page != "General (scrolled)":
            failures.append("scroll: expected reduced General at the recorded scroll position")
        else:
            report_icons("scroll", scrolled_general)
    for number, recovery in (after_about or {}).items():
        failed = {1: back, 2: back2}[number]
        about, reopened, returned = recovery
        prefix = f"after About {number}"
        if failed.page != "General":
            failures.append(f"{prefix}: requires a separate failed tap on General")
        elif about.page != "About" or not about.back_detail:
            failures.append(f"{prefix}: expected About with a back button")
        elif (reopened.page != "General" or not reopened.back_detail
              or difference(reopened, general) > separation // 4):
            failures.append(f"{prefix}: expected General with a back button")
        elif returned.page != "Settings" or difference(returned, root) > separation // 4:
            failures.append(f"{prefix}: expected Settings")
        else:
            print(f"{prefix}: General has a back button and returned to Settings")
            report_icons(prefix, returned)
    if after_swipe is not None:
        # A subsequent swipe cannot turn a failed back button into a pass.
        changed = difference(after_swipe, root)
        print(f"after swipe: {after_swipe.page}, {changed} changed text-area pixels")
        if back2.page != "General":
            failures.append("swipe requires a separate failed tap capture on General")
        elif after_swipe.page != "Settings" or changed > separation // 4:
            failures.append(f"swipe: expected Settings, observed {after_swipe.page}")
        else:
            print("swipe restored Settings after the failed tap")
            report_icons("after swipe", after_swipe)
    if separation < 3000:
        failures.append("first open did not produce a distinct General page")
    if failures:
        raise ValueError("\n".join(failures))


class GeneralProxy:
    """Associate bridge descriptions with a specific General proxy, not the topmost item."""

    def __init__(self):
        self.reset()

    def reset(self):
        self.source = None
        self.session = self.target = None
        self.flags = []
        self.previous = self.change_ms = None
        self.initializing = self.pending = self.setup = None
        self.handoff = ""

    @staticmethod
    def compare_setup(setup, at, description):
        start, initial, created_at = setup
        address = r"(0x[0-9a-fA-F]+)"
        pattern = (r"style=navigator (leftItemsSupplementBackButton )?largeTitleDisplayMode=never "
                   rf"standardAppearance={address} scrollEdgeAppearance={address} "
                   rf"compactAppearance={address} compactScrollEdgeAppearance={address}")
        before, after = re.fullmatch(pattern, initial), re.fullmatch(pattern, description)
        if not before or not after or at <= created_at:
            return ""
        changed = sum(int(before[i], 16) != int(after[i], 16) for i in range(2, 6))
        elapsed = (micros(at) - micros(start)) / 1000
        flags = ["listed" if match[1] else "unlisted" for match in (before, after)]
        return (f", across proxy creation: {flags[0]} -> {flags[1]}, {elapsed:.3f} ms, "
                f"{changed}/4 appearance addresses changed")

    def update(self, message, at):
        address = r"(0x[0-9a-fA-F]+)"
        if message.startswith("Initializing PSGGeneralController."):
            self.reset()
            self.initializing = at
        source = re.match(r"Copying toolbarItems from <PSGGeneralController 0x[0-9a-fA-F]+: navItem "
                          rf"<UINavigationItem: {address}>", message)
        if source:
            if self.source is not None:
                self.reset()
            self.source = int(source[1], 16)
        created = re.match(rf"Created UINavigationItemProxySession ObjectIdentifier\({address}\) "
                           rf"\(from: ObjectIdentifier\({address}\), to: ObjectIdentifier\({address}\)\)", message)
        if created and int(created[2], 16) == self.source:
            self.session, self.target = int(created[1], 16), int(created[3], 16)
            self.flags.clear()
            self.previous = self.change_ms = None
            self.setup = None
            self.handoff = ""
            if self.pending and self.pending[0] == self.target and self.pending[1] < at:
                self.setup = (*self.pending[1:], at)
            self.initializing = self.pending = None
        ended = re.match(rf"Teardown UINavigationItemProxySession ObjectIdentifier\({address}\)", message)
        if ended and int(ended[1], 16) == self.session:
            self.reset()
        item = re.match(rf"Update Navigation Item for <UINavigationItem: {address}> title='General' (.*)", message)
        # The hosting controller can reuse the same item on the next push.
        # Only pair observations inside this initialization and across its own proxy.
        if item and self.initializing is not None:
            self.pending = (int(item[1], 16), at, item[2]) if at > self.initializing else None
        # An interrupted description may end before the flag would be printed.
        if not item or int(item[1], 16) != self.target:
            return
        if self.setup:
            self.handoff = self.compare_setup(self.setup, at, item[2])
            self.setup = None
        if "largeTitleDisplayMode=" not in item[2]:
            self.previous = None
            return
        flag = "listed" if "leftItemsSupplementBackButton" in item[2].split() else "unlisted"
        if not self.flags or self.flags[-1] != flag:
            self.change_ms = None
            if flag == "listed" and self.previous and self.flags[-1] == "unlisted":
                previous_at, previous_item = self.previous
                if (at > previous_at and re.search(r" compactScrollEdgeAppearance=0x[0-9a-fA-F]+$", previous_item)
                        and previous_item == item[2].replace("leftItemsSupplementBackButton ", "", 1)):
                    self.change_ms = (micros(at) - micros(previous_at)) / 1000
            self.flags.append(flag)
        self.previous = at, item[2]

    def describe(self):
        if not self.flags:
            return ""
        timing = (f", descriptions differ only by flag ({self.change_ms:.3f} ms apart)"
                  if self.change_ms is not None else "")
        return (f", General proxy {self.session:#x} to {self.target:#x}{self.handoff}{timing}, "
                f"leftItemsSupplementBackButton {' -> '.join(self.flags)}")


def micros(t):
    return ((t.hour * 60 + t.minute) * 60 + t.second) * 1000000 + t.microsecond


def touch_description(events):
    """Only report one complete contact. The system region is not a UIKit control."""
    if len(events) != 3:
        return ""
    (pid, down, first), (other, entered, region), (last, up, final) = events
    contact = re.match(r"contact (\d+) presence: touching\b", first)
    hit = re.match(r"Touch entered \(insideExclusive\) <BKSHitTestRegion: (0x[0-9a-fA-F]+);", region)
    if not (pid == other == last and down <= entered <= up and contact and hit
            and re.match(rf"contact {contact[1]} presence: none\b", final)):
        return ""

    return f", backboardd[{pid}] contact {(micros(up) - micros(down)) / 1000:.3f} ms in region {hit[1]}"


def dispatch_policy(records):
    """Keep the system gesture state change separate from the two window deliveries."""
    kinds = [kind for _, kind in records]
    if kinds not in (["allow", "window"] * 2, ["allow", "window"] * 2 + ["gesture"]):
        return ""
    if any(a[0] > b[0] for a, b in zip(records, records[1:])):
        return ""
    suffix = ", then a suppressed gesture state change" if kinds[-1] == "gesture" else ""
    return ", UIKit allowed both dispatches" + suffix


def general_dispatch(lines, start, end):
    """Trace one isolated tap in a same-day interval, excluding the next action."""
    begin, stop = time.fromisoformat(start), time.fromisoformat(end)
    if begin >= stop:
        raise ValueError("tap interval must end later on the same day")
    record = re.compile(r"(\d{4}-\d\d-\d\d) (\d\d:\d\d:\d\d\.\d+)[+-]\d+ (Preferences|backboardd)\[(\d+):\d+\] "
                        r"\[(Navigation|EventDispatch|View Controller Bridge|TouchEvents)\] (.*)")
    day = active = None
    appeared = first_dispatch = None
    proxies = {}
    windows = []
    policy = []
    touch = []
    selection = ""
    state = "no exit callback observed"
    for line in lines:
        if "Preferences[" not in line and "[TouchEvents]" not in line:
            continue
        match = record.search(line)
        if not match:
            continue
        date, stamp, process, pid, category, message = match.groups()
        at = time.fromisoformat(stamp)
        if process == "backboardd" and not (begin <= at < stop and category == "TouchEvents"):
            continue
        if day and day != date:
            raise ValueError("expected one day of Preferences events")
        day = date
        if at >= stop:
            continue
        if process == "backboardd":
            if message.startswith(("contact ", "Touch entered ")):
                touch.append((pid, at, message))
        elif category == "View Controller Bridge" and at < begin:
            if pid not in proxies:
                proxies[pid] = GeneralProxy()
            proxies[pid].update(message, at)
        elif category == "Navigation" and message.startswith("PSGGeneralController: "):
            if "viewDidAppear:" in message:
                if at >= begin:
                    raise ValueError("General appeared during the tap interval")
                window = re.search(r"window of viewIfLoaded: <UIWindow: (0x[0-9a-fA-F]+);", message)
                active = (pid, window[1]) if window else None
                appeared = at
            elif "viewWillDisappear:" in message or "viewDidDisappear:" in message:
                if at < begin:
                    active = None
                elif not active or pid != active[0] or len(windows) != 2:
                    raise ValueError("cannot attribute General exit to this tap")
                elif "viewDidDisappear:" in message:
                    state = "exit completed"
                    if "navigationController: (null)" in message:
                        state += ", navigation controller detached"
                    elif "navigationController: <" in message:
                        state += ", navigation controller still attached"
                else:
                    state = "exit started"
        elif (category == "Navigation" and at >= begin and active and pid == active[0] and len(windows) == 2
              and "selectionWillChangeFrom:to:)): 'Optional(general)' → 'nil'" in message):
            selection = ", selection will clear"
        elif at >= begin and category == "EventDispatch":
            if active and pid == active[0] and message.startswith("Evaluating dispatch of UIEvent:"):
                flags = re.search(r"; type: 0; subtype: 0; backing type: 11; shouldSend: ([01]); "
                                  r"ignoreInteractionEvents: ([01]), systemGestureStateChange: ([01])"
                                  r"(?=\s|$|\d{4}-\d\d-\d\d )", message)
                # Another timestamp can immediately follow a complete record.
                kind = {("1", "0", "0"): "allow", ("0", "0", "1"): "gesture"}.get(
                    flags.groups() if flags else None, "unknown")
                policy.append((at, kind))
            target = re.match(r"Sending UIEvent type: 0; subtype: 0; to window: <UIWindow: (0x[0-9a-fA-F]+)>", message)
            if target:
                if not windows:
                    first_dispatch = at
                elif at < first_dispatch:
                    raise ValueError("out-of-order window dispatches")
                windows.append((pid, target[1]))
                policy.append((at, "window"))
    if not active or windows != [active, active]:
        raise ValueError("expected exactly two dispatches to the visible General window")
    proxy = proxies.get(active[0])
    elapsed = (micros(first_dispatch) - micros(appeared)) / 1000000
    return (f"Preferences[{active[0]}] window {active[1]}: two dispatches, {state}{selection}"
            + f", first dispatch {elapsed:.3f} s after viewDidAppear"
            + dispatch_policy(policy)
            + touch_description(touch)
            + (proxy.describe() if proxy else ""))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("settings", "general", "back", "general2", "back2"):
        parser.add_argument(name, type=Path)
    parser.add_argument("--require-icons", action="store_true", help="reject blank Settings or scrolled General icon slots")
    parser.add_argument("--initial-settings", type=Path,
                        help="compare first visible Settings rows to the settled frame before the first tap")
    parser.add_argument("--scrolled-general", type=Path, help="check an additional reduced General frame scrolled 263 px")
    parser.add_argument("--require-back-button", action="store_true", help="also reject blank back button areas")
    parser.add_argument("--after-swipe", type=Path,
                        help="optional separate capture after a failed second tap and a left-edge swipe")
    parser.add_argument("--after-about", nargs=4, action="append", default=[],
                        metavar=("ROUND", "ABOUT", "GENERAL", "SETTINGS"),
                        help="verify a separate recovery via About after failed tap 1 or 2")
    parser.add_argument("--dispatch", nargs=3, action="append", default=[], metavar=("LOG", "START", "END"),
                        help="diagnose one General tap in [START, END) using Preferences logs and HH:MM:SS times")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as folder:
        try:
            for log, start, end in args.dispatch:
                with Path(log).open(errors="replace") as lines:
                    print(f"{start} to {end}: {general_dispatch(lines, start, end)}")
            paths = (args.settings, args.general, args.back, args.general2, args.back2)
            frames = [capture(path, Path(folder) / f"{i}.bmp") for i, path in enumerate(paths)]
            swiped = capture(args.after_swipe, Path(folder) / "swipe.bmp") if args.after_swipe else None
            recoveries = {}
            for number, *files in args.after_about:
                if number not in ("1", "2") or int(number) in recoveries:
                    parser.error("--after-about expects round 1 or 2 once each")
                recoveries[int(number)] = [capture(Path(path), Path(folder) / "recovery.bmp") for path in files]
            scrolled = capture(args.scrolled_general, Path(folder) / "scroll.bmp") if args.scrolled_general else None
            initial = capture(args.initial_settings, Path(folder) / "initial.bmp") if args.initial_settings else None
            check(frames, args.require_icons, args.require_back_button, swiped, recoveries, scrolled, initial)
        except (OSError, ValueError) as error:
            parser.error(str(error))
