"""Check Simulator touch delivery and IOSurface presentation on Shadow."""
import argparse
import os
from pathlib import Path
import plistlib
import re
import subprocess
import tempfile
import time
import uuid

from ios_icon_agent import check_icon_agent, check_registration, check_row_readback, check_settings_cache
from ios_navigation import decode, viewer_patch


def build_metal(client, auto_device, *, remote=False, swift_icons=False):
    source = Path(__file__).with_name("fixtures") / "ios_metal.m"
    sdk = ["xcrun", "--sdk", "iphonesimulator"]
    target = ["-target", "arm64-apple-ios18.0-simulator"]
    objc = [*sdk, "clang", "-O2", "-Wall", "-Wextra", "-Werror", "-fobjc-arc", *target,
            f"-DVMIA_TEST_EARLY_METAL={int(auto_device)}", f"-DVMIA_TEST_REMOTE_METAL={int(remote)}",
            f"-DVMIA_TEST_SWIFT_ICONS={int(swift_icons)}", source]
    link = ["-framework", "Foundation", "-framework", "Metal", "-framework", "UIKit", "-framework", "CoreImage",
            "-framework", "CoreGraphics", "-framework", "IOSurface", "-framework", "UniformTypeIdentifiers", "-o", client]
    if not swift_icons:
        subprocess.run(objc + link, check=True)
        return
    with tempfile.TemporaryDirectory() as directory:
        tmp = Path(directory)
        swift = [*sdk, "swiftc", *target]
        subprocess.run([*swift, "-O", "-warnings-as-errors", "-parse-as-library", "-c",
                        source.with_name("ios_metal_async.swift"), "-emit-objc-header-path", tmp / "ios_metal_async.h",
                        "-o", tmp / "async.o"], check=True)
        subprocess.run([*objc, "-I", tmp, "-c", "-o", tmp / "client.o"], check=True)
        subprocess.run([*swift, tmp / "client.o", tmp / "async.o", *link], check=True)


def simulator_mounts(vm, runtime, root, auto_device):
    mounts = ["-v", f"{runtime}:{root}:ro", "-v", f"{vm.parent}:{root}/VMIA:ro"]
    if auto_device:
        driver = vm.parent / "MTLSimDriver.framework"
        mounts += ["-v", f"{driver}:{root}/System/Library/PrivateFrameworks/MTLSimDriver.framework:ro"]
    return mounts


def standalone_args(vm, work, runtime, child, auto_device):
    # These clients need neither a viewer nor a named snapshot instance.
    args = [vm, "run", "--engine", "shadow", "--root", "/:ro", "-v", f"{work}:{work}",
            *simulator_mounts(vm, runtime, child["SIMULATOR_ROOT"], auto_device),
            "--egress", "deny", "--sandbox", "none"]
    for key, value in child.items():
        if isinstance(value, str):
            args.extend(["-e", f"{key}={value}"])
    # The automatic case must get the Core Image mode from boot-ios.
    if not auto_device:
        args.extend(["-e", "CI_ENABLE_METAL_DAG=0"])
    return [*args, "-e", "XPC_NULL_BOOTSTRAP=1", "-e", "IOSURFACE_REMOTE_EMULATED=1"]


def check_swift_delivery(vm, work, runtime, child, env):
    client = work / "ios-swift-delivery"
    source = Path(__file__).with_name("fixtures") / "ios_metal_async.swift"
    subprocess.run(["xcrun", "--sdk", "iphonesimulator", "swiftc", "-target", "arm64-apple-ios18.0-simulator",
                    "-DVMIA_ICON_DELIVERY_CHECK", "-parse-as-library", "-O", "-warnings-as-errors",
                    source, "-o", client], check=True)
    args = standalone_args(vm, work, runtime, child, False)
    subprocess.run([*args, client], env=env, check=True, timeout=90)


def check_metal(vm, work, runtime, child, env, icon_first, auto_device):
    client = work / "ios-metal"
    build_metal(client, auto_device)
    args = standalone_args(vm, work, runtime, child, auto_device)
    args.extend([client, "--auto-device" if auto_device else vm.parent / "VMIASimMetal.dylib"])
    if icon_first:
        args.append("--icon-first")
    subprocess.run(args, env=env, check=True, timeout=240)


