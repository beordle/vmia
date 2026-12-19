#!/usr/bin/env python3
"""
100% Headless Automated End-to-End GUI Interaction Test for macOS Calculator.app
under VMIA (--debug darwin-portable --gui=headless --gpu).

Zero desktop windows, zero screen capture, zero OS Accessibility permissions,
zero interference with the user's computer; works identically on macOS and Linux CI.

Verifies:
  1. Launch & exact Basic logical bounds (catches 2x Retina blow-up)
  2. Real button clicks (7 + 8 =) with direct framebuffer pixel-diff assertion
  3. Mode menu popup opens as a separate floating window & switches to Scientific
  4. Switch to Programmer stays at 1x logical bounds (no 2x scale blow-up)
  5. Yellow minimize button triggers HostDisplayHal.win_minimize (minimizes >= 1)
  6. Idle CPU budget (<25%)
"""
import argparse
import json
import os
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
import zlib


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
        time.sleep(0.03)
    raise TimeoutError(f"E2E command timed out: {cmd_str}")


def ppm_to_png(ppm_path, png_path):
    with open(ppm_path, "rb") as f:
        header = f.readline().strip()
        assert header == b"P6", f"unexpected header {header}"
        dims = f.readline().split()
        w, h = int(dims[0]), int(dims[1])
        maxv = int(f.readline().strip())
        assert maxv == 255
        rgb = f.read(w * h * 3)
    # Build minimal RGB PNG with pure-Python zlib (zero external dependencies)
    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)
    raw = bytearray()
    stride = w * 3
    for y in range(h):
        raw.append(0)
        raw.extend(rgb[y * stride:(y + 1) * stride])
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(bytes(raw), 6)) + chunk(b"IEND", b"")
    with open(png_path, "wb") as f:
        f.write(png)
    return rgb


def capture_window(e2e_dir, host_win_id, out_png):
    ppm_path = out_png[:-4] + ".ppm" if out_png.endswith(".png") else out_png + ".ppm"
    res = e2e_cmd(e2e_dir, f"shot {host_win_id} {ppm_path}")
    if not res.get("ok") or not os.path.exists(ppm_path):
        return None
    rgb = ppm_to_png(ppm_path, out_png)
    os.unlink(ppm_path)
    return rgb


