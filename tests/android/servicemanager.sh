#!/bin/sh
# Integration check using two executables from a prepared 64-bit Android rootfs.
# The ReDroid 10 ARM64 rootfs needs its flattened APEX modules exposed under /apex.
set -eu

if [ "$#" -ne 2 ]; then
    printf 'Usage: %s /path/to/vmia /path/to/android-rootfs\n' "$0" >&2
    exit 2
fi
worker=$1
root=$2
state=$(mktemp -d)
export VMIA_HOME=$state
running=0
cleanup() {
    status=$?
    if [ "$running" = 1 ]; then "$worker" stop service-manager >/dev/null 2>&1 || :; fi
    if [ "$status" = 0 ]; then
        rm -rf "$state"
    else
        printf 'Android service manager state saved at %s\n' "$state" >&2
    fi
}
trap cleanup EXIT
case "$(uname -s):$(uname -m)" in
    Linux:aarch64) set -- --debug aarch64-4k --debug engine=threaded-only ;;
    *) set -- ;;
esac

"$worker" run -d --name service-manager "$@" --root "$root:ro" /system/bin/servicemanager
running=1
timeout 15 "$worker" exec service-manager /system/bin/service list >"$state/services"
cat "$state/services"
grep -Eq '^Found [0-9]+ services:$' "$state/services"
