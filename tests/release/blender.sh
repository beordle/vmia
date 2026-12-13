#!/bin/sh
# VMIA_HOME is the dedicated, per-target Alpine cache. The CLI and scene are fresh on every run.
set -eu
vmia=${1:?usage: blender.sh VMIA}
: "${VMIA_HOME:?set VMIA_HOME to a dedicated Blender cache directory}"
root=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM

mkdir -p "$VMIA_HOME" "$work/scene" "$work/out"
cp "$root/docs/blender/scene.py" "$root/tests/release/verify_frame.py" "$work/scene/"
if [ ! -f "$VMIA_HOME/installed" ]; then
    "$vmia" shell -- apk add --no-cache blender-headless
    touch "$VMIA_HOME/installed"
fi

# A file can be saved before an exit crash. Require both the command status and
# confirmation from Blender after it reopens this run's frame.
render() {
    log=$work/render.log
    "$@" /usr/bin/blender-headless -b --factory-startup -t 1 --python-exit-code 1 \
        -P /scene/scene.py -o '/out/frame_####' -f 1 -P /scene/verify_frame.py -- --small >"$log" ||
        { status=$?; tail -n 20 "$log" >&2; exit "$status"; }
    grep -Fx 'BLENDER_FRAME_OK 96x64' "$log" || { tail -n 20 "$log" >&2; exit 1; }
}

echo "Testing Blender with $vmia"
render "$vmia" shell --egress deny -v "$work/scene:/scene:ro" -v "$work/out:/out" --
test -s "$work/out/frame_0001.png"
