#!/usr/bin/env python3
"""Sync, repair, pack, or verify an iOS Simulator RuntimeRoot for the Android VMIA APK.

Solves three Android-specific pitfalls that break iOS 26 apps if a RuntimeRoot is
copied with standard tar/rsync or stripped too aggressively:
  1. Hardlinks (~43k files in iOS RuntimeRoot): Android SELinux blocks linkat() for
     untrusted_app (EACCES), causing tar on Android to drop hardlinked files silently
     or fail with Permission denied (breaking Maps localization, Settings, etc.).
     This tool always flattens hardlinks into independent regular files (tf.inodes.clear()).
  2. System/Cryptexes/OS/System/Library/PrivateFrameworks: Required by Safari/WebKit
     (SafariCore, MobileSafariUI, WebCore, ...); missing it causes MobileSafari SIGABRT
     in +[NSBundle(SafariCoreExtras) safari_safariInjectedBundleURL].
  3. System/Library/ExtensionKit (Extensions + ExtensionPoints): Required by Settings
     top-level row icons and WebKit BrowserEngine extensions (WebContentExtension.appex,
     NetworkingExtension.appex, GPUExtension.appex). When restored, LaunchServices
     caches (private/var/mobile/var/db/lsd/*.csstore) must be cleared so lsd re-indexes
     the extensions on next boot, and com.apple.pluginkit.pkd.plist should be enabled
     in /vmia-ui-daemons/.

Usage examples:
  # Verify an existing ios-full on emulator-5554
  python3 android/vmia-ios/sync_ios_rootfs.py --serial emulator-5554 --mode verify

  # Repair an existing ios-full on device (restores missing hardlinks, Cryptexes
  # PrivateFrameworks, ExtensionKit, enables pkd, clears stale lsd cache)
  python3 android/vmia-ios/sync_ios_rootfs.py --serial emulator-5554 --mode repair

  # Pack a flat, Android-safe tar.gz from local macOS iOS RuntimeRoot
  python3 android/vmia-ios/sync_ios_rootfs.py --mode pack --output /tmp/ios-rootfs-flat.tar.gz

  # Full push of a fresh RuntimeRoot into com.vmia.ios/files/ios-full
  python3 android/vmia-ios/sync_ios_rootfs.py --serial emulator-5554 --mode full
"""

from __future__ import annotations

import argparse
import glob
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path
from typing import Iterable, List, Optional, Sequence, Tuple

PACKAGE_NAME = "com.vmia.ios"
REMOTE_ROOTFS_REL = "files/ios-full"
REMOTE_TMP_TAR = "/data/local/tmp/vmia_rootfs_sync.tar.gz"

# Directories that MUST NEVER be omitted when packing/syncing for Android iOS UI.
REQUIRED_SUBTREES: Tuple[str, ...] = (
    "System/Cryptexes/OS/System/Library/PrivateFrameworks",
    "System/Library/ExtensionKit",
    "System/Library/Security/Certificates.bundle",
    "System/Library/OnBoardingBundles",
    "System/Library/CoreImage",
    "System/Library/ColorSync",
    "System/Library/TextInput",
    "System/Library/KeyboardLayouts",
    "System/Library/Fitness",
    "System/Library/Health/AvailableRegions",
    "System/Library/Health/Plugins",
    "System/Library/Health/FeedItemPlugins",
    "System/Library/AppIntents",
    "System/Library/Previews",
    "System/Library/Settings",
    "System/Library/SystemConfiguration",
    "System/Library/SystemStatus",
    "System/Library/DefaultsConfigurations",
    "System/Library/PreferenceManifests",
    "System/Library/Preferences",
    "System/Library/ControlCenter",
    "System/Library/SpringBoardPlugins",
    "System/Library/Snippets",
    "System/Library/Accounts",
)

# Optional heavy simulator-only directories that can be skipped with --slim
# without breaking SpringBoard, Settings, Safari, Photos, Maps, or Calendar.
SLIM_EXCLUDES: Tuple[str, ...] = (
    "System/Library/AccessibilityBundles",
    "System/Library/AssetsV2",
    "System/Library/Assistant",
    "System/Library/Audio",
    "System/Library/LinguisticData",
    "System/Library/Speech",
    "System/Library/VoiceServices",
)