def check_frames(screenshot, sfb):
    # BGR samples inside the 360x720 portrait viewport, in viewer coordinates.
    colors = [(0, 0, 255), (0, 255, 0), (255, 0, 0), (255, 255, 255), (0, 0, 0)]
    regions = {"back": (505, 41), "icon": (512, 234), "list": (640, 371), "search": (584, 677)}
    swaps = re.findall(r"frame #(\d+) sid=(\d+->\d+) 320x640 kr_begin=0 kr_end=0", sfb.read_text())
    assert [int(n) for n, _ in swaps] == [1, 2, 3, 4, 5], swaps
    assert len({sid for _, sid in swaps}) == 1, swaps
    for frame in range(5):
        png = Path(f"{screenshot}.{frame}.png")
        assert png.read_bytes().startswith(b"\x89PNG\r\n\x1a\n")
        patch = viewer_patch(decode(png, screenshot.with_suffix(".bmp")), png)
        for i, (region, (x, y)) in enumerate(regions.items()):
            expected = colors[(frame + i) % len(colors)]
            pixels = patch(x - 3, y - 3, 7, 7)
            for j in range(0, len(pixels), 3):
                actual = tuple(pixels[j:j + 3])
                if any(abs(a - b) > 8 for a, b in zip(actual, expected)):
                    raise AssertionError(f"{png.name}: {region} expected BGR {expected}, got {actual}")


