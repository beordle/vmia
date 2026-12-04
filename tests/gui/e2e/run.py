#!/usr/bin/env python3
"""Run desktop regressions against a signed VMIA binary on a logged-in Mac."""
import argparse
import contextlib
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import tempfile
import threading
import time

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]
DESKTOP_TITLE = "VMIA GTK Desktop Check"
CHROMIUM_TITLE = "VMIA Resize Check"
FOLDER = "VMIA Nested Folder #1"
CASES = ("roundtrip", "resize", "displays", "menu", "close", "clipboard")


@contextlib.contextmanager
def resize_page():
    page = b"""<!doctype html><meta charset=utf-8><title>Resize fixture</title>
    <body style="background:#eaf5ff;font:24px system-ui">
    <h1>VMIA Resize Check</h1><p id="size"></p>
    <div id="tiles" style="display:grid;grid-template-columns:repeat(auto-fit,minmax(78px,1fr));gap:8px"></div>
    <script>
    for(let i=0;i<98;i++){const tile=document.createElement('div');
        tile.style='height:28px;border:1px solid #8da8c5;border-radius:6px;background:#f6fbff';tiles.append(tile);}
    function report(){size.textContent=innerWidth+' x '+innerHeight;
        document.title='VMIA Resize Check '+innerWidth+'x'+innerHeight;}
    addEventListener('resize',report);report();
    </script>"""

    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            if self.path != "/resize":
                self.send_error(404)
                return
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(page)))
            self.end_headers()
            self.wfile.write(page)

        def log_message(self, *args):
            pass

    with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server:
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        try:
            yield f"http://127.0.0.1:{server.server_port}/resize"
        finally:
            server.shutdown()
            thread.join()


def wait_for(check, message, timeout=20):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if (result := check()):
            return result
        time.sleep(0.15)
    raise RuntimeError(message)


def manifest(root):
    result = {}
    for entry in root.rglob("*"):
        rel = entry.relative_to(root).as_posix()
        if entry.is_symlink():
            raise RuntimeError(f"Unexpected symlink: {entry}")
        if entry.is_dir():
            result[rel] = "directory"
        elif entry.is_file():
            with entry.open("rb") as data:
                result[rel] = hashlib.file_digest(data, "sha256").hexdigest()
        else:
            raise RuntimeError(f"Unexpected entry: {entry}")
    return result


def fixture(root):
    for child in ("sub/deep", "sub/empty", "empty"):
        (root / child).mkdir(parents=True, exist_ok=True)
    (root / "note.txt").write_text("VMIA directory check\n")
    (root / ".hidden").write_text("hidden file\n")
    (root / "sub/deep/名称 #%.bin").write_bytes(bytes(range(256)))
    (root / "sub/deep" / "empty.bin").touch()
    for i in range(256):
        (root / "sub/deep" / f"payload-{i:03}.bin").write_bytes(bytes([i]) * (128 * 1024))


