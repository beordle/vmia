#!/bin/sh
# ReDroid 10 ARM64 smoke check on macOS Hypervisor.framework.
# Usage: sh tests/android/run_redroid_hv.sh VMIA REDROID_ROOTFS [VCPUS]
# VMIA_ANDROID_STABLE_SECONDS requires the same system_server after this interval.
# VMIA_ANDROID_CHECK_NETWORK=1 exercises the Android nc client through the instance gateway.
# VMIA_ANDROID_CHECK_USER=1 requires unlocked credential storage and saves guest diagnostics.
# VMIA_ANDROID_RECORD=waits or full writes a live recording to $state/boot.vmtrace.
# VMIA_ANDROID_CHECK_INTERNET=1 checks Internet DNS and verified HTTPS using the guest's libraries.
# Set VMIA_ANDROID_TRACE=1 to record the shared Binder trace in the state directory.
# Set VMIA_ANDROID_SCREENSHOT=1 to capture the display before the instance exits.
# VMIA_ANDROID_SCREENSHOT_TIMEOUT sets the capture deadline in seconds (default 90).
# VMIA_ANDROID_SCREENSHOT_DELAY waits after boot_completed before capture (default 0).
set -eu
if [ "$#" -lt 2 ] || [ "$#" -gt 3 ]; then
    echo 'usage: run_redroid_hv.sh VMIA REDROID_ROOTFS [VCPUS]' >&2
    exit 2
fi
vmia=$1
root=$2
vcpus=${3:-4}
stable=${VMIA_ANDROID_STABLE_SECONDS:-0}
case "$stable" in
    *[!0-9]*) echo 'invalid VMIA_ANDROID_STABLE_SECONDS' >&2; exit 2 ;;
esac
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
state=$(mktemp -d /tmp/vmia-redroid-hv.XXXX)
echo "$state"
export VMIA_HOME="$state"
mkdir -p "$state/probe"
if [ "${VMIA_ANDROID_CHECK_INTERNET:-0}" = 1 ]; then
    : "${ANDROID_NDK_HOME:?set ANDROID_NDK_HOME for the guest HTTPS probe}"
    clang="$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/darwin-x86_64/bin/clang"
    arch -arm64 "$clang" --target=aarch64-linux-android29 -O2 -Wall -Wextra -Werror \
        "$here/internet.c" "$root/system/lib64/libssl.so" "$root/system/lib64/libcrypto.so" \
        -o "$state/probe/internet"
fi
# The two large read-only partitions remain file-backed. Pack the small
# init ramdisk so VMIA can use a fresh tmpfs upper for the root mount.
cp -cRp "$root" "$state/root"
mv "$state/root/system" "$state/system"
mv "$state/root/vendor" "$state/vendor"
mkdir "$state/root/system" "$state/root/vendor"
zig cc -target aarch64-linux-musl -static -fPIE -pie -O2 -Wall -Wextra -Werror \
    "$here/launch_tmpfs_init.c" -o "$state/probe/launch-tmpfs-init"
python3 -B - "$state" "$here/../../runtime/tools" <<'PY'
from pathlib import Path
import sys
sys.path.insert(0, sys.argv[2])
from pack_rootfs import pack_rootfs

state = Path(sys.argv[1])
root = state / 'root'
if (state / 'system').is_symlink() or (state / 'vendor').is_symlink():
    raise ValueError('expected unpacked system and vendor directories')
system = state / 'system/build.prop'
text = system.read_text()
text = text.replace('ro.product.cpu.abilist=arm64-v8a,armeabi-v7a,armeabi',
                    'ro.product.cpu.abilist=arm64-v8a')
text = text.replace('ro.product.cpu.abilist32=armeabi-v7a,armeabi', 'ro.product.cpu.abilist32=')
text = '\n'.join(line for line in text.splitlines()
                 if not line.startswith('ro.product.first_api_level='))
# ReDroid 10 has no camera HAL and its ARM32 cameraserver cannot run on
# the AArch64-only profile. Use Android's no-camera path in both CameraBase
# and CameraManager. Keep the APKs and their BOOT_COMPLETED receivers intact.
with (state / 'system/bin/cameraserver').open('rb') as camera:
    camera32 = camera.read(5) == b'\x7fELF\x01'
if camera32:
    text += '\nconfig.disable_cameraservice=true'
    feature = state / 'system/etc/permissions/vmia-no-camera.xml'
    feature.write_text('<permissions>\n'
                       '    <unavailable-feature name="android.hardware.camera" />\n'
                       '</permissions>\n')
    rc = state / 'system/etc/init/cameraserver.rc'
    rc.write_text(rc.read_text().rstrip() + '\n    disabled\n')