def check(vm, work, cache=None, metal_only=False, remote_metal=False, icon_first=False,
          auto_device=False, hid_only=False, icon_agent=False, registered_icons=False, cross_process_icons=False,
          async_icons=False, swift_icons=False, swift_delivery=False):
    async_icons = async_icons or swift_icons
    env = dict(os.environ, VMIA_HOME=str(work), VMIA_DARWIN_HOST_GPU="0")
    udid = str(uuid.uuid4()).upper()
    # Let boot-ios discover the installed runtime and generate its plists. --debug
    # help stops vmia run before launchd_sim, so this test starts no system jobs.
    opts = ["--cache", cache] if cache else []
    if auto_device:
        opts.append("--metal")
    result = subprocess.run([vm, "boot-ios", "--gui", "--udid", udid, *opts, "--debug", "help"], env=env,
                            capture_output=True, text=True, timeout=15)
    if result.returncode:
        if "no installed iOS Simulator" in result.stderr or "no dyld_sim_shared_cache" in result.stderr:
            print("SKIP iOS framebuffer: missing Simulator runtime or cache")
            return
        raise RuntimeError(result.stderr)
    data = work / "ios-default"
    plist = data / "var/run/launchd_bootstrap.plist"
    config = plistlib.loads(plist.read_bytes())
    bootstrap = config["Bootstrap"]
    daemon_dir = data / "var/run/vmia-daemons"
    root = "/ios" if auto_device else "/vmia-ios"
    assert bootstrap["Paths"] == ["/vmia-jobs", f"{root}/System/Library/LaunchDaemons"]
    runtime = re.search(r"boot-ios runtime=(.+) \(iOS ", result.stderr).group(1)
    daemon = plistlib.loads((daemon_dir / "com.vmia.iosurface.remote.plist").read_bytes())
    assert daemon["MachServices"]["com.apple.IOSurface.Remote"]
    assert daemon["ProgramArguments"] == ["/VMIA/VMIASurfaceRemote"]
    assert "StandardErrorPath" not in daemon
    for key in ("Child", "ChildDefaults", "Self"):
        assert bootstrap[key]["SIMULATOR_ROOT"] == root
        assert "IOSURFACE_REMOTE_EMULATED" not in bootstrap[key]
        warnings = Path(bootstrap[key]["SIMULATOR_MEMORY_WARNINGS"])
        assert warnings == data / "var/run/memory_warning_simulation" and warnings.is_file()
    for key in ("Child", "ChildDefaults"):
        assert bootstrap[key].get("CI_ENABLE_METAL_DAG") == ("0" if auto_device else None)
        home = Path(bootstrap[key]["CFFIXED_USER_HOME"])
        assert str(home) == bootstrap[key]["HOME"] and home == data / "var/mobile"
        assert (home / "Library/Caches").is_dir()
    if (metal_only or remote_metal) and not bootstrap["Child"]["SIMULATOR_RUNTIME_VERSION"].startswith("26."):
        print("SKIP iOS Metal: IconServices fixture targets iOS 26")
        return
    if icon_agent and bootstrap["Child"]["SIMULATOR_RUNTIME_VERSION"].split(".")[:2] != ["26", "1"]:
        print("SKIP iconservicesagent: fixture targets iOS 26.1")
        return
    if swift_delivery:
        if int(bootstrap["Child"]["SIMULATOR_RUNTIME_VERSION"].split(".")[0]) < 18:
            print("SKIP Swift delivery: fixture requires iOS 18 or later")
            return
        check_swift_delivery(vm, work, runtime, bootstrap["Child"], env)
        return
    if metal_only:
        check_metal(vm, work, runtime, bootstrap["Child"], env, icon_first, auto_device)
        return
    if os.stat("/dev/console").st_uid != os.getuid():
        print("SKIP iOS presentation: no logged-in desktop for this user")
        return

    clients = work / "clients"
    clients.mkdir()
    child = bootstrap["Child"]
    common = [vm, "run", "--name", "test-ios", "--gui=framebuffer", "--engine", "shadow",
              "--root", "/:ro", "-v", f"{work}:{work}",
              *simulator_mounts(vm, runtime, root, auto_device), "--egress", "deny", "--sandbox", "none"]
    common += ["-e", f"HOME={data}"]
    for key in ("SIMULATOR_ROOT", "SIMULATOR_SHARED_RESOURCES_DIRECTORY", "SIMULATOR_LOG_ROOT", "TMPDIR"):
        common += ["-e", f"{key}={child[key]}"]
    # Cold mappings of both dyld simulator cache files can take minutes
    # under memory pressure. Each case exits as soon as its checks finish.
    startup_timeout = 240
    if remote_metal:
        build_metal(clients / "ios-metal", auto_device, remote=True, swift_icons=swift_icons)
        # Use the remote IOSurface service through launchd in both modes.
        report = work / "icon-first.log"
        arguments = ["/Tests/ios-metal", "--auto-device" if auto_device else f"{root}/VMIA/VMIASimMetal.dylib"]
        if icon_agent:
            common.extend(["--debug", "darwin-diag-stderr"])
            # The agent builds its cache URL from the system group container.
            # StandardErrorPath triggers an unsupported xpcproxy spawn action.
            env["ELFRUN_OSLOG_STDERR"] = "1"
            services = ["com.apple.containermanagerd.system.plist", "com.apple.iconservices.iconservicesagent.plist"]
            if registered_icons:
                # lsd needs the user container as well as the system container.
                services.extend(["com.apple.containermanagerd.plist", "com.apple.lsd.plist",
                                 "com.apple.mobile.installd.plist"])
                if cross_process_icons or async_icons:
                    services.extend(["com.apple.cfprefsd.xpc.daemon.plist", "com.apple.cfprefsd.xpc.daemon.system.plist",
                                     "com.apple.notifyd.plist"])
                startup_timeout = 900  # cold registration includes bundled app extensions
            for name in services:
                source = Path(runtime) / "System/Library/LaunchDaemons" / name
                service = plistlib.loads(source.read_bytes())
                service.setdefault("EnvironmentVariables", {})["ACTIVITY_LOG_STDERR"] = "1"
                (daemon_dir / name).write_bytes(plistlib.dumps(service))
            if cross_process_icons:
                arguments.extend(["--cross-process-icons", str(report), f"{root}/Tests/ios-metal", str(work / "rows.raw")])
            elif async_icons:
                arguments.extend(["--async-icons", str(report), str(work / "rows.raw")])
            else:
                arguments.extend(["--registered-icons" if registered_icons else "--icon-agent", str(report)])
        elif icon_first:
            arguments.extend(["--icon-first", str(report)])
        job = dict(Label="com.vmia.test", RunAtLoad=True, ProgramArguments=arguments)
        if not auto_device:
            job["EnvironmentVariables"] = dict(CI_ENABLE_METAL_DAG="0")
        try:
            run_remote(vm, work, env, config, common, job, startup_timeout, present=False,
                       icon_agent=icon_agent, registered_icons=registered_icons)
        finally:
            # Preserve the failing stage even when launchd only reports exit(1).
            if report.is_file():
                print(report.read_text(errors="replace")[-4096:], end="", flush=True)
            if icon_agent and (work / "host.log").is_file():
                with (work / "host.log").open(errors="replace") as host:
                    for line in host:
                        if ((" iconservicesagent[" in line and "[connection]" not in line)
                                or "VMIA DARWIN CRASH" in line or "Service could not initialize:" in line):
                            print(line.rstrip(), flush=True)
        if cross_process_icons or async_icons:
            group = data / "var/mobile/Containers/Shared/SystemGroup/systemgroup.com.apple.lsd.iconscache"
            indices = list((group / "Library/Caches/com.apple.IconsCache").glob("*/store.index"))
            if len(indices) != 1:
                raise RuntimeError(f"expected one icon cache index, found {len(indices)}")
            check_settings_cache(indices[0].parent)
            check_row_readback(indices[0].parent, work / "rows.raw")
            if swift_icons:
                print("iOS Metal: both SwiftUI rows redrew from cold callbacks and matched the indexed bitmaps")
            elif async_icons:
                print("iOS Metal: both cold icon callbacks delivered the cached Settings pixels to the main queue")
            else:
                print("iOS Metal: the writer, existing client and fresh client matched both cached Settings icons")
        elif icon_agent:
            print("iOS Metal: iconservicesagent returned distinct Settings icons and a matching repeat")
        else:
            print("iOS Metal: IconServices rendered through remote IOSurface")
        return

    args = common.copy()
    for key in ("DYLD_ROOT_PATH", "DYLD_SHARED_CACHE_DIR", "DYLD_SHARED_REGION"):
        args += ["-e", f"{key}={child[key]}"]
    args += ["-e", "IOSURFACE_REMOTE_EMULATED=1", "-e", "XPC_NULL_BOOTSTRAP=1"]
    if hid_only:
        if not child["SIMULATOR_RUNTIME_VERSION"].startswith("26."):
            print("SKIP HID: test targets the iOS 26 wire format")
            return
        check_hid(vm, work, env, child, args, startup_timeout, settings_viewport=True)
        return

    client = clients / "client"
    source = Path(__file__).with_name("fixtures") / "ios_framebuffer.m"
    subprocess.run(["xcrun", "--sdk", "iphonesimulator", "clang", "-O2", "-Wall", "-Wextra",
                    "-Werror", "-fobjc-arc", "-target", "arm64-apple-ios18.0-simulator", source,
                    "-framework", "Foundation", "-framework", "IOSurface", "-framework",
                    "CoreGraphics", "-o", client], check=True)
    screenshot = work / "frame.png"
    fb_args = args + ["--debug", f"gui-dump-png={screenshot}", client, child["SIMULATOR_FRAMEBUFFER_FRAMEWORK"],
                      screenshot]
    with subprocess.Popen(fb_args, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                          stderr=subprocess.PIPE, text=True, env=env) as proc:
        try:
            _, log = proc.communicate(timeout=startup_timeout)
        except subprocess.TimeoutExpired:
            subprocess.run([vm, "stop", "test-ios"], env=env, timeout=10)
            proc.kill()
            raise
    if proc.returncode or "vmia: display: first frame " not in log:
        raise RuntimeError(f"viewer did not present a frame (exit {proc.returncode})\n{log}")
    sfb = data / "Library/Logs/sfb.log"
    check_frames(screenshot, sfb)
    assert not (work / "run/test-ios").exists()
    print("iOS framebuffer: boot configuration and five named client frames passed")
    if not re.search(r"\(iOS 26\.", result.stderr):
        print("SKIP HID and remote IOSurface: test targets the iOS 26 wire format")
        return

    check_hid(vm, work, env, child, args, startup_timeout)

    # Load just the service and writer. The writer spawns a reader, then presents
    # only after that process finds the same surface and verifies every pixel.
    sfb.unlink()
    screenshot = work / "remote-frame.png"
    job = dict(Label="com.vmia.test", RunAtLoad=True,
               ProgramArguments=["/Tests/client", child["SIMULATOR_FRAMEBUFFER_FRAMEWORK"],
                                 str(screenshot), "/vmia-ios/Tests/client"])
    run_remote(vm, work, env, config, common + ["--debug", f"gui-dump-png={screenshot}"], job, startup_timeout,
               present=True)
    check_frames(screenshot, sfb)
    print("iOS framebuffer: remote IOSurface shared pixels and five host frames passed")