# Verification probes (relative to RuntimeRoot) that catch the 3 historical regressions.
VERIFY_PROBES: Tuple[Tuple[str, str], ...] = (
    (
        "System/Cryptexes/OS/System/Library/PrivateFrameworks/SafariCore.framework/Info.plist",
        "Cryptexes PrivateFrameworks (SafariCore — prevents MobileSafari SIGABRT)",
    ),
    (
        "System/Cryptexes/OS/System/Library/PrivateFrameworks/MobileSafariUI.framework/Info.plist",
        "Cryptexes PrivateFrameworks (MobileSafariUI)",
    ),
    (
        "System/Library/ExtensionKit/Extensions/WebContentExtension.appex/com.apple.WebKit.WebContent",
        "ExtensionKit WebKit WebContentExtension.appex",
    ),
    (
        "System/Library/ExtensionKit/Extensions/NetworkingExtension.appex/com.apple.WebKit.Networking",
        "ExtensionKit WebKit NetworkingExtension.appex",
    ),
    (
        "System/Library/ExtensionKit/Extensions/GPUExtension.appex/com.apple.WebKit.GPU",
        "ExtensionKit WebKit GPUExtension.appex",
    ),
    (
        "System/Library/ExtensionKit/ExtensionPoints/com.apple.BrowserEngine.appexpt",
        "ExtensionKit BrowserEngine extension point",
    ),
    (
        "System/Library/Security/Certificates.bundle/Anchors.plist",
        "Root CA trust store (Certificates.bundle — required by trustd for HTTPS)",
    ),
    (
        "Applications/Maps.app/en.lproj/Localizable.strings",
        "Hardlinked localization resource (Maps.app en.lproj)",
    ),
    (
        "System/Library/OnBoardingBundles/com.apple.onboarding.news.bundle/Info.plist",
        "OnBoardingBundles (News privacy bundle — prevents NewsUI2 fatalError)",
    ),
    (
        "System/Library/OnBoardingBundles/com.apple.onboarding.healthapp.bundle/Info.plist",
        "OnBoardingBundles (Health privacy bundle — prevents blank Health screen)",
    ),
    (
        "System/Library/ControlCenter/Bundles/ConnectivityModule.bundle/Info.plist",
        "ControlCenter Bundles (Connectivity/Display/MediaControls modules)",
    ),
)


def find_adb(explicit: Optional[str]) -> str:
    if explicit:
        return explicit
    for env_key in ("ANDROID_HOME", "ANDROID_SDK_ROOT"):
        sdk = os.environ.get(env_key)
        if sdk:
            cand = os.path.join(sdk, "platform-tools", "adb")
            if os.path.isfile(cand) and os.access(cand, os.X_OK):
                return cand
    mac_default = os.path.expanduser("~/Library/Android/sdk/platform-tools/adb")
    if os.path.isfile(mac_default) and os.access(mac_default, os.X_OK):
        return mac_default
    which = shutil.which("adb")
    if which:
        return which
    raise SystemExit("ERROR: adb not found. Pass --adb or set ANDROID_HOME.")


def find_runtime_root(explicit: Optional[str]) -> Path:
    if explicit:
        p = Path(explicit)
        if not p.is_dir():
            raise SystemExit(f"ERROR: --runtime-root does not exist: {p}")
        return p
    patterns = [
        "/Library/Developer/CoreSimulator/Volumes/iOS_*/Library/Developer/CoreSimulator/Profiles/Runtimes/iOS*.simruntime/Contents/Resources/RuntimeRoot",
        "/Applications/Xcode.app/Contents/Developer/Platforms/iPhoneOS.platform/Library/Developer/CoreSimulator/Profiles/Runtimes/iOS.simruntime/Contents/Resources/RuntimeRoot",
    ]
    matches: List[str] = []
    for pat in patterns:
        matches.extend(glob.glob(pat))
    matches.sort()
    if not matches:
        raise SystemExit(
            "ERROR: No local macOS iOS Simulator RuntimeRoot found. Pass --runtime-root."
        )
    return Path(matches[-1])


def adb_cmd(adb: str, serial: Optional[str], *args: str) -> List[str]:
    cmd = [adb]
    if serial:
        cmd.extend(["-s", serial])
    cmd.extend(args)
    return cmd


def run_adb(
    adb: str,
    serial: Optional[str],
    *args: str,
    check: bool = True,
    capture: bool = False,
) -> subprocess.CompletedProcess[str]:
    cmd = adb_cmd(adb, serial, *args)
    return subprocess.run(
        cmd,
        check=check,
        text=True,
        stdout=subprocess.PIPE if capture else None,
        stderr=subprocess.PIPE if capture else None,
    )


