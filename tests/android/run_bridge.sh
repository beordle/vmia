#!/bin/sh
# The native bridge on Android 10 (runtime/refactor/60-native-bridge.md, section 12, step 1): an
# application whose only library is arm64's (bridge_app/) runs on the x86-64 ReDroid image with the
# bridge laid over it, and on the arm64 image, and must print the same.
# Usage: sh tests/android/run_bridge.sh VMIA X86_64_ROOTFS ARM64_ROOTFS [bridge|arm64|absent]...
# The roots are the images' layers unpacked by unpack_layer.py. They are read only: what a run
# changes goes to an upper layer in the state directory, and /data is a tmpfs.
#   bridge  the x86-64 image with the bridge, vmia run --isa aarch64
#   arm64   the arm64 image, wholly translated
#   absent  the x86-64 image with the bridge, without --isa: it boots, and loading the library fails
# Without modes: bridge and arm64, and the comparison. A run without the images, or without a JDK or
# aapt, says SKIPPED and why, and passes.
# VMIA_ANDROID_R8 names an r8.jar; without it, R8 8.5.35 is fetched from Google's Maven repository.
# VMIA_ANDROID_BOOT_SECONDS bounds each wait for sys.boot_completed (default 600).
# VMIA_ANDROID_STABLE_SECONDS waits this long after it before the install (default 20).
# VMIA_ANDROID_RUN_OPTIONS adds options to each `vmia run`.
# VMIA_ANDROID_STATE=DIR keeps the state directory (logs, the application, the translations), and
# takes the application and R8 a run left there; without it the directory is removed on success.
set -eu
skip() {
    echo "run_bridge.sh: SKIPPED ($1)"
    exit 0
}
[ $# -ge 3 ] || { echo 'usage: run_bridge.sh VMIA X86_64_ROOTFS ARM64_ROOTFS [bridge|arm64|absent]...' >&2; exit 2; }
vmia=$1 x86=$2 arm=$3
shift 3
[ $# -gt 0 ] || set -- bridge arm64
for mode in "$@"; do
    case $mode in bridge | arm64 | absent) ;; *) echo "unknown mode: $mode" >&2; exit 2 ;; esac
done
[ -x "$x86/system/bin/app_process64" ] || skip "no unpacked x86-64 ReDroid 10 image at $x86"
[ -x "$arm/system/bin/app_process64" ] || skip "no unpacked arm64 ReDroid 10 image at $arm"
for tool in javac jarsigner keytool aapt; do command -v $tool >/dev/null 2>&1 || skip "no $tool"; done
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
boot_seconds=${VMIA_ANDROID_BOOT_SECONDS:-600}
stable=${VMIA_ANDROID_STABLE_SECONDS:-20}
kept=${VMIA_ANDROID_STATE:-}
if [ -n "$kept" ]; then
    mkdir -p "$kept"
    state=$(CDPATH= cd -- "$kept" && pwd)
else
    state=$(mktemp -d /tmp/vmia-bridge.XXXX)
fi
echo "$state"
export VMIA_HOME="$state/home"
mkdir -p "$VMIA_HOME" "$state/probe-x86_64" "$state/probe-aarch64"

r8=${VMIA_ANDROID_R8:-$state/r8.jar}
if [ ! -f "$r8" ]; then
    curl -fsSL -o "$r8" https://dl.google.com/dl/android/maven2/com/android/tools/r8/8.5.35/r8-8.5.35.jar ||
        skip 'R8 cannot be fetched: set VMIA_ANDROID_R8'
fi
[ -n "${VMIA_ANDROID_R8:-}" ] ||
    echo "4733945987ee0a840fafc34080b135259e01678412e07212b23f706334290294  $r8" | sha256sum -c - >/dev/null
sh "$here/bridge_app/build.sh" "$state/app" "$x86/system/framework/framework-res.apk" "$r8"
for arch in x86_64 aarch64; do
    "${ZIG:-zig}" cc -target $arch-linux-musl -static -fPIE -pie -O2 -Wall -Wextra -Werror \
        "$here/launch_tmpfs_init.c" -o "$state/probe-$arch/launch-tmpfs-init"
    cp "$state/app/bridge_app.apk" "$state/probe-$arch/bridge_app.apk"
done

runner=
name=
finish() {
    [ -n "$runner" ] || return 0
    "$vmia" stop "$name" >"$state/stop.log" 2>&1 || true
    wait "$runner" 2>/dev/null || true
    runner=
}
trap finish EXIT
guest() { # SECONDS COMMAND...: in the instance
    guest_seconds=$1
    shift
    timeout -s KILL "$guest_seconds" "$vmia" exec "$name" "$@"
}

# A copy of the image's PATH in the upper layer, to edit.
copy_up() { # UPPER ROOT PATH
    [ -f "$1/$3" ] && return 0
    mkdir -p "$1/$(dirname "$3")"
    cp -p "$2/$3" "$1/$3"
}