class Suite:
    def __init__(self, args, work):
        self.args = args
        self.work = work
        self.home = work / "guest"
        self.home.mkdir()
        self.driver = work / "desktop"
        self.env = {**os.environ, "VMIA_NO_XWAYLAND": "1", "VMIA_RESIZE_TRACE": "1"}
        self.vmia = [str(args.vmia.resolve()), "run", "--rm", "-v", f"{self.home}:/root"]
        self.failures = []

    def prepare(self, needs_gtk):
        subprocess.run(["codesign", "--verify", "--strict", str(self.args.vmia.resolve())], check=True)
        subprocess.run(["swiftc", str(HERE / "desktop.swift"), "-o", self.driver], check=True)
        if not needs_gtk:
            return
        if self.args.gtk_fixture:
            shutil.copy2(self.args.gtk_fixture, self.home / "gtk-fixture")
            return
        shutil.copy2(HERE / "gtk_fixture.c", self.home)
        subprocess.run([
            *self.vmia, "--fakeroot", self.args.image, "/bin/sh", "-ec",
            "apk add --no-progress build-base pkgconf gtk+3.0-dev; "
            "cc -Wall -Wextra -Werror /root/gtk_fixture.c $(pkg-config --cflags --libs gtk+-3.0) -o /root/gtk-fixture",
        ], env=self.env, timeout=360, check=True)

    def desktop(self, action, process=None, title=None, *arguments, check=True):
        command = [self.driver, action]
        if process:
            command.extend([str(process.pid), title, *map(str, arguments)])
        return subprocess.run(command, text=True, capture_output=True, timeout=12, check=check)

    def inspect(self, process, title):
        result = self.desktop("inspect", process, title, check=False)
        if result.returncode:
            return None
        width, height, screen, name = result.stdout.strip().split(" ", 3)
        return int(width), int(height), int(screen), name

    def action(self, action, process, title, *arguments):
        for _ in range(8):
            result = self.desktop(action, process, title, *arguments, check=False)
            if not result.stderr.strip().startswith(("Pointer in use", "Pointer moved before", "Pointer moved while arranging",
                                                       "Pointer moved or VMIA did not activate",
                                                       "Finder did not copy the selected test folder")):
                break
        if result.returncode:
            raise RuntimeError(result.stderr.strip() or f"Failed to {action}")
        return result.stdout

    @contextlib.contextmanager
    def gui(self, name, command):
        log = self.work / f"{name}.log"
        command_line = [*self.vmia, "--gui", "-e", "GDK_BACKEND=wayland"]
        if self.args.perf:
            command_line[1:1] = ["perf", "-o", self.work / f"{name}.perf.jsonl"]
        if name != "chromium" or self.args.resize_wire_debug:
            command_line += ["-e", "WAYLAND_DEBUG=client"]
        with log.open("wb") as stream:
            process = subprocess.Popen([*command_line, self.args.image, *command],
                                       env=self.env, stdout=stream, stderr=stream,
                                       stdin=subprocess.DEVNULL, start_new_session=True)
            try:
                yield process, log
            finally:
                if process.poll() is None:
                    os.killpg(process.pid, signal.SIGTERM)
                    try:
                        process.wait(timeout=8)
                    except subprocess.TimeoutExpired:
                        os.killpg(process.pid, signal.SIGKILL)
                        process.wait()

    def window(self, process, title, timeout=50):
        def ready():
            if process.poll() is not None:
                raise RuntimeError(f"{title} exited before opening; see logs in {self.work}")
            return self.inspect(process, title)
        return wait_for(ready, f"Window did not open: {title}", timeout)

    def check(self, name, verify):
        if name not in self.args.cases:
            return
        try:
            verify()
            print(f"PASS {name}", flush=True)
        except (RuntimeError, AssertionError, subprocess.SubprocessError, OSError) as error:
            self.failures.append(name)
            print(f"FAIL {name}: {error}", flush=True)

    def gtk(self):
        original = self.home / FOLDER
        finder = self.work / f"VMIA Roundtrip {self.work.name[-6:]}"
        if "roundtrip" in self.args.cases:
            fixture(original)
            finder.mkdir()
        else:
            original.mkdir()
        expected = manifest(original)
        command = ["/bin/sh", "-ec", 'cp -R "/root/$1" /tmp; exec /root/gtk-fixture "/tmp/$1"', "gtk", FOLDER]
        with self.gui("gtk", command) as (process, log):
            self.window(process, DESKTOP_TITLE)

            def roundtrip():
                subprocess.run(["open", "-a", "Finder", finder], check=True)
                time.sleep(1)
                self.action("export", process, DESKTOP_TITLE, finder.name, FOLDER)
                target = finder / FOLDER
                wait_for(target.is_dir, "Finder did not receive the directory")
                assert manifest(target) == expected, "Finder directory or contents differ"
                self.action("return", process, DESKTOP_TITLE, finder.name, FOLDER)
                wait_for(lambda: "gui-check: return 1" in log.read_text(errors="replace"),
                         "GTK did not receive the returned folder")
                assert manifest(self.home / "returned") == expected, "Returned directory or contents differ"
                assert manifest(original) == expected, "Original fixture changed"
                assert "dnd_finished" in log.read_text(errors="replace"), "No Wayland export completion"

            def displays():
                if int(self.desktop("screens").stdout) < 2:
                    raise RuntimeError("Two connected displays required")
                first = self.inspect(process, DESKTOP_TITLE)[2]
                offset = log.stat().st_size
                self.action("cross", process, DESKTOP_TITLE)
                def moved():
                    window = self.inspect(process, DESKTOP_TITLE)
                    return window and window[2] >= 0 and window[2] != first
                wait_for(moved, "GTK window did not cross to the second display")
                def output_changed():
                    with log.open() as stream:
                        stream.seek(offset)
                        events = stream.read()
                    return ".enter(wl_output#" in events and ".leave(wl_output#" in events
                wait_for(output_changed, "GTK did not receive both output enter and leave")

            def menu():
                self.action("menu", process, DESKTOP_TITLE)
                wait_for(lambda: re.search(r"xdg_popup#\d+\.configure", log.read_text(errors="replace")),
                         "No GTK popup configure")
                self.action("menu-item", process, DESKTOP_TITLE)
                wait_for(lambda: "gui-check: menu activated" in log.read_text(errors="replace"),
                         "Popup menu item did not activate")

            def close():
                def confirm(which):
                    self.action("close", process, DESKTOP_TITLE)
                    self.window(process, "VMIA Save Changes")
                    assert self.inspect(process, DESKTOP_TITLE), "Parent closed before the save decision"
                    self.action(which, process, "VMIA Save Changes")
                confirm("cancel-save")
                wait_for(lambda: "gui-check: close cancelled" in log.read_text(errors="replace"),
                         "GTK did not cancel close")
                assert self.inspect(process, DESKTOP_TITLE) and not (self.home / "saved").exists()
                confirm("save")
                assert process.wait(timeout=15) == 0, "GTK did not close cleanly after saving"
                assert (self.home / "saved").read_text() == "saved\n", "Save was not committed"

            for name, verify in (("roundtrip", roundtrip), ("displays", displays), ("menu", menu), ("close", close)):
                self.check(name, verify)

    def resize(self):
        command = [self.args.chromium, "--ozone-platform=wayland", "--window-size=760,570",
                   "--disable-background-networking", *self.args.chromium_arg]
        with resize_page() as url, self.gui("chromium", [*command, url]) as (process, log):
            for trial in range(self.args.resize_trials):
                for attempt in range(4):
                    before = self.window(process, CHROMIUM_TITLE, 70)
                    offset = log.stat().st_size
                    perf_log = self.work / "chromium.perf.jsonl"
                    perf_offset = perf_log.stat().st_size if self.args.perf else 0
                    try:
                        self.action("resize", process, CHROMIUM_TITLE, "18", "1" if trial % 2 == 0 else "-1",
                                    "corner" if self.args.resize_corner else "horizontal",
                                    "live" if self.args.resize_live else "")
                        break
                    except RuntimeError as error:
                        if not str(error).startswith(("Pointer moved", "Pointer in use")) or attempt == 3:
                            raise
                        time.sleep(0.6)
                parts = wait_for(lambda: resize_timings(log, offset),
                                 "The final resize did not cover the window in Core Animation")
                def updated_viewport():
                    info = self.inspect(process, CHROMIUM_TITLE)
                    if info and info[:2] != before[:2] and info[3] != before[3]:
                        return info

                after = wait_for(updated_viewport, "Chromium viewport did not resize")
                if self.args.resize_corner:
                    assert after[0] != before[0] and after[1] != before[1], "Corner drag did not resize both axes"
                with log.open("rb") as stream:
                    stream.seek(offset)
                    gesture = stream.read().decode(errors="replace")
                drag_events = list(re.finditer(r"stage=drag .*?uncovered_pt2=(\d+)", gesture))
                assert len(drag_events) >= 2, "Resize drag was not recorded"
                peak_uncovered = max(int(event[1]) for event in drag_events)
                if self.args.resize_live:
                    assert peak_uncovered == 0, "The resize exposed an unpainted part of the app window"
                previews = set(re.findall(r"stage=configure .*?serial=(\d+) live=1 ", gesture))
                final = list(re.finditer(r"stage=configure .* live=0 .*", gesture))[-1]
                superseded = re.search(r"supersedes=(\d+)", final[0])
                live_frames = previews.intersection(re.findall(r"stage=layer_submit .*?serial=(\d+)", gesture[:final.start()]))
                if self.args.resize_live:
                    assert live_frames, "No resize frame was submitted before mouse-up"
                if self.args.perf:
                    serial = int(re.search(r"serial=(\d+)", final[0])[1])
                    wait_for(lambda: perf_resize_recorded(perf_log, perf_offset, serial),
                             "VMIA perf did not record the complete final resize")
                queue = f", older resize in flight at release {superseded[1] != '0'}" if superseded else ""
                print(f"Chromium resize {trial + 1}: " +
                      ", ".join(f"{key} {val / 1000:.1f} ms" for key, val in parts.items()) +
                      f", {len(live_frames)} frames before release from {len(previews)} live configures, "
                      f"max uncovered while dragging {peak_uncovered} pt²{queue}", flush=True)
                time.sleep(0.5)

    def clipboard(self):
        finder = self.work / f"VMIA Paste Source {self.work.name[-6:]}"
        copied = finder / FOLDER
        fixture(copied)
        expected = manifest(copied)
        destination = self.home / "Paste Destination"
        destination.mkdir()
        command = ["/bin/sh", "-ec",
                   'if ! command -v thunar >/dev/null; then apk add --no-progress thunar; fi; '
                   'export GIO_USE_VFS=local DBUS_SESSION_BUS_ADDRESS=disabled:; exec thunar "$1"',
                   "manager", f"/root/{destination.name}"]
        with self.gui("thunar", command) as (process, log):
            self.window(process, destination.name, 180)
            subprocess.run(["open", "-a", "Finder", finder], check=True)
            time.sleep(1)
            self.action("finder-copy", process, destination.name, finder.name, FOLDER)
            self.action("paste", process, destination.name)
            target = destination / FOLDER
            wait_for(lambda: target.is_dir() and manifest(target) == expected,
                     "Thunar did not paste the complete Finder folder", 50)
            assert manifest(copied) == expected, "Finder original was modified"
            events = log.read_text(errors="replace")
            assert re.search(r'\.receive\("x-special/gnome-copied-files",', events), "Thunar did not request the file clipboard"
            assert re.search(r"wl_keyboard#\d+\.key\(\d+, \d+, 47, 0\)", events), "Paste key was never released"
            assert 'set_title("Confirm to replace files")' not in events, "One paste triggered a second copy"