def is_excluded(rel_posix: str, excludes: Sequence[str]) -> bool:
    for ex in excludes:
        if rel_posix == ex or rel_posix.startswith(ex + "/"):
            return True
    return False


def add_flat_path(tf: tarfile.TarFile, full_path: Path, rel_posix: str) -> None:
    """Add a file/dir/symlink to TarFile with hardlink deduplication disabled."""
    # Clearing tf.inodes forces tarfile to emit REGTYPE instead of LNKTYPE for
    # st_nlink > 1 files so Android tar never invokes linkat() (SELinux EACCES).
    tf.inodes.clear()
    tf.add(str(full_path), arcname=rel_posix, recursive=False)


def pack_flat_tar(
    runtime_root: Path,
    out_path: Path,
    subtrees: Optional[Sequence[str]] = None,
    only_hardlinks: bool = False,
    slim: bool = False,
    compresslevel: int = 1,
) -> Tuple[int, int]:
    """Pack RuntimeRoot (or selected subtrees / hardlinked files) into a flat tar.gz.

    Returns (file_count, hardlink_flattened_count).
    """
    excludes = SLIM_EXCLUDES if (slim and subtrees is None) else ()
    roots: List[Path] = []
    if subtrees:
        for st in subtrees:
            p = runtime_root / st
            if not p.exists():
                raise SystemExit(f"ERROR: Required subtree missing in RuntimeRoot: {p}")
            roots.append(p)
    else:
        for req in REQUIRED_SUBTREES:
            if not (runtime_root / req).is_dir():
                raise SystemExit(f"ERROR: Required subtree missing in RuntimeRoot: {runtime_root / req}")
        roots.append(runtime_root)

    file_count = 0
    hl_count = 0
    seen_dirs = set()

    def ensure_parent_dirs(tf: tarfile.TarFile, rel_posix: str) -> None:
        parts = rel_posix.split("/")[:-1]
        cur = ""
        for part in parts:
            cur = f"{cur}/{part}" if cur else part
            if cur not in seen_dirs:
                seen_dirs.add(cur)
                src_dir = runtime_root / cur
                if src_dir.is_dir() and not src_dir.is_symlink():
                    tf.add(str(src_dir), arcname=cur, recursive=False)

    with tarfile.open(str(out_path), "w:gz", compresslevel=compresslevel) as tf:
        for base in roots:
            for dirpath, dirnames, filenames in os.walk(str(base)):
                dp = Path(dirpath)
                rel_dir = dp.relative_to(runtime_root).as_posix()
                if rel_dir != "." and is_excluded(rel_dir, excludes):
                    dirnames[:] = []
                    continue

                if not only_hardlinks and rel_dir != "." and rel_dir not in seen_dirs:
                    ensure_parent_dirs(tf, rel_dir + "/_")
                    seen_dirs.add(rel_dir)
                    tf.add(str(dp), arcname=rel_dir, recursive=False)

                # Prune excluded subdirectories and preserve directory symlinks.
                kept_dirs = []
                for dn in dirnames:
                    sub = dp / dn
                    sub_rel = sub.relative_to(runtime_root).as_posix()
                    if is_excluded(sub_rel, excludes):
                        continue
                    if sub.is_symlink():
                        if not only_hardlinks:
                            ensure_parent_dirs(tf, sub_rel)
                            tf.add(str(sub), arcname=sub_rel, recursive=False)
                            file_count += 1
                    else:
                        kept_dirs.append(dn)
                dirnames[:] = kept_dirs

                for fn in filenames:
                    fp = dp / fn
                    rel = fp.relative_to(runtime_root).as_posix()
                    try:
                        st = os.lstat(fp)
                    except OSError:
                        continue
                    is_hl = (not fp.is_symlink()) and st.st_nlink > 1
                    if only_hardlinks and not is_hl:
                        continue
                    if only_hardlinks:
                        ensure_parent_dirs(tf, rel)
                    add_flat_path(tf, fp, rel)
                    file_count += 1
                    if is_hl:
                        hl_count += 1

    return file_count, hl_count


def push_and_extract(adb: str, serial: Optional[str], local_tar: Path, dry_run: bool) -> None:
    size_mb = local_tar.stat().st_size / (1024 * 1024)
    print(f"  Pushing {local_tar.name} ({size_mb:.1f} MB) -> {REMOTE_TMP_TAR}")
    if dry_run:
        return
    run_adb(adb, serial, "push", str(local_tar), REMOTE_TMP_TAR)
    try:
        print(f"  Extracting into {PACKAGE_NAME}/{REMOTE_ROOTFS_REL}...")
        run_adb(
            adb,
            serial,
            "shell",
            f"run-as {PACKAGE_NAME} tar -xzf {REMOTE_TMP_TAR} -C {REMOTE_ROOTFS_REL}",
        )
    finally:
        run_adb(adb, serial, "shell", f"rm -f {REMOTE_TMP_TAR}", check=False)


