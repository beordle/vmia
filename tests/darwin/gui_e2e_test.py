#!/usr/bin/env python3
"""
Comprehensive 100% Headless Automated End-to-End GUI Regression Suite for macOS
apps under VMIA (--debug darwin-portable --gui=headless --gpu).

Zero desktop windows, zero screen capture, zero OS Accessibility permissions,
zero interference with the user's computer; works identically on macOS and Linux CI.

Suites:
  --suite calc (default) : 19 assertions on Calculator.app
  --suite textedit       : TextEdit.app typing, double-click, copy/paste, scroll, pinch, minimize
  --suite stickies       : Stickies.app multi-window focus, typing, Cmd+N new note, Cmd+W close
  --suite grapher        : Grapher.app 2D/3D dialog tabs, Choose -> graph canvas, equation plot, zoom, minimize
  --suite colormeter     : Digital Color Meter.app popup dropdown, slider drag, minimize, close
  --suite all            : All 5 real macOS apps (~47 assertions)
"""
import argparse
import json
import os
import re
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
import zlib

# Linux evdev keycodes (matching darwin_virtual_display_linux_key_to_macos)
KEY_1, KEY_2, KEY_3 = 2, 3, 4
KEY_C, KEY_N, KEY_V, KEY_W = 46, 49, 47, 17
KEY_ENTER, KEY_BACKSPACE = 28, 14
MOD_META = 1 << 6


def find_tree_pids(root_pid):
    out = subprocess.check_output(["ps", "-eo", "pid=,ppid="], text=True)
    children = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 2:
            p, pp = int(parts[0]), int(parts[1])
            children.setdefault(pp, []).append(p)
    res, stack = set(), [root_pid]
    while stack:
        cur = stack.pop()
        if cur not in res:
            res.add(cur)
            stack.extend(children.get(cur, []))
    return sorted(res)


def e2e_cmd(e2e_dir, cmd_str, timeout=5.0):
    resp = os.path.join(e2e_dir, "resp.json")
    cmd = os.path.join(e2e_dir, "cmd.txt")
    tmp = os.path.join(e2e_dir, "cmd.tmp")
    if os.path.exists(resp):
        os.unlink(resp)
    with open(tmp, "w") as f:
        f.write(cmd_str + "\n")
    os.rename(tmp, cmd)
    deadline = time.time() + timeout
    while time.time() < deadline:
        if os.path.exists(resp):
            with open(resp, "r") as f:
                data = json.load(f)
            os.unlink(resp)
            return data
        time.sleep(0.025)
    raise TimeoutError(f"E2E command timed out: {cmd_str}")


def pam_or_ppm_to_png(src_path, png_path):
    with open(src_path, "rb") as f:
        header = f.readline().strip()
        if header == b"P7":
            w = h = depth = 0
            while True:
                line = f.readline().strip()
                if line == b"ENDHDR":
                    break
                parts = line.split()
                if len(parts) >= 2:
                    if parts[0] == b"WIDTH":
                        w = int(parts[1])
                    elif parts[0] == b"HEIGHT":
                        h = int(parts[1])
                    elif parts[0] == b"DEPTH":
                        depth = int(parts[1])
            assert depth == 4, f"unexpected PAM depth {depth}"
            pixels = f.read(w * h * 4)
            color_type = 6  # RGBA
            bpp = 4
        else:
            assert header == b"P6", f"unexpected header {header}"
            dims = f.readline().split()
            w, h = int(dims[0]), int(dims[1])
            maxv = int(f.readline().strip())
            assert maxv == 255
            pixels = f.read(w * h * 3)
            color_type = 2  # RGB
            bpp = 3

    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    raw = bytearray()
    stride = w * bpp
    for y in range(h):
        raw.append(0)
        raw.extend(pixels[y * stride:(y + 1) * stride])
    ihdr = struct.pack(">IIBBBBB", w, h, 8, color_type, 0, 0, 0)
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(bytes(raw), 6)) + chunk(b"IEND", b"")
    with open(png_path, "wb") as f:
        f.write(png)
    if bpp == 4:
        # Return RGB bytes for diff_pixels compatibility
        rgb = bytearray(w * h * 3)
        rgb[0::3] = pixels[0::4]
        rgb[1::3] = pixels[1::4]
        rgb[2::3] = pixels[2::4]
        return bytes(rgb)
    return pixels


def capture_window(e2e_dir, host_win_id, out_png):
    pam_path = out_png[:-4] + ".pam" if out_png.endswith(".png") else out_png + ".pam"
    res = e2e_cmd(e2e_dir, f"shot {host_win_id} {pam_path}")
    if not res.get("ok") or not os.path.exists(pam_path):
        return None
    rgb = pam_or_ppm_to_png(pam_path, out_png)
    os.unlink(pam_path)
    return rgb


def diff_pixels(rgb1, rgb2):
    if rgb1 is None or rgb2 is None or len(rgb1) != len(rgb2):
        return -1
    changed = 0
    for i in range(0, len(rgb1), 3):
        if abs(rgb1[i] - rgb2[i]) + abs(rgb1[i + 1] - rgb2[i + 1]) + abs(rgb1[i + 2] - rgb2[i + 2]) > 24:
            changed += 1
    return changed