def perf_resize_recorded(log, offset, serial):
    stages = set()
    with log.open("rb") as stream:
        stream.seek(offset)
        for line in stream:
            if b'"event":"resize"' not in line or not line.endswith(b"\n"):
                continue
            event = json.loads(line)
            if event["serial"] == serial:
                stages.add(event["stage"])
    return {"configure", "ack", "commit", "copy", "layer_submit"} <= stages


def resize_timings(log, offset):
    with log.open("rb") as stream:
        stream.seek(offset)
        content = stream.read().decode(errors="replace")
    configs = list(re.finditer(r"stage=configure window=(\d+) serial=(\d+) live=0 .*queued_us=(\d+) stamp_us=(\d+)", content))
    if not configs:
        return None
    window, serial, queued, sent = map(int, configs[-1].groups())
    match = rf"window={window} serial={serial} "
    shown = re.search(rf"stage=layer_submit {match}commit_us=(\d+) stamp_us=(\d+) uncovered_pt2=0", content)
    ack = re.search(rf"stage=ack {match}stamp_us=(\d+)", content)
    if not shown or not ack:
        return None
    commit, submitted = map(int, shown.groups())
    copied = re.search(rf"stage=copy {match}commit_us={commit} started_us=(\d+) stamp_us=(\d+)", content)
    if not copied:
        return None
    start_copy, end_copy = map(int, copied.groups())
    parts = {
        "release-to-submit": submitted - queued,
        "host queue": sent - queued,
        "configure-to-ack": int(ack[1]) - sent,
        "ack-to-buffer": commit - int(ack[1]),
        "buffer-to-copy": start_copy - commit,
        "copy": end_copy - start_copy,
        "Cocoa submission": submitted - end_copy,
    }
    received = re.search(rf"\[\s*([\d.]+)\].*xdg_surface#\d+\.configure\({serial}\)", content)
    replied = re.search(rf"\[\s*([\d.]+)\].*xdg_surface#\d+\.ack_configure\({serial}\)", content)
    if received and replied:
        guest = round((float(replied[1]) - float(received[1])) * 1000)
        if 0 <= guest <= parts["configure-to-ack"]:
            parts["inside Chromium (receive-to-ack)"] = guest
            parts["before dispatch and after reply"] = parts["configure-to-ack"] - guest
    return parts


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vmia", type=Path, default=REPO / "dist/vmia-desktop")
    parser.add_argument("--image", default="alpine-chromium", help="Alpine ARM64 image with GTK 3 and Chromium")
    parser.add_argument("--chromium", default="/usr/local/bin/vmia-chromium", help="Chromium executable inside the guest")
    parser.add_argument("--chromium-arg", action="append", default=[], help="Extra flag for the Chromium test")
    parser.add_argument("--resize-trials", type=int, default=1, help="Number of successive Chromium resize gestures")
    parser.add_argument("--resize-wire-debug", action="store_true", help="Also log Chromium's Wayland messages")
    parser.add_argument("--resize-corner", action="store_true", help="Drag the bottom-right corner on both axes")
    parser.add_argument("--resize-live", action="store_true", help="Check that the single Cocoa window resizes before mouse-up")
    parser.add_argument("--perf", action="store_true", help="Record a VMIA perf timeline for each GUI session")
    parser.add_argument("--gtk-fixture", type=Path, help="Use an already compiled Alpine GTK fixture")
    parser.add_argument("--work", type=Path, help="Create this directory and preserve logs and test files here")
    parser.add_argument("cases", nargs="*", metavar="CASE", help=", ".join(CASES))
    args = parser.parse_args()
    if args.resize_trials < 1:
        parser.error("--resize-trials must be positive")
    if not args.cases:
        args.cases = CASES
    elif unknown := sorted(set(args.cases) - set(CASES)):
        parser.error("unknown cases: " + ", ".join(unknown))
    if args.work:
        work = args.work.resolve()
        work.mkdir()
    else:
        work = Path(tempfile.mkdtemp(prefix="vmia-gui-e2e-")).resolve()
    print(f"Desktop regression artifacts: {work}", flush=True)
    suite = Suite(args, work)
    needs_gtk = bool({"roundtrip", "displays", "menu", "close"}.intersection(args.cases))
    suite.prepare(needs_gtk)
    if needs_gtk:
        suite.gtk()
    suite.check("resize", suite.resize)
    suite.check("clipboard", suite.clipboard)
    return bool(suite.failures)


if __name__ == "__main__":
    raise SystemExit(main())