system.write_text(text + '\nro.product.first_api_level=27\n')
for name in ('default.prop', 'build.prop'):
    text = (state / 'vendor' / name).read_text()
    text = text.replace('ro.zygote=zygote64_32', 'ro.zygote=zygote64')
    text = text.replace('ro.vendor.product.cpu.abilist=arm64-v8a,armeabi-v7a,armeabi',
                        'ro.vendor.product.cpu.abilist=arm64-v8a')
    text = text.replace('ro.vendor.product.cpu.abilist32=armeabi-v7a,armeabi',
                        'ro.vendor.product.cpu.abilist32=')
    text = text.replace('ro.product.first_api_level=29', 'ro.product.first_api_level=27')
    if name == 'build.prop':
        text += ('\nro.hardware.egl=swiftshader\nro.hardware.gralloc=redroid\n'
                 'ro.hardware.vulkan=pastel\ndebug.stagefright.ccodec=1\n')
    (state / 'vendor' / name).write_text(text)
primary = (root / 'init.zygote64_32.rc').read_text().split('service zygote_secondary ', 1)[0]
(root / 'init.zygote64.rc').write_text(primary)
pack_rootfs(root, state / 'init.pack', ['.'])

def patch_instruction(path, offset, before, after):
    data = bytearray(path.read_bytes())
    if data[offset:offset + len(before)] != before:
        raise RuntimeError(f'unrecognized ReDroid 10 binary: {path} at {offset:#x}')
    data[offset:offset + len(after)] = after
    path.write_bytes(data)

# ReDroid's 32-bit OMX service cannot run in this 64-bit guest. Its 64-bit
# client otherwise waits forever for IOmxStore and stalls SystemUI. Let the
# existing null-service handling run, while Codec2 provides software codecs.
patch_instruction(state / 'system/lib64/android.hardware.media.omx@1.0.so',
                  0x66ed0, bytes.fromhex('e1030032'), bytes.fromhex('e1031f2a'))

# This ReDroid vold build ignores SIGCHLD and cannot reap the FUSE helper.
# Restore its normal wait path; VMIA still implements Linux wait semantics.
patch_instruction(state / 'system/bin/vold',
                  0x2707e, bytes.fromhex('0032'), bytes.fromhex('1f2a'))
PY
set -- "$vmia" run --name redroid --engine hv --debug aarch64-4k --debug psi-5.10 --debug boot-clock --debug "hv-vcpus=$vcpus"
if [ "${VMIA_ANDROID_TRACE:-0}" = 1 ]; then set -- "$@" --trace=binder; fi
case "${VMIA_ANDROID_RECORD:-off}" in
    off) ;;
    waits) set -- "$@" --record "$state/boot.vmtrace" ;;
    full) set -- "$@" --record "$state/boot.vmtrace" --record-full ;;
    *) echo 'VMIA_ANDROID_RECORD must be off, waits or full' >&2; exit 2 ;;
esac
"$@" \
    --root "$state/init.pack:rw" -v "$state/system:/system:immutable" -v "$state/vendor:/vendor:immutable" \
    -v "$state/probe:/boot-probe:ro" /boot-probe/launch-tmpfs-init /init \
    androidboot.hardware=redroid androidboot.redroid_gpu_mode=guest >"$state/boot.log" 2>&1 &
runner=$!
trap '"$vmia" stop redroid >"$state/stop.log" 2>&1 || true' EXIT
# The executable name remains app_process64 after Zygote forks. Inspect the
# leader's comm to distinguish system_server from other UID 1000 processes.
server_identity() {
    timeout -s KILL 20 "$vmia" exec redroid /system/bin/ps -A -o PID,PPID,UID,NAME \
        >"$state/ps-$1" 2>>"$state/exec.err" || return 1
    for candidate in $(awk '$3 == 1000 && $2 > 1 {print $1}' "$state/ps-$1"); do
        name=$(timeout -s KILL 15 "$vmia" exec redroid /system/bin/cat "/proc/$candidate/comm" \
            2>>"$state/exec.err") || continue
        if [ "$name" = system_server ]; then
            awk -v pid="$candidate" '$1 == pid {print $1, $2}' "$state/ps-$1"
            return 0
        fi
    done
    return 1
}

boot_complete() {
    code=0
    value=$(timeout -s KILL 15 "$vmia" exec redroid /system/bin/getprop sys.boot_completed \
        2>>"$state/exec.err") || code=$?
    printf '%s status=%s sys.boot_completed=%s\n' "$(date +%s)" "$code" "$value" >>"$state/boot-completed.log"
    [ "$code" -eq 0 ] && [ "$value" = 1 ]
}