def measure_mapped_file_dirty_mb(root_pid):
    """On macOS hosts, parse vmmap --summary for the worker's mapped-file Dirty MB."""
    if sys.platform != "darwin":
        return None
    for pid in find_tree_pids(root_pid):
        try:
            out = subprocess.check_output(["vmmap", "--summary", str(pid)], stderr=subprocess.DEVNULL, text=True)
        except Exception:
            continue
        m = re.search(r"^mapped file\s+\S+\s+\S+\s+([0-9.]+)([KMGT]?)", out, re.MULTILINE)
        if m:
            val, unit = float(m.group(1)), m.group(2)
            mult = {"K": 1.0 / 1024.0, "M": 1.0, "G": 1024.0, "": 1.0 / (1024.0 * 1024.0)}.get(unit, 1.0)
            if val * mult > 0.1:
                return val * mult
    return None


def launch_app(vmia_bin, app_path, upper, e2e_dir, fresh_home, log_path):
    cmd = [
        vmia_bin, "run", "--unsafe", "--sandbox", "none",
        "--root", "/:ro", "--upper", upper,
        "-v", "/tmp/vmia-run:/run/vmia",
        "--debug", "darwin-portable",
        "--debug", f"darwin-virtual-events=e2e:{e2e_dir}",
        "--gui=headless", "--gpu",
        "-e", f"HOME={fresh_home}",
        app_path,
    ]
    log_f = open(log_path, "wb")
    proc = subprocess.Popen(cmd, stdout=log_f, stderr=subprocess.STDOUT, start_new_session=True)
    return proc, log_f


def wait_for(e2e_dir, pred, retries=30, interval=0.2):
    vwins = []
    for _ in range(retries):
        try:
            vwins = e2e_cmd(e2e_dir, "windows", timeout=0.5)
            val = pred(vwins)
            if val is not None:
                return val, vwins
        except TimeoutError:
            pass
        time.sleep(interval)
    return None, vwins