def diff_pixels(rgb1, rgb2):
    if rgb1 is None or rgb2 is None or len(rgb1) != len(rgb2):
        return -1
    changed = 0
    for i in range(0, len(rgb1), 3):
        if abs(rgb1[i] - rgb2[i]) + abs(rgb1[i + 1] - rgb2[i + 1]) + abs(rgb1[i + 2] - rgb2[i + 2]) > 24:
            changed += 1
    return changed


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("vmia_bin", help="Path to vmia binary")
    ap.add_argument("--out-dir", default="/tmp/vmia-gui-e2e")
    ap.add_argument("--upper", default="/tmp/vmia-calc-upper")
    args = ap.parse_args()

    os.makedirs(args.out_dir, exist_ok=True)
    os.makedirs(args.upper, exist_ok=True)
    os.makedirs("/tmp/vmia-run", exist_ok=True)
    fresh_home = tempfile.mkdtemp(prefix="vmia-e2e-home-")
    e2e_dir = tempfile.mkdtemp(prefix="vmia-e2e-ipc-")

    env = os.environ.copy()
    env["VMIA_DARWIN_E2E_DIR"] = e2e_dir
    cmd = [
        args.vmia_bin, "run", "--unsafe", "--sandbox", "none",
        "--root", "/:ro", "--upper", args.upper,
        "-v", "/tmp/vmia-run:/run/vmia",
        "--debug", "darwin-portable",
        "--debug", f"darwin-virtual-events=e2e:{e2e_dir}",
        "--gui=headless", "--gpu",
        "-e", f"HOME={fresh_home}",
        "/System/Applications/Calculator.app/Contents/MacOS/Calculator",
    ]
    log_path = os.path.join(args.out_dir, "calc.log")
    log_f = open(log_path, "wb")
    proc = subprocess.Popen(cmd, stdout=log_f, stderr=subprocess.STDOUT, env=env)
    failures = []

    def check(name, cond, detail=""):
        status = "PASS" if cond else "FAIL"
        print(f"[{status}] {name}" + (f" ({detail})" if detail else ""), flush=True)
        if not cond:
            failures.append(f"{name}: {detail}")

    try:
        # 1. Wait for settled Basic Calculator window (~230x408)
        vwins = []
        main_v = None
        for _ in range(120):
            try:
                vwins = e2e_cmd(e2e_dir, "windows", timeout=0.5)
                cands = [w for w in vwins if not w["is_popup"] and 190 <= w["w"] <= 270 and 350 <= w["h"] <= 460 and w["frames"] >= 2]
                if cands:
                    main_v = cands[0]
                    break
            except TimeoutError:
                pass
            time.sleep(0.25)
        check("1. Headless launch & Basic window appears", main_v is not None, f"vwins={vwins}")
        if not main_v:
            return 1
        time.sleep(0.6)
        vwins = e2e_cmd(e2e_dir, "windows")
        main_v = [w for w in vwins if not w["is_popup"]][0]
        check("1b. Basic logical size sane (no 2x blow-up)",
              190 <= main_v["w"] <= 270 and 350 <= main_v["h"] <= 460,
              f"{main_v['w']}x{main_v['h']} frames={main_v['frames']}")
        rgb1 = capture_window(e2e_dir, main_v["host_win_id"], os.path.join(args.out_dir, "step1_basic.png"))
        check("1c. Framebuffer non-empty", rgb1 is not None and any(b != 0 for b in rgb1[::97]))

        # 2. Click digits 7 + 8 = (exact Basic 230x408 button centers)
        w, h = main_v["w"], main_v["h"]
        hw = main_v["host_win_id"]
        for cx, cy in [(36.0, 208.0), (194.0, 318.0), (88.0, 208.0), (194.0, 372.0)]:
            e2e_cmd(e2e_dir, f"click {hw} {cx:.1f} {cy:.1f}")
            time.sleep(0.45)
        time.sleep(0.8)
        rgb2 = capture_window(e2e_dir, hw, os.path.join(args.out_dir, "step2_after_math.png"))
        changed = diff_pixels(rgb1, rgb2)
        check("2. Button clicks (7 + 8 =) update rendered pixels", changed > 200, f"changed_px={changed}")

        # 3. Open Mode Menu popup & switch to Scientific
        e2e_cmd(e2e_dir, f"click {hw} {w - 26:.1f} 26.0")
        popups = []
        for _ in range(15):
            time.sleep(0.2)
            vwins = e2e_cmd(e2e_dir, "windows")
            popups = [item for item in vwins if item["is_popup"]]
            if popups:
                break
        check("3a. Mode menu opens as separate popup window", len(popups) >= 1, f"vwins={vwins}")
        if popups:
            pop = popups[0]
            capture_window(e2e_dir, pop["host_win_id"], os.path.join(args.out_dir, "step3_menu_popup.png"))
            e2e_cmd(e2e_dir, f"click {pop['host_win_id']} {pop['w'] * 0.5:.1f} 48.0")
            popups_after = []
            for _ in range(30):
                time.sleep(0.2)
                vwins = e2e_cmd(e2e_dir, "windows")
                popups_after = [item for item in vwins if item["is_popup"]]
                main_v = [item for item in vwins if not item["is_popup"]][0]
                if not popups_after and main_v["w"] >= 500:
                    break
            capture_window(e2e_dir, main_v["host_win_id"], os.path.join(args.out_dir, "step4_scientific.png"))
            check("3b. Popup closes & switches to Scientific (no 2x blow-up)",
                  len(popups_after) == 0 and 500 <= main_v["w"] <= 720 and 350 <= main_v["h"] <= 640,
                  f"popups={len(popups_after)} size={main_v['w']}x{main_v['h']}")

        # 4. Switch to Programmer (repro of 2x blow-up bug)
        w, h = main_v["w"], main_v["h"]
        hw = main_v["host_win_id"]
        e2e_cmd(e2e_dir, f"click {hw} {w - 26:.1f} 26.0")
        popups = []
        for _ in range(20):
            time.sleep(0.2)
            vwins = e2e_cmd(e2e_dir, "windows")
            popups = [item for item in vwins if item["is_popup"]]
            if popups:
                break
        check("4a. Second menu open works", len(popups) >= 1, f"vwins={vwins}")
        if popups:
            pop = popups[0]
            e2e_cmd(e2e_dir, f"click {pop['host_win_id']} {pop['w'] * 0.5:.1f} 74.0")
            popups_after = []
            for _ in range(30):
                time.sleep(0.2)
                vwins = e2e_cmd(e2e_dir, "windows")
                popups_after = [item for item in vwins if item["is_popup"]]
                main_v = [item for item in vwins if not item["is_popup"]][0]
                if not popups_after and main_v["h"] >= 460:
                    break
            capture_window(e2e_dir, main_v["host_win_id"], os.path.join(args.out_dir, "step5_programmer.png"))
            check("4b. Programmer mode stays 1x logical size (no 2x blow-up)",
                  len(popups_after) == 0 and 420 <= main_v["w"] <= 560 and 440 <= main_v["h"] <= 600,
                  f"popups={len(popups_after)} size={main_v['w']}x{main_v['h']}")

        # 5. Virtual mouse (dblclick, rclick, drag) & virtual trackpad (phased scroll, pinch, rotate)
        hw = main_v["host_win_id"]
        e2e_cmd(e2e_dir, f"dblclick {hw} 120.0 100.0")
        time.sleep(0.15)
        e2e_cmd(e2e_dir, f"drag {hw} 120.0 100.0 180.0 100.0")
        time.sleep(0.15)
        e2e_cmd(e2e_dir, f"scroll {hw} 200.0 200.0 0.0 40.0")
        time.sleep(0.15)
        e2e_cmd(e2e_dir, f"pinch {hw} 200.0 200.0 0.25")
        time.sleep(0.15)
        e2e_cmd(e2e_dir, f"rotate {hw} 200.0 200.0 15.0")
        time.sleep(0.2)
        vwins = e2e_cmd(e2e_dir, "windows")
        check("5. Virtual mouse & trackpad gestures keep app responsive",
              len(vwins) >= 1 and proc.poll() is None,
              f"vwins={len(vwins)} alive={proc.poll() is None}")

        # 6. Click yellow minimize button (exact center: x=49, y=26)
        e2e_cmd(e2e_dir, f"click {hw} 49.0 26.0")
        for _ in range(15):
            time.sleep(0.2)
            vwins = e2e_cmd(e2e_dir, "windows")
            main_v = [item for item in vwins if not item["is_popup"]][0]
            if main_v["minimizes"] >= 1:
                break
        check("6. Yellow minimize button triggers HostDisplayHal.win_minimize",
              main_v["minimizes"] >= 1 and proc.poll() is None,
              f"minimizes={main_v['minimizes']} alive={proc.poll() is None}")

        # 7. Idle CPU check
        time.sleep(1.0)
        pids = find_tree_pids(proc.pid)
        cpu_out = subprocess.check_output(
            ["ps", "-o", "pid=,%cpu=", "-p", ",".join(str(p) for p in pids)], text=True)
        max_cpu = max((float(line.split()[1]) for line in cpu_out.splitlines() if len(line.split()) == 2), default=0.0)
        check("7. Idle CPU low (<25%)", max_cpu < 25.0, f"max_cpu={max_cpu:.1f}%")

        print(f"\nHeadless screenshots saved to {args.out_dir}")
        if failures:
            print(f"FAILED ({len(failures)}): " + "; ".join(failures))
            return 1
        print("ALL_HEADLESS_GUI_E2E_PASS")
        return 0
    finally:
        for p in find_tree_pids(proc.pid):
            try:
                os.kill(p, signal.SIGKILL)
            except OSError:
                pass
        log_f.close()
        shutil.rmtree(fresh_home, ignore_errors=True)
        shutil.rmtree(e2e_dir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