def check_hid(vm, work, env, child, args, startup_timeout, *, settings_viewport=False):
    clients = work / "clients"
    source = Path(__file__).with_name("fixtures") / "ios_hid.m"
    swipe = work / "swipe"
    runtime_dir = source.resolve().parents[3] / "runtime"
    subprocess.run(["xcrun", "clang", "-O2", "-Wall", "-Wextra", "-Werror", "-I", runtime_dir,
                    source.with_name("ios_swipe.c"), runtime_dir / "host/darwin/instance_control.c",
                    runtime_dir / "host/posix/ipc.c", "-o", swipe], check=True)
    hid = clients / "hid"
    ready = work / "hid-ready"
    subprocess.run(["xcrun", "--sdk", "iphonesimulator", "clang", "-O2", "-Wall", "-Wextra",
                    "-Werror", "-fobjc-arc", "-target", "arm64-apple-ios18.0-simulator",
                    f"-DVMIA_TEST_SETTINGS_VIEWPORT={int(settings_viewport)}",
                    source, "-framework", "Foundation", "-Wl,-export_dynamic",
                    "-o", hid], check=True)
    bundle = Path(child["SIMULATOR_HID_SYSTEM_MANAGER"])
    hid_args = args + [hid, bundle / "Contents/MacOS/VMIASimHID", ready]
    with subprocess.Popen(hid_args, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                          stderr=subprocess.PIPE, text=True, env=env) as proc:
        try:
            deadline = time.monotonic() + startup_timeout
            while not ready.exists() and proc.poll() is None and time.monotonic() < deadline:
                time.sleep(0.05)
            if ready.exists():
                # Named instances have a separate CLI socket. Use only this child's viewer.
                children = subprocess.check_output(["ps", "-axww", "-o", "ppid=,command="], text=True, errors="replace")
                pattern = rf"^ *{proc.pid} +{re.escape(str(vm))} display (/private/tmp/vmia-run\.\w+/control)$"
                viewer = re.search(pattern, children, re.MULTILINE)
                if not viewer:
                    raise RuntimeError("could not find the test process's framebuffer viewer")
                control = viewer.group(1)
                for x in (100, 730):
                    subprocess.run([vm, "trace-darwin", "hid", control,
                                    "click", str(x), "180"], env=env, check=True, timeout=5)
                for direction in ("left", "right", "taps", "taps", "taps", "edge"):
                    time.sleep(0.1)
                    subprocess.run([swipe, control, direction], env=env, check=True, timeout=5)
            _, log = proc.communicate(timeout=15)
        finally:
            if proc.poll() is None:
                subprocess.run([vm, "stop", "test-ios"], env=env, timeout=10)
                proc.kill()
    if proc.returncode or not ready.exists():
        raise RuntimeError(f"simulator touch failed (exit {proc.returncode})\n{log}")
    screen = "1179x2556" if settings_viewport else "320x640"
    print(f"iOS HID {screen}: virtual touchscreen, pillarbox rejection, mapped click, "
          "page swipes, six rapid tap pairs and edge swipe passed")