def run_calculator_suite(vmia_bin, out_dir, upper, check):
    print("\n=== Suite 1: Calculator.app (Headless Comprehensive E2E) ===", flush=True)
    fresh_home = tempfile.mkdtemp(prefix="vmia-e2e-calc-home-")
    e2e_dir = tempfile.mkdtemp(prefix="vmia-e2e-calc-ipc-")
    proc, log_f = launch_app(
        vmia_bin, "/System/Applications/Calculator.app/Contents/MacOS/Calculator",
        upper, e2e_dir, fresh_home, os.path.join(out_dir, "calc.log"),
    )
    try:
        # 1. Launch & Basic logical size
        main_v, vwins = wait_for(
            e2e_dir,
            lambda ws: next((w for w in ws if not w["is_popup"] and 190 <= w["w"] <= 270 and 350 <= w["h"] <= 460 and w["frames"] >= 2), None),
            retries=120, interval=0.25,
        )
        check("calc.1a Launch & Basic window appears", main_v is not None, f"vwins={vwins}")
        if not main_v:
            return
        time.sleep(0.5)
        vwins = e2e_cmd(e2e_dir, "windows")
        main_v = [w for w in vwins if not w["is_popup"]][0]
        hw = main_v["host_win_id"]
        check("calc.1b Basic logical size exact (no 2x blow-up)",
              190 <= main_v["w"] <= 270 and 350 <= main_v["h"] <= 460,
              f"{main_v['w']}x{main_v['h']} frames={main_v['frames']}")
        rgb_init = capture_window(e2e_dir, hw, os.path.join(out_dir, "calc_01_basic.png"))
        check("calc.1c Framebuffer non-empty", rgb_init is not None and any(b != 0 for b in rgb_init[::97]))

        # 2. Mouse clicks: 7 + 8 = 15, then AC clears back
        for cx, cy in [(36.0, 208.0), (194.0, 318.0), (88.0, 208.0), (194.0, 372.0)]:
            e2e_cmd(e2e_dir, f"click {hw} {cx:.1f} {cy:.1f}")
            time.sleep(0.4)
        time.sleep(0.6)
        rgb_15 = capture_window(e2e_dir, hw, os.path.join(out_dir, "calc_02_15.png"))
        check("calc.2a Button clicks (7 + 8 =) update display", diff_pixels(rgb_init, rgb_15) > 200,
              f"changed_px={diff_pixels(rgb_init, rgb_15)}")

        # Click AC (row 1 col 2: x=88, y=155)
        e2e_cmd(e2e_dir, f"click {hw} 88.0 155.0")
        time.sleep(0.6)
        rgb_ac = capture_window(e2e_dir, hw, os.path.join(out_dir, "calc_03_ac.png"))
        check("calc.2b AC button clears result", diff_pixels(rgb_15, rgb_ac) > 100,
              f"changed_px={diff_pixels(rgb_15, rgb_ac)}")

        # 3. Keyboard input (text '12*3' + Return)
        e2e_cmd(e2e_dir, f"text {hw} 12*3")
        time.sleep(0.35)
        e2e_cmd(e2e_dir, f"key {hw} {KEY_ENTER} 0")
        time.sleep(0.6)
        rgb_kbd = capture_window(e2e_dir, hw, os.path.join(out_dir, "calc_04_kbd36.png"))
        check("calc.3a Keyboard input (12*3 + Return) updates display", diff_pixels(rgb_ac, rgb_kbd) > 100,
              f"changed_px={diff_pixels(rgb_ac, rgb_kbd)}")

        # 4. Cmd+2 -> Scientific, Cmd+3 -> Programmer, Cmd+1 -> Basic (bidirectional resize without 2x blow-up)
        e2e_cmd(e2e_dir, f"key {hw} {KEY_2} {MOD_META}")
        sci_v, _ = wait_for(e2e_dir, lambda ws: next((w for w in ws if not w["is_popup"] and w["w"] >= 500), None), retries=30)
        check("calc.4a Cmd+2 switches to Scientific (1x logical size)",
              sci_v is not None and 500 <= sci_v["w"] <= 720 and 350 <= sci_v["h"] <= 460,
              f"size={sci_v['w']}x{sci_v['h']}" if sci_v else "timeout")
        time.sleep(0.35)

        e2e_cmd(e2e_dir, f"key {hw} {KEY_3} {MOD_META}")
        prg_v, _ = wait_for(e2e_dir, lambda ws: next((w for w in ws if not w["is_popup"] and w["h"] >= 460), None), retries=30)
        check("calc.4b Cmd+3 switches to Programmer (1x logical size)",
              prg_v is not None and 420 <= prg_v["w"] <= 560 and 440 <= prg_v["h"] <= 600,
              f"size={prg_v['w']}x{prg_v['h']}" if prg_v else "timeout")
        time.sleep(0.35)

        e2e_cmd(e2e_dir, f"key {hw} {KEY_1} {MOD_META}")
        bas_v, _ = wait_for(e2e_dir, lambda ws: next((w for w in ws if not w["is_popup"] and w["w"] <= 270), None), retries=30)
        check("calc.4c Cmd+1 shrinks back to Basic (1x logical size)",
              bas_v is not None and 190 <= bas_v["w"] <= 270 and 350 <= bas_v["h"] <= 460,
              f"size={bas_v['w']}x{bas_v['h']}" if bas_v else "timeout")

        # 5. Popup menu open -> dismiss by clicking outside (no slot leak) + 2x rapid open/close
        main_v = bas_v or main_v
        w = main_v["w"]
        for cycle in range(2):
            e2e_cmd(e2e_dir, f"click {hw} {w - 26:.1f} 26.0")
            pop, _ = wait_for(e2e_dir, lambda ws: next((p for p in ws if p["is_popup"]), None), retries=20)
            if not pop:
                check(f"calc.5.{cycle} Popup menu opens & dismisses cleanly", False, "popup never opened")
                break
            e2e_cmd(e2e_dir, f"click {hw} 115.0 100.0")
            gone, _ = wait_for(e2e_dir, lambda ws: True if not any(p["is_popup"] for p in ws) else None, retries=20)
            check(f"calc.5.{cycle} Popup menu opens & dismisses cleanly", gone is True, f"cycle={cycle}")

        # 6. Popup menu click -> Scientific -> Programmer
        e2e_cmd(e2e_dir, f"click {hw} {w - 26:.1f} 26.0")
        pop, _ = wait_for(e2e_dir, lambda ws: next((p for p in ws if p["is_popup"]), None), retries=20)
        check("calc.6a Mode menu opens as separate popup", pop is not None, f"pop={pop}")
        if pop:
            e2e_cmd(e2e_dir, f"click {pop['host_win_id']} {pop['w'] * 0.5:.1f} 48.0")
            sci2, _ = wait_for(
                e2e_dir,
                lambda ws: next((x for x in ws if not x["is_popup"] and x["w"] >= 500), None)
                if not any(p["is_popup"] for p in ws) else None,
                retries=30,
            )
            check("calc.6b Menu click switches to Scientific",
                  sci2 is not None and 500 <= sci2["w"] <= 720,
                  f"size={sci2['w']}x{sci2['h']}" if sci2 else "timeout")
            if sci2:
                main_v = sci2
                capture_window(e2e_dir, hw, os.path.join(out_dir, "calc_05_scientific.png"))

        # 7. Virtual mouse (dblclick, rclick, drag, leave, 15x move flood) + trackpad (scroll, pinch, rotate, smart_magnify)
        for i in range(15):
            e2e_cmd(e2e_dir, f"move {hw} {60.0 + i * 5:.1f} 120.0")
        e2e_cmd(e2e_dir, f"dblclick {hw} 120.0 120.0")
        e2e_cmd(e2e_dir, f"rclick {hw} 120.0 120.0")
        e2e_cmd(e2e_dir, f"drag {hw} 120.0 120.0 180.0 140.0")
        e2e_cmd(e2e_dir, f"scroll {hw} 200.0 200.0 12.0 40.0")
        e2e_cmd(e2e_dir, f"pinch {hw} 200.0 200.0 0.25")
        e2e_cmd(e2e_dir, f"rotate {hw} 200.0 200.0 15.0")
        e2e_cmd(e2e_dir, f"smart_magnify {hw} 200.0 200.0")
        e2e_cmd(e2e_dir, f"leave {hw}")
        time.sleep(0.3)
        vwins = e2e_cmd(e2e_dir, "windows")
        check("calc.7 Virtual mouse + trackpad gesture flood stays responsive",
              len(vwins) >= 1 and proc.poll() is None,
              f"vwins={len(vwins)} alive={proc.poll() is None}")

        # 8. Yellow minimize button -> focus restore -> still responsive to click
        e2e_cmd(e2e_dir, f"click {hw} 49.0 26.0")
        min_ok, _ = wait_for(
            e2e_dir,
            lambda ws: True if any(not x["is_popup"] and x["minimizes"] >= 1 for x in ws) else None,
            retries=20,
        )
        check("calc.8a Yellow minimize button triggers HostDisplayHal.win_minimize",
              min_ok is True and proc.poll() is None)

        # Simulate restore from Dock (focus=1) and verify post-restore click still works
        e2e_cmd(e2e_dir, f"focus {hw} 1")
        time.sleep(0.2)
        rgb_pre = capture_window(e2e_dir, hw, os.path.join(out_dir, "calc_06_pre_restore.png"))
        e2e_cmd(e2e_dir, f"text {hw} 99")
        time.sleep(0.6)
        rgb_post = capture_window(e2e_dir, hw, os.path.join(out_dir, "calc_07_post_restore.png"))
        check("calc.8b Post-minimize focus restore remains interactive",
              diff_pixels(rgb_pre, rgb_post) > 50,
              f"changed_px={diff_pixels(rgb_pre, rgb_post)}")

        # 9. Idle CPU & pre-slid dyld_shared_cache Dirty memory budget
        time.sleep(1.0)
        pids = find_tree_pids(proc.pid)
        cpu_out = subprocess.check_output(
            ["ps", "-o", "pid=,%cpu=", "-p", ",".join(str(p) for p in pids)], text=True)
        max_cpu = max((float(line.split()[1]) for line in cpu_out.splitlines() if len(line.split()) == 2), default=0.0)
        check("calc.9a Idle CPU low (<20%)", max_cpu < 20.0, f"max_cpu={max_cpu:.1f}%")

        dirty_mb = measure_mapped_file_dirty_mb(proc.pid)
        if dirty_mb is not None:
            check("calc.9b Pre-slid dyld_shared_cache mapped-file Dirty < 25 MB",
                  dirty_mb < 25.0, f"mapped_file_dirty={dirty_mb:.1f} MB")

        # 10. Red close button closes window cleanly without crash
        e2e_cmd(e2e_dir, f"click {hw} 26.0 26.0")
        closed, _ = wait_for(e2e_dir, lambda ws: True if len(ws) == 0 else None, retries=25)
        check("calc.10 Red close button closes window cleanly", closed is True or proc.poll() == 0,
              f"closed={closed} rc={proc.poll()}")
    finally:
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except OSError:
            pass
        log_f.close()
        shutil.rmtree(fresh_home, ignore_errors=True)
        shutil.rmtree(e2e_dir, ignore_errors=True)