run_mode() { # MODE
    mode=$1
    root=$x86 arch=x86_64 isa=
    case $mode in
        bridge) isa='--isa aarch64' ;;
        arm64) root=$arm arch=aarch64 ;;
    esac
    upper=$state/upper-$mode
    rm -rf "$state/upper-$mode"
    mkdir -p "$upper"
    [ "$mode" = arm64 ] || sh "$here/../../runtime/tools/build_android_bridge.sh" "$upper" "$x86" "$arm" >"$state/$mode.build.log"
    # What run_redroid_shadow.sh changes in the image's properties: no display, and software rendering.
    for file in vendor/default.prop vendor/build.prop; do
        copy_up "$upper" "$root" $file
        sed -i 's/ro.product.first_api_level=29/ro.product.first_api_level=27/' "$upper/$file"
    done
    printf '%s\n' ro.hardware.egl=swiftshader ro.hardware.gralloc=redroid ro.hardware.vulkan=pastel \
        debug.stagefright.ccodec=1 ro.hardware.gatekeeper=redroid >>"$upper/vendor/build.prop"
    name=vmia-bridge-$mode
    # shellcheck disable=SC2086 # the options are words
    "$vmia" run --name "$name" --allow-setuid $isa ${VMIA_ANDROID_RUN_OPTIONS:-} --root "$root:ro" --upper "$upper" \
        -v "$state/probe-$arch:/boot-probe:ro" /boot-probe/launch-tmpfs-init /init androidboot.hardware=redroid \
        >"$state/$mode.boot.log" 2>&1 &
    runner=$!
    started=$(date +%s)
    until [ "$(guest 20 /system/bin/getprop sys.boot_completed 2>>"$state/$mode.exec.err")" = 1 ]; do
        if ! kill -0 "$runner" 2>/dev/null; then
            echo "$mode: the instance ended before sys.boot_completed" >&2
            tail -20 "$state/$mode.boot.log" >&2
            exit 1
        fi
        if [ $(($(date +%s) - started)) -ge "$boot_seconds" ]; then
            guest 60 /system/bin/logcat -d -v threadtime >"$state/$mode.logcat.log" 2>&1 || true
            echo "$mode: no sys.boot_completed in $boot_seconds s" >&2
            exit 1
        fi
        sleep 3
    done
    echo "$mode: sys.boot_completed=1 after $(($(date +%s) - started)) s"
    # An install that ends before the backup service has started is never finished by Android 10's package
    # manager: it asks that service, which does not answer yet. So a moment later, and again if need be.
    sleep "$stable"
    for attempt in 1 2 3; do
        guest 120 /system/bin/pm install -r /boot-probe/bridge_app.apk >"$state/$mode.install.log" 2>&1 || true
        ! grep -q '^Success' "$state/$mode.install.log" || break
        echo "$mode: attempt $attempt to install did not end"
    done
    if ! grep -q '^Success' "$state/$mode.install.log"; then
        cat "$state/$mode.install.log" >&2
        guest 60 /system/bin/logcat -d -v threadtime >"$state/$mode.logcat.log" 2>&1 || true
        echo "$mode: the application does not install" >&2
        exit 1
    fi
    # `am` is a Java program: it needs what init gives its own (BOOTCLASSPATH, ANDROID_ROOT, ...), which
    # `vmia exec` does not.
    environment=$(awk '$1 == "export" { print "-e " $2 "=" $3 }' "$root/init.environ.rc")
    # shellcheck disable=SC2086 # words: no value has a space
    timeout -s KILL 600 "$vmia" exec $environment "$name" /system/bin/am instrument -w org.vmia.bridgeapp/.BridgeTest >"$state/$mode.out" 2>&1 || true
    guest 60 /system/bin/logcat -d -v threadtime >"$state/$mode.logcat.log" 2>&1 || true
    guest 30 /system/bin/dumpsys package org.vmia.bridgeapp >"$state/$mode.package.log" 2>&1 || true
    finish
    if [ "$mode" = absent ]; then
        if ! grep -q 'UnsatisfiedLinkError' "$state/absent.out" || ! grep -q 'vmia-bridge: no /dev/vmia-isa' "$state/absent.logcat.log"; then
            cat "$state/absent.out" >&2
            echo 'absent: the library should fail to load, and the log say why' >&2
            exit 1
        fi
        echo 'absent: the image boots, and the library does not load: ok'
    elif ! grep -q '^INSTRUMENTATION_RESULT: finished=true' "$state/$mode.out"; then
        cat "$state/$mode.out" >&2
        echo "$mode: the application did not finish (see $state/$mode.logcat.log)" >&2
        exit 1
    else
        # A Bundle's order is its hash table's.
        LC_ALL=C sort "$state/$mode.out" >"$state/$mode.results"
        echo "$mode: the application finished, $(grep -c '^INSTRUMENTATION_RESULT' "$state/$mode.out") results"
    fi
}
for mode in "$@"; do run_mode "$mode"; done
if [ -f "$state/bridge.results" ] && [ -f "$state/arm64.results" ]; then
    if ! cmp "$state/bridge.results" "$state/arm64.results"; then
        diff "$state/arm64.results" "$state/bridge.results" >&2 || true
        echo 'the application does not print the same on the arm64 image and through the bridge' >&2
        exit 1
    fi
    echo 'the application prints the same on the arm64 image and through the bridge'
fi
[ -n "$kept" ] || rm -rf "$state"