def ensure_pkd_and_clear_lsd(
    adb: str, serial: Optional[str], clear_lsd: bool, dry_run: bool
) -> None:
    print("  Ensuring pkd, chronod, linkd, siriactionsd, and medialibraryd are enabled in /vmia-ui-daemons/...")
    if not dry_run:
        run_adb(
            adb,
            serial,
            "shell",
            (
                f"run-as {PACKAGE_NAME} sh -c '"
                f"if [ -d {REMOTE_ROOTFS_REL}/vmia-ui-daemons ]; then "
                f"for p in com.apple.pluginkit.pkd.plist com.apple.chronod.plist com.apple.linkd.plist com.apple.siriactionsd.plist com.apple.medialibraryd.plist; do "
                f"if [ -f {REMOTE_ROOTFS_REL}/System/Library/LaunchDaemons/$p ]; then "
                f"cp {REMOTE_ROOTFS_REL}/System/Library/LaunchDaemons/$p {REMOTE_ROOTFS_REL}/vmia-ui-daemons/; fi; "
                f"done; fi; "
                f"if [ ! -s {REMOTE_ROOTFS_REL}/private/etc/resolv.conf ]; then "
                f"mkdir -p {REMOTE_ROOTFS_REL}/private/etc && "
                f"printf \"nameserver 8.8.8.8\\nnameserver 1.1.1.1\\n\" > {REMOTE_ROOTFS_REL}/private/etc/resolv.conf; fi'"
            ),
        )
        # Strip unserved Accessibility MachServices from /vmia-ui-daemons/com.apple.backboardd.plist
        # when BackBoard.axbundle is absent, preventing 20 x 1s AXBackBoardServer RPC timeouts.
        bb_path = f"{REMOTE_ROOTFS_REL}/vmia-ui-daemons/com.apple.backboardd.plist"
        bb_check = run_adb(
            adb,
            serial,
            "shell",
            (
                f"run-as {PACKAGE_NAME} sh -c '"
                f"if [ -f {bb_path} ] && [ ! -f {REMOTE_ROOTFS_REL}/System/Library/AccessibilityBundles/BackBoard.axbundle/BackBoard ]; then "
                f"cat {bb_path}; fi'"
            ),
            check=False,
            capture=True,
        )
        if bb_check.returncode == 0 and bb_check.stdout:
            import plistlib

            try:
                bb_dict = plistlib.loads(bb_check.stdout.encode("utf-8"))
                ms = bb_dict.get("MachServices")
                changed = False
                if isinstance(ms, dict):
                    for k in (
                        "com.apple.accessibility.AXBackBoardServer",
                        "com.apple.accessibility.gax.backboard",
                        "com.apple.iphone.axserver-systemwide",
                    ):
                        if k in ms:
                            ms.pop(k, None)
                            changed = True
                if changed:
                    print("  Stripping unserved AXBackBoardServer MachServices from /vmia-ui-daemons/com.apple.backboardd.plist...")
                    with tempfile.NamedTemporaryFile(suffix=".plist", delete=False) as tf_out:
                        plistlib.dump(bb_dict, tf_out, fmt=plistlib.FMT_XML)
                        tmp_plist = tf_out.name
                    try:
                        run_adb(adb, serial, "push", tmp_plist, "/data/local/tmp/vmia_bb.plist")
                        run_adb(
                            adb,
                            serial,
                            "shell",
                            f"run-as {PACKAGE_NAME} cp /data/local/tmp/vmia_bb.plist {bb_path} && rm -f /data/local/tmp/vmia_bb.plist",
                        )
                    finally:
                        try:
                            os.unlink(tmp_plist)
                        except OSError:
                            pass
            except Exception as exc:
                print(f"  [WARN] Could not sanitize {bb_path}: {exc}")
    if clear_lsd:
        print("  Clearing stale LaunchServices (.csstore) and IconsCache so lsd re-indexes extensions...")
        if not dry_run:
            run_adb(
                adb,
                serial,
                "shell",
                (
                    f"run-as {PACKAGE_NAME} sh -c '"
                    f"rm -rf {REMOTE_ROOTFS_REL}/private/var/mobile/var/db/lsd/* "
                    f"{REMOTE_ROOTFS_REL}/var/mobile/Library/Caches/com.apple.LaunchServices* "
                    f"{REMOTE_ROOTFS_REL}/var/mobile/Library/Caches/com.apple.IconsCache* 2>/dev/null || true'"
                ),
            )