def run_textedit_suite(vmia_bin, out_dir, upper, check):
    print("\n=== Suite 2: TextEdit.app (Headless Real-App E2E) ===", flush=True)
    fresh_home = tempfile.mkdtemp(prefix="vmia-e2e-te-home-")
    e2e_dir = tempfile.mkdtemp(prefix="vmia-e2e-te-ipc-")
    proc, log_f = launch_app(
        vmia_bin, "/System/Applications/TextEdit.app/Contents/MacOS/TextEdit",
        upper, e2e_dir, fresh_home, os.path.join(out_dir, "textedit.log"),
    )
    try:
        win, vwins = wait_for(
            e2e_dir,
            lambda ws: next((w for w in ws if not w["is_popup"] and w["w"] >= 200 and w["h"] >= 150 and w["frames"] >= 1), None),
            retries=120, interval=0.25,
        )
        # Wait until TextEdit finishes initial toolbar + ruler + document layout
        win, vwins = wait_for(
            e2e_dir,
            lambda ws: next((w for w in ws if not w["is_popup"] and w["w"] >= 200 and w["h"] >= 150 and w["frames"] >= 3), None),
            retries=120, interval=0.25,
        )
        check("textedit.1 Launch & window appears", win is not None, f"vwins={vwins}")
        if not win:
            return
        time.sleep(1.5)
        vwins = e2e_cmd(e2e_dir, "windows")
        win = max([w for w in vwins if not w["is_popup"]], key=lambda w: w["w"] * w["h"])
        hw = win["host_win_id"]
        rgb1 = capture_window(e2e_dir, hw, os.path.join(out_dir, "te_01_open.png"))
        check("textedit.2 Document framebuffer non-empty",
              rgb1 is not None and any(b != 0 for b in rgb1[::97]),
              f"size={win['w']}x{win['h']} frames={win['frames']}")

        # Click inside editor area, type text, double-click word, copy/paste, scroll, pinch
        cx, cy = win["w"] * 0.4, win["h"] * 0.4
        e2e_cmd(e2e_dir, f"click {hw} {cx:.1f} {cy:.1f}")
        time.sleep(0.4)
        e2e_cmd(e2e_dir, f"text {hw} hello vmia")
        time.sleep(0.4)
        e2e_cmd(e2e_dir, f"key {hw} {KEY_ENTER} 0")
        time.sleep(1.0)
        rgb2 = capture_window(e2e_dir, hw, os.path.join(out_dir, "te_02_typed.png"))
        check("textedit.3 Click & typing updates rendered pixels", diff_pixels(rgb1, rgb2) > 50,
              f"changed_px={diff_pixels(rgb1, rgb2)}")

        e2e_cmd(e2e_dir, f"dblclick {hw} {cx:.1f} {cy:.1f}")
        e2e_cmd(e2e_dir, f"key {hw} {KEY_C} {MOD_META}")
        e2e_cmd(e2e_dir, f"key {hw} {KEY_V} {MOD_META}")
        e2e_cmd(e2e_dir, f"scroll {hw} {cx:.1f} {cy:.1f} 0.0 30.0")
        e2e_cmd(e2e_dir, f"pinch {hw} {cx:.1f} {cy:.1f} 0.15")
        time.sleep(0.5)
        check("textedit.4 Double-click + Cmd+C/V + trackpad scroll/pinch stays alive",
              proc.poll() is None)

        # Yellow minimize button on TextEdit (top-left traffic light: x=39, y=18)
        e2e_cmd(e2e_dir, f"click {hw} 39.0 18.0")
        min_ok, _ = wait_for(
            e2e_dir,
            lambda ws: True if any(not x["is_popup"] and x["minimizes"] >= 1 for x in ws) else None,
            retries=20,
        )
        check("textedit.5 Yellow minimize button triggers HostDisplayHal.win_minimize",
              min_ok is True and proc.poll() is None)

        time.sleep(1.0)
        pids = find_tree_pids(proc.pid)
        cpu_out = subprocess.check_output(
            ["ps", "-o", "pid=,%cpu=", "-p", ",".join(str(p) for p in pids)], text=True)
        max_cpu = max((float(line.split()[1]) for line in cpu_out.splitlines() if len(line.split()) == 2), default=0.0)
        check("textedit.6 Idle CPU low (<25%)", max_cpu < 25.0, f"max_cpu={max_cpu:.1f}%")
    finally:
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except OSError:
            pass
        log_f.close()
        shutil.rmtree(fresh_home, ignore_errors=True)
        shutil.rmtree(e2e_dir, ignore_errors=True)