sleep 20
i=0
while [ "$i" -lt 200 ] && kill -0 "$runner" 2>/dev/null; do
    if boot_complete; then
        if [ "${VMIA_ANDROID_CHECK_NETWORK:-0}" = 1 ]; then
            python3 -B "$here/check_network.py" "$vmia" >"$state/network.log" 2>&1 || {
                cat "$state/network.log" >&2
                exit 1
            }
        fi
        if [ "${VMIA_ANDROID_CHECK_INTERNET:-0}" = 1 ]; then
            timeout -s KILL 45 "$vmia" exec redroid /boot-probe/internet >"$state/internet.log" 2>&1 &&
                grep -q '^HTTPS https://example.com/ 200 Example Domain' "$state/internet.log" || {
                cat "$state/internet.log" >&2
                exit 1
            }
        fi
        if [ "$stable" -gt 0 ]; then
            server_identity before >"$state/server-before"
            sleep "$stable"
            # Save guest evidence before rejecting a missing or restarted server.
            server_identity after >"$state/server-after" || true
            if [ "${VMIA_ANDROID_CHECK_USER:-0}" = 1 ]; then
                timeout -s KILL 15 "$vmia" exec redroid /system/bin/getprop sys.user.0.ce_available \
                    >"$state/ce-available" 2>>"$state/exec.err"
                timeout -s KILL 15 "$vmia" exec redroid /system/bin/cat /proc/binder/stats \
                    >"$state/binder-stats.log" 2>>"$state/exec.err"
                timeout -s KILL 15 "$vmia" exec redroid /system/bin/logcat -b events -b crash -b system -d \
                    >"$state/guest.log" 2>>"$state/exec.err"
                # Preserve stacks before the instance's tmpfs disappears.
                timeout -s KILL 15 "$vmia" exec redroid /system/bin/sh -c '
                    for f in /data/anr/anr_*; do
                        if [ -f "$f" ]; then /system/bin/cat "$f"; fi
                    done' >"$state/anr.txt" 2>>"$state/exec.err" || true
            fi
            timeout -s KILL 15 "$vmia" exec redroid /system/bin/ls /data/system/dropbox \
                >"$state/dropbox.log" 2>>"$state/exec.err"
            if ! cmp "$state/server-before" "$state/server-after"; then
                timeout -s KILL 15 "$vmia" exec redroid /system/bin/sh -c '
                    for f in /data/system/dropbox/system_server_*@*; do
                        case "$f" in
                            *watchdog*|*crash*) case "$f" in
                                *.gz) /system/bin/zcat "$f" ;;
                                *) /system/bin/cat "$f" ;;
                            esac ;;
                        esac
                    done' >"$state/server-failure.txt" 2>>"$state/exec.err" || true
                exit 1
            fi
            if [ "${VMIA_ANDROID_CHECK_USER:-0}" = 1 ]; then grep -qx true "$state/ce-available"; fi
            if grep -E '^system_server_(watchdog|crash|native_crash)@' "$state/dropbox.log" >&2; then exit 1; fi
        fi
        boot_complete || exit 1
        printf '%s\n' "$value"
        if [ "${VMIA_ANDROID_SCREENSHOT:-0}" = 1 ]; then
            sleep "${VMIA_ANDROID_SCREENSHOT_DELAY:-0}"
            screen_status=0
            timeout -s KILL "${VMIA_ANDROID_SCREENSHOT_TIMEOUT:-90}" "$vmia" exec redroid /system/bin/screencap -p \
                >"$state/android-screen.png" 2>>"$state/exec.err" || screen_status=$?
            if [ "$screen_status" -eq 0 ] &&
               [ "$(file -b --mime-type "$state/android-screen.png")" != image/png ]; then
                screen_status=1
            fi
            printf 'screencap_status=%s\n' "$screen_status" >"$state/screenshot-status.log"
            timeout -s KILL 15 "$vmia" exec redroid /system/bin/cat /proc/binder/stats \
                >"$state/screenshot-binder-stats.log" 2>>"$state/exec.err" || true
        fi
        if [ "${VMIA_ANDROID_TRACE:-0}" = 1 ]; then
            timeout -s KILL 15 "$vmia" exec redroid /system/bin/cat /proc/binder/stats \
                >"$state/binder-stats.log" 2>>"$state/exec.err" || true
            timeout -s KILL 15 "$vmia" exec redroid /system/bin/cat /proc/binder/trace \
                >"$state/binder-trace.log" 2>>"$state/exec.err" || true
        fi
        if [ "${VMIA_ANDROID_SCREENSHOT:-0}" = 1 ] && [ "$screen_status" -ne 0 ]; then exit 1; fi
        exit 0
    fi
    sleep 3
    i=$((i + 1))
done
if [ "${VMIA_ANDROID_TRACE:-0}" = 1 ]; then
    timeout -s KILL 15 "$vmia" exec redroid /system/bin/cat /proc/binder/stats \
        >"$state/binder-stats.log" 2>>"$state/exec.err" || true
    timeout -s KILL 15 "$vmia" exec redroid /system/bin/cat /proc/binder/trace \
        >"$state/binder-trace.log" 2>>"$state/exec.err" || true
fi
tail -4 "$state/boot.log" "$state/boot-completed.log"
exit 1