def verify_device(adb: str, serial: Optional[str]) -> int:
    print(f"Verifying {PACKAGE_NAME}/{REMOTE_ROOTFS_REL} on device ({serial or 'default'})...")
    failures = 0
    for rel, desc in VERIFY_PROBES:
        res = run_adb(
            adb,
            serial,
            "shell",
            f"run-as {PACKAGE_NAME} test -e '{REMOTE_ROOTFS_REL}/{rel}' && echo OK || echo MISSING",
            check=False,
            capture=True,
        )
        ok = res.stdout.strip().endswith("OK")
        status = "PASS" if ok else "FAIL"
        print(f"  [{status}] {desc}")
        if not ok:
            print(f"         missing: {rel}")
            failures += 1

    # Check pkd, chronod, linkd, siriactionsd, and medialibraryd in /vmia-ui-daemons if that directory exists.
    for daemon_plist in (
        "com.apple.pluginkit.pkd.plist",
        "com.apple.chronod.plist",
        "com.apple.linkd.plist",
        "com.apple.siriactionsd.plist",
        "com.apple.medialibraryd.plist",
    ):
        res_d = run_adb(
            adb,
            serial,
            "shell",
            (
                f"run-as {PACKAGE_NAME} sh -c '"
                f"if [ ! -d {REMOTE_ROOTFS_REL}/vmia-ui-daemons ]; then echo SKIP; "
                f"elif [ -f {REMOTE_ROOTFS_REL}/vmia-ui-daemons/{daemon_plist} ]; then echo OK; "
                f"else echo MISSING; fi'"
            ),
            check=False,
            capture=True,
        )
        d_state = res_d.stdout.strip().splitlines()[-1] if res_d.stdout.strip() else "MISSING"
        if d_state == "OK":
            print(f"  [PASS] /vmia-ui-daemons/{daemon_plist} enabled")
        elif d_state == "SKIP":
            print("  [SKIP] /vmia-ui-daemons directory not present")
            break
        else:
            print(f"  [FAIL] /vmia-ui-daemons/{daemon_plist} missing")
            failures += 1

    # Check whether lsd csstore has indexed WebContentExtension.
    res_lsd = run_adb(
        adb,
        serial,
        "shell",
        (
            f"run-as {PACKAGE_NAME} sh -c '"
            f"found=0; for f in {REMOTE_ROOTFS_REL}/private/var/mobile/var/db/lsd/*csstore*; do "
            f"[ -f \"$f\" ] || continue; found=1; "
            f"c=$(grep -c WebContentExtension \"$f\" 2>/dev/null || echo 0); "
            f"echo \"$f:$c\"; done; [ \"$found\" = 0 ] && echo EMPTY'"
        ),
        check=False,
        capture=True,
    )
    lsd_out = res_lsd.stdout.strip()
    if lsd_out == "EMPTY":
        print("  [INFO] lsd csstore empty (will be rebuilt cleanly on next boot)")
    elif any(line.endswith(":0") for line in lsd_out.splitlines()):
        print("  [WARN] lsd csstore exists but WebContentExtension=0 — run --mode repair or clear lsd/*")
    else:
        print("  [PASS] lsd csstore indexes WebContentExtension")

    # Check ExtensionKit extension count.
    res_cnt = run_adb(
        adb,
        serial,
        "shell",
        f"run-as {PACKAGE_NAME} sh -c 'ls {REMOTE_ROOTFS_REL}/System/Library/ExtensionKit/Extensions 2>/dev/null | wc -l'",
        check=False,
        capture=True,
    )
    ext_cnt = res_cnt.stdout.strip()
    print(f"  [INFO] ExtensionKit/Extensions count: {ext_cnt}")

    if failures:
        print(f"\nVerification FAILED ({failures} missing item(s)). Run with --mode repair to fix.")
        return 1
    print("\nVerification PASSED.")
    return 0


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Pack, sync, repair, or verify iOS Simulator RuntimeRoot for Android VMIA."
    )
    parser.add_argument(
        "--mode",
        choices=("verify", "repair", "pack", "full"),
        default="verify",
        help="verify: audit device; repair: restore missing hardlinks + Cryptexes PrivateFrameworks + ExtensionKit; "
        "pack: create flat tar.gz locally; full: pack & push entire RuntimeRoot to device.",
    )
    parser.add_argument("--runtime-root", help="Path to macOS iOS Simulator RuntimeRoot (auto-detected if omitted).")
    parser.add_argument("--adb", help="Path to adb binary (auto-detected if omitted).")
    parser.add_argument("--serial", "-s", help="adb target serial (e.g. emulator-5554).")
    parser.add_argument("--output", "-o", help="Output .tar.gz path for --mode pack.")
    parser.add_argument("--slim", action="store_true", help="Exclude optional heavy simulator bloat in pack/full mode.")
    parser.add_argument(
        "--skip-hardlinks",
        action="store_true",
        help="In --mode repair, skip scanning/restoring all hardlinked files (only restore Cryptexes + ExtensionKit).",
    )
    parser.add_argument(
        "--keep-lsd-cache",
        action="store_true",
        help="Do not clear LaunchServices .csstore cache after repair/full sync.",
    )
    parser.add_argument("--dry-run", action="store_true", help="Show actions without pushing or modifying device.")
    args = parser.parse_args(argv)

    if args.mode == "verify":
        adb = find_adb(args.adb)
        return verify_device(adb, args.serial)

    runtime_root = find_runtime_root(args.runtime_root)
    print(f"Using RuntimeRoot: {runtime_root}")

    if args.mode == "pack":
        if not args.output:
            raise SystemExit("ERROR: --output is required for --mode pack.")
        out_path = Path(args.output)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        print(f"Packing flat Android-safe RuntimeRoot -> {out_path} (slim={args.slim})...")
        files, hls = pack_flat_tar(runtime_root, out_path, slim=args.slim)
        size_mb = out_path.stat().st_size / (1024 * 1024)
        print(f"Done: {files} entries ({hls} hardlinks flattened) -> {out_path} ({size_mb:.1f} MB)")
        return 0

    adb = find_adb(args.adb)

    with tempfile.TemporaryDirectory(prefix="vmia_ios_sync_") as tmpdir:
        tmp = Path(tmpdir)
        if args.mode == "repair":
            # 1. Required subtrees (Cryptexes PrivateFrameworks + ExtensionKit)
            req_tar = tmp / "required_subtrees.tar.gz"
            print(f"[1/3] Packing required subtrees: {', '.join(REQUIRED_SUBTREES)}")
            files, hls = pack_flat_tar(runtime_root, req_tar, subtrees=REQUIRED_SUBTREES)
            print(f"  Packed {files} entries ({hls} hardlinks flattened).")
            push_and_extract(adb, args.serial, req_tar, args.dry_run)

            # 2. All hardlinked files across RuntimeRoot (flattened)
            if not args.skip_hardlinks:
                hl_tar = tmp / "hardlinks_flat.tar.gz"
                print("[2/3] Scanning & packing all hardlinked files (flattened for Android SELinux)...")
                files, hls = pack_flat_tar(runtime_root, hl_tar, only_hardlinks=True)
                print(f"  Packed {files} flattened hardlinked files.")
                push_and_extract(adb, args.serial, hl_tar, args.dry_run)
            else:
                print("[2/3] Skipping full hardlink scan (--skip-hardlinks).")

            # 3. Enable pkd + clear stale lsd cache
            print("[3/3] Updating daemon config & caches...")
            ensure_pkd_and_clear_lsd(adb, args.serial, clear_lsd=not args.keep_lsd_cache, dry_run=args.dry_run)

        elif args.mode == "full":
            full_tar = tmp / "ios_rootfs_full_flat.tar.gz"
            print(f"[1/2] Packing full flat RuntimeRoot (slim={args.slim})...")
            files, hls = pack_flat_tar(runtime_root, full_tar, slim=args.slim)
            print(f"  Packed {files} entries ({hls} hardlinks flattened).")
            if not args.dry_run:
                run_adb(adb, args.serial, "shell", f"run-as {PACKAGE_NAME} mkdir -p {REMOTE_ROOTFS_REL}")
            push_and_extract(adb, args.serial, full_tar, args.dry_run)
            print("[2/2] Updating daemon config & caches...")
            ensure_pkd_and_clear_lsd(adb, args.serial, clear_lsd=not args.keep_lsd_cache, dry_run=args.dry_run)

    if not args.dry_run:
        return verify_device(adb, args.serial)
    return 0


if __name__ == "__main__":
    sys.exit(main())