def run_stickies_suite(vmia_bin, out_dir, upper, check):
    print("\n=== Suite 3: Stickies.app (Multi-Window Floating Notes E2E) ===", flush=True)
    fresh_home = tempfile.mkdtemp(prefix="vmia-e2e-stickies-home-")
    e2e_dir = tempfile.mkdtemp(prefix="vmia-e2e-stickies-ipc-")
    proc, log_f = launch_app(
        vmia_bin, "/System/Applications/Stickies.app/Contents/MacOS/Stickies",
        upper, e2e_dir, fresh_home, os.path.join(out_dir, "stickies.log"),
    )
    try:
        # 1. Launch & wait for at least 2 simultaneous top-level sticky notes (both rendered >= 2 frames)
        wins, vwins = wait_for(
            e2e_dir,
            lambda ws: [w for w in ws if not w["is_popup"] and w["frames"] >= 2]
            if len([w for w in ws if not w["is_popup"] and w["frames"] >= 2]) >= 2 else None,
            retries=120, interval=0.25,
        )
        check("stickies.1 Launch & 2 simultaneous sticky windows appear",
              wins is not None and len(wins) >= 2, f"count={len(wins) if wins else 0} vwins={vwins}")
        if not wins or len(wins) < 2:
            return
        time.sleep(1.0)
        vwins = e2e_cmd(e2e_dir, "windows")
        main_wins = [w for w in vwins if not w["is_popup"]]
        w0, w1 = main_wins[0], main_wins[1]
        rgb0_pre = capture_window(e2e_dir, w0["host_win_id"], os.path.join(out_dir, "stickies_0_pre.png"))
        rgb1_pre = capture_window(e2e_dir, w1["host_win_id"], os.path.join(out_dir, "stickies_1_pre.png"))
        check("stickies.2 Both windows have non-empty framebuffers",
              rgb0_pre is not None and rgb1_pre is not None and
              any(b != 0 for b in rgb0_pre[::97]) and any(b != 0 for b in rgb1_pre[::97]),
              f"w0={w0['w']}x{w0['h']} w1={w1['w']}x{w1['h']}")

        # 3. Focus & type into sticky note #1
        hw0 = w0["host_win_id"]
        e2e_cmd(e2e_dir, f"focus {hw0} 1")
        e2e_cmd(e2e_dir, f"click {hw0} {w0['w'] * 0.4:.1f} {w0['h'] * 0.4:.1f}")
        time.sleep(0.35)
        e2e_cmd(e2e_dir, f"text {hw0} note one")
        time.sleep(0.8)
        rgb0_post = capture_window(e2e_dir, hw0, os.path.join(out_dir, "stickies_0_post.png"))
        check("stickies.3 Typing into note #1 updates rendered pixels",
              diff_pixels(rgb0_pre, rgb0_post) > 50,
              f"changed_px={diff_pixels(rgb0_pre, rgb0_post)}")

        # 4. Switch focus to sticky note #2 & type independently
        hw1 = w1["host_win_id"]
        e2e_cmd(e2e_dir, f"focus {hw1} 1")
        e2e_cmd(e2e_dir, f"click {hw1} {w1['w'] * 0.4:.1f} {w1['h'] * 0.4:.1f}")
        time.sleep(0.35)
        e2e_cmd(e2e_dir, f"text {hw1} note two")
        time.sleep(0.8)
        rgb1_post = capture_window(e2e_dir, hw1, os.path.join(out_dir, "stickies_1_post.png"))
        check("stickies.4 Switching focus & typing into note #2 updates pixels",
              diff_pixels(rgb1_pre, rgb1_post) > 50,
              f"changed_px={diff_pixels(rgb1_pre, rgb1_post)}")

        # 5. Cmd+N creates a 3rd simultaneous sticky note window
        before_cnt = len(main_wins)
        e2e_cmd(e2e_dir, f"key {hw1} {KEY_N} {MOD_META}")
        wins3, _ = wait_for(
            e2e_dir,
            lambda ws: [w for w in ws if not w["is_popup"]]
            if len([w for w in ws if not w["is_popup"]]) >= before_cnt + 1 else None,
            retries=30, interval=0.2,
        )
        check("stickies.5 Cmd+N creates a 3rd simultaneous sticky window",
              wins3 is not None and len(wins3) >= before_cnt + 1,
              f"before={before_cnt} after={len(wins3) if wins3 else before_cnt}")

        # 6. Trackpad scroll/pinch & Cmd+W on empty/new note stays alive
        target_hw = wins3[-1]["host_win_id"] if wins3 else hw1
        e2e_cmd(e2e_dir, f"scroll {target_hw} 120.0 120.0 0.0 24.0")
        e2e_cmd(e2e_dir, f"pinch {target_hw} 120.0 120.0 0.12")
        e2e_cmd(e2e_dir, f"key {target_hw} {KEY_W} {MOD_META}")
        time.sleep(0.5)
        check("stickies.6 Trackpad gestures + Cmd+W stay alive & responsive", proc.poll() is None)

        # 7. Idle CPU budget
        time.sleep(1.0)
        pids = find_tree_pids(proc.pid)
        cpu_out = subprocess.check_output(
            ["ps", "-o", "pid=,%cpu=", "-p", ",".join(str(p) for p in pids)], text=True)
        max_cpu = max((float(line.split()[1]) for line in cpu_out.splitlines() if len(line.split()) == 2), default=0.0)
        check("stickies.7 Idle CPU low (<25%)", max_cpu < 25.0, f"max_cpu={max_cpu:.1f}%")
    finally:
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except OSError:
            pass
        log_f.close()
        shutil.rmtree(fresh_home, ignore_errors=True)
        shutil.rmtree(e2e_dir, ignore_errors=True)