def run_remote(vm, work, env, config, common, job, startup_timeout, *, present, icon_agent=False,
               registered_icons=False):
    data = work / "ios-default"
    plist = data / "var/run/launchd_bootstrap.plist"
    clients = work / "clients"
    bootstrap = config["Bootstrap"]
    child = bootstrap["Child"]
    daemon_dir = data / "var/run/vmia-daemons"
    bootstrap["Paths"] = ["/vmia-jobs"]
    plist.write_bytes(plistlib.dumps(config))
    (daemon_dir / "com.vmia.test.plist").write_bytes(plistlib.dumps(job))
    args = common + ["-v", f"{daemon_dir}:/vmia-jobs:ro", "-v", f"{clients}:{child['SIMULATOR_ROOT']}/Tests:ro",
                     "-v", f"{data}/var/tmp:/private/var/tmp"]
    for key in ("SIMULATOR_UDID", "XPC_SIMULATOR_LAUNCHD_NAME"):
        args += ["-e", f"{key}={child[key]}"]
    args += ["-e", "IOS_CACHE=" + child["DYLD_SHARED_CACHE_DIR"].rstrip("/"),
             "-e", f"IOS_BOOTSTRAP_PLIST={plist}", "/bin/sh", "-c",
             '/bin/sleep 0.1 & export XPC_SIMULATOR_HOLDING_TANK_HACK=$! DYLD_ROOT_PATH="$SIMULATOR_ROOT" '
             'DYLD_SHARED_CACHE_DIR="$IOS_CACHE" DYLD_SHARED_REGION=use; '
             'exec "$SIMULATOR_ROOT/sbin/launchd_sim" "$IOS_BOOTSTRAP_PLIST"']
    launch_log = data / "var/tmp" / child["XPC_SIMULATOR_LAUNCHD_NAME"] / "launchd.log"
    host_log = work / "host.log"
    with host_log.open("wb") as output, subprocess.Popen(
            args, stdin=subprocess.DEVNULL, stdout=output, stderr=output, env=env) as proc:
        deadline = time.monotonic() + startup_timeout
        exited = None
        events = ""
        try:
            while proc.poll() is None and time.monotonic() < deadline:
                if launch_log.exists():
                    events = launch_log.read_text(errors="replace")
                    exited = re.search(r"com\.vmia\.test .*exited due to (.*)", events)
                    if exited and (not present or not exited[1].startswith("exit(0)") or
                                   b"vmia: display: first frame " in host_log.read_bytes()):
                        break
                time.sleep(0.2)
        finally:
            if proc.poll() is None:
                try:
                    subprocess.run([vm, "stop", "test-ios"], env=env, timeout=10, stderr=subprocess.DEVNULL)
                    proc.wait(timeout=10)
                finally:
                    if proc.poll() is None:
                        proc.kill()
    assert not (work / "run/test-ios").exists()
    if registered_icons:
        with host_log.open(errors="replace") as source:
            check_registration(source)
    log = host_log.read_text(errors="replace")
    sfb = data / "Library/Logs/sfb.log"
    if icon_agent and events:
        check_icon_agent(events.splitlines(), require_lsd=registered_icons)
        if exited and not exited[1].startswith("exit(0)"):
            raise RuntimeError(f"icon request client failed: {exited[1]}")
    remote = re.search(r"com\.vmia\.iosurface\.remote .*service state: running", events)
    if (not exited or not exited[1].startswith("exit(0)") or not remote or
            (present and "vmia: display: first frame " not in log)):
        status = exited[1] if exited else "no client exit"
        frames = sfb.read_text() if sfb.exists() else "missing sfb.log"
        raise RuntimeError(f"remote IOSurface: {status}, running={bool(remote)}\n{frames[-1000:]}\n{log[-1500:]}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("vmia", type=Path)
    parser.add_argument("--cache", type=Path, help="use this boot-ios simulator cache directory")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--hid-only", action="store_true", help="run the touch client without launchd or framebuffer probes")
    mode.add_argument("--icon-agent", action="store_true", help="ask the iOS 26.1 system icon service for Settings icons")
    mode.add_argument("--registered-icons", action="store_true",
                      help="start Launch Services and confirm Settings is listed before requesting its icons")
    mode.add_argument("--cross-process-icons", action="store_true",
                      help="compare Settings row images in the writer, an existing client and a fresh client")
    mode.add_argument("--async-icons", action="store_true",
                      help="compare cold Settings icon completion results against both cached images")
    mode.add_argument("--swift-async-icons", action="store_true",
                      help="receive the same cold callbacks through a Swift continuation and MainActor transaction")
    mode.add_argument("--swift-delivery", action="store_true",
                      help="check Swift continuation and row redraw without launchd or IconServices")
    mode.add_argument("--remote-metal", action="store_true", help="test IconServices with the IOSurface service")
    mode.add_argument("--metal-only", action="store_true", help="test CoreUI rendering without starting a viewer")
    parser.add_argument("--icon-first", action="store_true", help="load IconServices first and draw icons before UIKit")
    parser.add_argument("--auto-device", action="store_true", help="request the guest Metal driver during +load")
    args = parser.parse_args()
    if args.cross_process_icons or args.async_icons or args.swift_async_icons:
        args.registered_icons = True
    if args.registered_icons:
        args.icon_agent = True
    if args.icon_agent:
        args.remote_metal = args.auto_device = True
    if args.auto_device and not (args.metal_only or args.remote_metal):
        parser.error("--auto-device requires --metal-only or --remote-metal")
    if args.icon_first and not (args.metal_only or args.remote_metal):
        parser.error("--icon-first requires --metal-only or --remote-metal")
    binary = args.vmia.resolve()
    if not (binary.parent / "VMIASurfaceRemote").is_file():
        print("SKIP iOS framebuffer: Simulator companions were not built")
    else:
        with tempfile.TemporaryDirectory(prefix="vmia-fb-", dir="/private/tmp") as directory:
            check(binary, Path(directory), args.cache.resolve() if args.cache else None,
                  args.metal_only, args.remote_metal, args.icon_first, args.auto_device, args.hid_only, args.icon_agent,
                  registered_icons=args.registered_icons, cross_process_icons=args.cross_process_icons,
                  async_icons=args.async_icons, swift_icons=args.swift_async_icons, swift_delivery=args.swift_delivery)
