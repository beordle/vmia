#!/bin/sh
# ReDroid 10 ARM64 smoke check on macOS Hypervisor.framework.
# Usage: sh tests/android/run_redroid_hv.sh VMIA REDROID_ROOTFS [VCPUS]
# Set VMIA_ANDROID_TRACE=1 to record the shared Binder trace in the state directory.
set -eu
if [ "$#" -lt 2 ] || [ "$#" -gt 3 ]; then
    echo 'usage: run_redroid_hv.sh VMIA REDROID_ROOTFS [VCPUS]' >&2
    exit 2
fi
vmia=$1
root=$2
vcpus=${3:-4}
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
state=$(mktemp -d /tmp/vmia-redroid-hv.XXXX)
echo "$state"
export VMIA_HOME="$state"
mkdir -p "$state/upper/vendor" "$state/probe"
cp -cRp "$root/system" "$state/system"
zig cc -target aarch64-linux-musl -static -fPIE -pie -O2 -Wall -Wextra -Werror \
    "$here/launch_tmpfs_init.c" -o "$state/probe/launch-tmpfs-init"
python3 - "$root" "$state" <<'PY'
from pathlib import Path
import sys

root, state = (Path(p) for p in sys.argv[1:])
system = state / 'system/build.prop'
text = system.read_text()
text = text.replace('ro.product.cpu.abilist=arm64-v8a,armeabi-v7a,armeabi',
                    'ro.product.cpu.abilist=arm64-v8a')
text = text.replace('ro.product.cpu.abilist32=armeabi-v7a,armeabi', 'ro.product.cpu.abilist32=')
text = '\n'.join(line for line in text.splitlines()
                 if not line.startswith('ro.product.first_api_level='))
system.write_text(text + '\nro.product.first_api_level=27\n')
for name in ('default.prop', 'build.prop'):
    text = (root / 'vendor' / name).read_text()
    text = text.replace('ro.zygote=zygote64_32', 'ro.zygote=zygote64')
    text = text.replace('ro.vendor.product.cpu.abilist=arm64-v8a,armeabi-v7a,armeabi',
                        'ro.vendor.product.cpu.abilist=arm64-v8a')
    text = text.replace('ro.vendor.product.cpu.abilist32=armeabi-v7a,armeabi',
                        'ro.vendor.product.cpu.abilist32=')
    text = text.replace('ro.product.first_api_level=29', 'ro.product.first_api_level=27')
    if name == 'build.prop':
        text += '\nro.hardware.egl=swiftshader\nro.hardware.gralloc=redroid\nro.hardware.vulkan=pastel\n'
    (state / 'upper/vendor' / name).write_text(text)
primary = (root / 'init.zygote64_32.rc').read_text().split('service zygote_secondary ', 1)[0]
(state / 'upper/init.zygote64.rc').write_text(primary)
PY
set -- "$vmia" run --name redroid --engine hv --debug aarch64-4k --debug "hv-vcpus=$vcpus"
if [ "${VMIA_ANDROID_TRACE:-0}" = 1 ]; then set -- "$@" --trace=binder; fi
"$@" \
    --root "$root:ro" --upper "$state/upper" -v "$state/system:/system:immutable" \
    -v "$state/probe:/boot-probe:ro" /boot-probe/launch-tmpfs-init /init \
    androidboot.hardware=redroid androidboot.redroid_gpu_mode=guest >"$state/boot.log" 2>&1 &
runner=$!
trap '"$vmia" stop redroid >"$state/stop.log" 2>&1 || true' EXIT
sleep 20
i=0
while [ "$i" -lt 200 ] && kill -0 "$runner" 2>/dev/null; do
    code=0
    value=$(timeout -s KILL 4 "$vmia" exec redroid /system/bin/getprop sys.boot_completed \
        2>>"$state/exec.err") || code=$?
    printf 'status=%s sys.boot_completed=%s\n' "$code" "$value" >>"$state/boot-completed.log"
    if [ "$code" -eq 0 ] && [ "$value" = 1 ]; then
        "$vmia" exec redroid /system/bin/getprop sys.boot_completed 2>>"$state/exec.err"
        if [ "${VMIA_ANDROID_TRACE:-0}" = 1 ]; then
            timeout -s KILL 15 "$vmia" exec redroid /system/bin/cat /proc/binder/stats \
                >"$state/binder-stats.log" 2>>"$state/exec.err" || true
            timeout -s KILL 15 "$vmia" exec redroid /system/bin/cat /proc/binder/trace \
                >"$state/binder-trace.log" 2>>"$state/exec.err" || true
        fi
        trap - EXIT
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
tail -4 "$state/boot-completed.log"
exit 1