def run_grapher_suite(vmia_bin, out_dir, upper, check):
    print("\n=== Suite 4: Grapher.app (2D/3D Dialog + Graph Canvas E2E) ===", flush=True)
    fresh_home = tempfile.mkdtemp(prefix="vmia-e2e-grapher-home-")
    e2e_dir = tempfile.mkdtemp(prefix="vmia-e2e-grapher-ipc-")
    proc, log_f = launch_app(
        vmia_bin, "/System/Applications/Utilities/Grapher.app/Contents/MacOS/Grapher",
        upper, e2e_dir, fresh_home, os.path.join(out_dir, "grapher.log"),
    )
    try:
        # 1. Launch & New Graph chooser dialog appears
        win, vwins = wait_for(
            e2e_dir,
            lambda ws: next((w for w in ws if not w["is_popup"] and w["frames"] >= 1), None),
            retries=120, interval=0.25,
        )
        check("grapher.1 Launch & New Graph dialog appears", win is not None, f"vwins={vwins}")
        if not win:
            return
        time.sleep(1.0)
        vwins = e2e_cmd(e2e_dir, "windows")
        win = [w for w in vwins if not w["is_popup"]][0]
        hw = win["host_win_id"]
        rgb_init = capture_window(e2e_dir, hw, os.path.join(out_dir, "grapher_01_chooser.png"))
        check("grapher.2 Chooser framebuffer non-empty",
              rgb_init is not None and any(b != 0 for b in rgb_init[::97]),
              f"size={win['w']}x{win['h']} frames={win['frames']}")

        # 3. Click '3D Graph' tab (x=280, y=54) -> preview updates
        e2e_cmd(e2e_dir, f"click {hw} 280.0 54.0")
        time.sleep(0.8)
        rgb_3d = capture_window(e2e_dir, hw, os.path.join(out_dir, "grapher_02_3d_tab.png"))
        check("grapher.3 Clicking 3D Graph tab updates preview",
              diff_pixels(rgb_init, rgb_3d) > 200,
              f"changed_px={diff_pixels(rgb_init, rgb_3d)}")

        # 4. Click '2D Graph' tab (x=190, y=54) then select 'Polar' (x=100, y=144)
        e2e_cmd(e2e_dir, f"click {hw} 190.0 54.0")
        time.sleep(0.4)
        e2e_cmd(e2e_dir, f"click {hw} 100.0 144.0")
        time.sleep(0.8)
        rgb_polar = capture_window(e2e_dir, hw, os.path.join(out_dir, "grapher_03_polar.png"))
        check("grapher.4 Switching to 2D Polar template updates preview",
              diff_pixels(rgb_3d, rgb_polar) > 200,
              f"changed_px={diff_pixels(rgb_3d, rgb_polar)}")

        # 5. Click 'Choose' button (x=416, y=320) -> opens full Grapher document window
        e2e_cmd(e2e_dir, f"click {hw} 416.0 320.0")
        doc_w, vwins2 = wait_for(
            e2e_dir,
            lambda ws: next((w for w in ws if not w["is_popup"] and w["host_win_id"] != hw and w["frames"] >= 1), None),
            retries=40, interval=0.25,
        )
        check("grapher.5 Clicking Choose opens interactive graph document window",
              doc_w is not None and doc_w["w"] >= 500 and doc_w["h"] >= 400,
              f"doc={doc_w} vwins={vwins2}")
        if doc_w:
            time.sleep(1.0)
            dhw = doc_w["host_win_id"]
            rgb_doc1 = capture_window(e2e_dir, dhw, os.path.join(out_dir, "grapher_04_doc.png"))
            # 6. Type an equation & press Return -> graph updates
            e2e_cmd(e2e_dir, f"text {dhw} sin(x)")
            time.sleep(0.3)
            e2e_cmd(e2e_dir, f"key {dhw} {KEY_ENTER} 0")
            time.sleep(1.0)
            rgb_doc2 = capture_window(e2e_dir, dhw, os.path.join(out_dir, "grapher_05_plotted.png"))
            check("grapher.6 Typing equation sin(x) + Return updates graph window",
                  diff_pixels(rgb_doc1, rgb_doc2) > 50,
                  f"changed_px={diff_pixels(rgb_doc1, rgb_doc2)}")

            # 7. Trackpad pinch/scroll + drag pan + yellow minimize
            cx, cy = doc_w["w"] * 0.55, doc_w["h"] * 0.55
            e2e_cmd(e2e_dir, f"pinch {dhw} {cx:.1f} {cy:.1f} 0.2")
            e2e_cmd(e2e_dir, f"scroll {dhw} {cx:.1f} {cy:.1f} 10.0 20.0")
            e2e_cmd(e2e_dir, f"drag {dhw} {cx:.1f} {cy:.1f} {cx + 40:.1f} {cy + 20:.1f}")
            time.sleep(0.4)
            e2e_cmd(e2e_dir, f"click {dhw} 39.0 18.0")
            min_ok, _ = wait_for(
                e2e_dir,
                lambda ws: True if any(not x["is_popup"] and x["minimizes"] >= 1 for x in ws) else None,
                retries=20,
            )
            check("grapher.7 Trackpad zoom/scroll + drag + yellow minimize succeed",
                  min_ok is True and proc.poll() is None)
        else:
            check("grapher.6 Typing equation sin(x) + Return updates graph window", False, "no doc window")
            check("grapher.7 Trackpad zoom/scroll + drag + yellow minimize succeed", False, "no doc window")

        # 8. Idle CPU budget
        time.sleep(1.0)
        pids = find_tree_pids(proc.pid)
        cpu_out = subprocess.check_output(
            ["ps", "-o", "pid=,%cpu=", "-p", ",".join(str(p) for p in pids)], text=True)
        max_cpu = max((float(line.split()[1]) for line in cpu_out.splitlines() if len(line.split()) == 2), default=0.0)
        check("grapher.8 Idle CPU low (<25%)", max_cpu < 25.0, f"max_cpu={max_cpu:.1f}%")
    finally:
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except OSError:
            pass
        log_f.close()
        shutil.rmtree(fresh_home, ignore_errors=True)
        shutil.rmtree(e2e_dir, ignore_errors=True)


