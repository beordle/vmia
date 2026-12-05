#!/bin/sh
# Run Alpine's daemon in the same VMIA instance as the desktop command.
set -eu
chmod 755 /run/udev
[ -d /run/udev/data ] || mkdir /run/udev/data
if [ "${1:-}" = --daemon ]; then
    exec /sbin/udevd
fi
/sbin/udevd &
daemon=$!
cleanup() {
    kill "$daemon" 2>/dev/null || :
    wait "$daemon" 2>/dev/null || :
}
trap cleanup EXIT
trap 'exit 143' TERM
trap 'exit 130' INT

attempt=0
while [ "$attempt" -lt 100 ]; do
    if [ -S /run/udev/control ]; then
        "$@"
        exit
    fi
    kill -0 "$daemon" 2>/dev/null || break
    sleep 0.05
    attempt=$((attempt + 1))
done
printf '%s\n' 'vmia: guest udevd did not start' >&2
exit 1