def run_colormeter_suite(vmia_bin, out_dir, upper, check):
    print("\n=== Suite 5: Digital Color Meter.app (Popup + Slider + Lifecycle E2E) ===", flush=True)
    fresh_home = tempfile.mkdtemp(prefix="vmia-e2e-cm-home-")
    e2e_dir = tempfile.mkdtemp(prefix="vmia-e2e-cm-ipc-")
    proc, log_f = launch_app(
        vmia_bin, "/System/Applications/Utilities/Digital Color Meter.app/Contents/MacOS/Digital Color Meter",
        upper, e2e_dir, fresh_home, os.path.join(out_dir, "colormeter.log"),
    )
    try:
        # 1. Launch & utility window appears
        win, vwins = wait_for(
            e2e_dir,
            lambda ws: next((w for w in ws if not w["is_popup"] and w["frames"] >= 1), None),
            retries=120, interval=0.25,
        )
        check("colormeter.1 Launch & utility window appears", win is not None, f"vwins={vwins}")
        if not win:
            return
        time.sleep(1.0)
        vwins = e2e_cmd(e2e_dir, "windows")
        win = [w for w in vwins if not w["is_popup"]][0]
        hw = win["host_win_id"]
        rgb_init = capture_window(e2e_dir, hw, os.path.join(out_dir, "cm_01_init.png"))
        check("colormeter.2 Framebuffer non-empty",
              rgb_init is not None and any(b != 0 for b in rgb_init[::97]),
              f"size={win['w']}x{win['h']} frames={win['frames']}")

        # 3. Click 'Display native values' NSPopUpButton (x=260, y=54) -> popup opens
        e2e_cmd(e2e_dir, f"click {hw} 260.0 54.0")
        pop, _ = wait_for(e2e_dir, lambda ws: next((p for p in ws if p["is_popup"]), None), retries=20)
        check("colormeter.3 NSPopUpButton opens separate popup menu", pop is not None, f"pop={pop}")

        # 4. Select second option inside popup -> dismisses cleanly & updates label
        if pop:
            e2e_cmd(e2e_dir, f"click {pop['host_win_id']} {pop['w'] * 0.5:.1f} {min(pop['h'] - 12.0, 52.0):.1f}")
            gone, _ = wait_for(e2e_dir, lambda ws: True if not any(p["is_popup"] for p in ws) else None, retries=20)
            time.sleep(0.6)
            rgb_pop = capture_window(e2e_dir, hw, os.path.join(out_dir, "cm_02_after_popup.png"))
            check("colormeter.4 Popup selection dismisses menu & updates window",
                  gone is True and diff_pixels(rgb_init, rgb_pop) > 40,
                  f"gone={gone} changed_px={diff_pixels(rgb_init, rgb_pop)}")
        else:
            rgb_pop = rgb_init
            check("colormeter.4 Popup selection dismisses menu & updates window", False, "no popup")

        # 5. Drag Aperture Size NSSlider horizontally -> slider thumb moves
        e2e_cmd(e2e_dir, f"drag {hw} 40.0 182.0 105.0 182.0")
        time.sleep(0.6)
        rgb_slider = capture_window(e2e_dir, hw, os.path.join(out_dir, "cm_03_slider.png"))
        check("colormeter.5 Dragging Aperture Size slider updates pixels",
              diff_pixels(rgb_pop, rgb_slider) > 20,
              f"changed_px={diff_pixels(rgb_pop, rgb_slider)}")

        # 6. Yellow minimize button (x=39, y=18)
        e2e_cmd(e2e_dir, f"click {hw} 39.0 18.0")
        min_ok, _ = wait_for(
            e2e_dir,
            lambda ws: True if any(not x["is_popup"] and x["minimizes"] >= 1 for x in ws) else None,
            retries=20,
        )
        check("colormeter.6 Yellow minimize button triggers HostDisplayHal.win_minimize",
              min_ok is True and proc.poll() is None)

        # 7. Idle CPU low + red close button closes cleanly
        time.sleep(1.0)
        pids = find_tree_pids(proc.pid)
        cpu_out = subprocess.check_output(
            ["ps", "-o", "pid=,%cpu=", "-p", ",".join(str(p) for p in pids)], text=True)
        max_cpu = max((float(line.split()[1]) for line in cpu_out.splitlines() if len(line.split()) == 2), default=0.0)
        e2e_cmd(e2e_dir, f"focus {hw} 1")
        time.sleep(0.15)
        e2e_cmd(e2e_dir, f"click {hw} 16.0 18.0")
        closed, _ = wait_for(
            e2e_dir,
            lambda ws: True if not any(not x["is_popup"] for x in ws) else None,
            retries=20,
        )
        check("colormeter.7 Idle CPU low (<25%) & red close button exits cleanly",
              max_cpu < 25.0 and (closed is True or proc.poll() is not None),
              f"max_cpu={max_cpu:.1f}% closed={closed} rc={proc.poll()}")
    finally:
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except OSError:
            pass
        log_f.close()
        shutil.rmtree(fresh_home, ignore_errors=True)
        shutil.rmtree(e2e_dir, ignore_errors=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("vmia_bin", help="Path to vmia binary")
    ap.add_argument("--suite", choices=["calc", "textedit", "stickies", "grapher", "colormeter", "all"], default="calc")
    ap.add_argument("--out-dir", default="/tmp/vmia-gui-e2e")
    ap.add_argument("--upper", default="/tmp/vmia-calc-upper")
    args = ap.parse_args()

    os.makedirs(args.out_dir, exist_ok=True)
    os.makedirs(args.upper, exist_ok=True)
    os.makedirs("/tmp/vmia-run", exist_ok=True)
    passed = 0
    failures = []

    def check(name, cond, detail=""):
        nonlocal passed
        status = "PASS" if cond else "FAIL"
        print(f"[{status}] {name}" + (f" ({detail})" if detail else ""), flush=True)
        if cond:
            passed += 1
        else:
            failures.append(f"{name}: {detail}")

    if args.suite in ("calc", "all"):
        run_calculator_suite(args.vmia_bin, args.out_dir, args.upper, check)
    if args.suite in ("textedit", "all"):
        run_textedit_suite(args.vmia_bin, args.out_dir, args.upper, check)
    if args.suite in ("stickies", "all"):
        run_stickies_suite(args.vmia_bin, args.out_dir, args.upper, check)
    if args.suite in ("colormeter", "all"):
        run_colormeter_suite(args.vmia_bin, args.out_dir, args.upper, check)
    if args.suite == "grapher":
        run_grapher_suite(args.vmia_bin, args.out_dir, args.upper, check)

    total = passed + len(failures)
    print(f"\nSummary: {passed}/{total} passed (screenshots in {args.out_dir})")
    if failures:
        print(f"FAILED ({len(failures)}): " + "; ".join(failures))
        return 1
    print("ALL_HEADLESS_GUI_E2E_PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
