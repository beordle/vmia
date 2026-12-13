#!/bin/sh
# Run both release modules in Node against the same Alpine files used by the Linux job.
set -eu
vmia=${1:?usage: blender_wasm.sh VMIA WASM_DIRECTORY}
modules=${2:?missing Wasm directory}
: "${VMIA_HOME:?use the installation prepared by blender.sh}"
root=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM

# Export the guest view (including packages) without the host home or a prior frame.
"$vmia" shell --egress deny -w / -- /bin/busybox tar -cf - bin etc lib sbin usr var tmp >"$work/root.tar"
mkdir "$work/t" "$work/scene" "$work/out"
cp "$root/docs/blender/scene.py" "$root/tests/release/verify_frame.py" "$work/scene/"
"${ZIG:-zig}" cc -target x86_64-linux-musl -O2 -pthread -static "$root/tests/matrix/threads_test.c" -o "$work/t/threads_test"
source_file="$root/tests/linux/dlopen.c"
"${ZIG:-zig}" cc -target x86_64-linux-musl -O1 -dynamic -fPIE -pie "$source_file" -o "$work/t/dlopen"
"${ZIG:-zig}" cc -target x86_64-linux-musl -O1 -shared -fPIC -DLIBRARY_VALUE=1 "$source_file" -o "$work/t/libdlopen.so"
i=0
while [ "$i" -le 160 ]; do
    cp "$work/t/libdlopen.so" "$work/t/libdlopen.so.$i"
    i=$((i + 1))
done
COPYFILE_DISABLE=1 tar -rf "$work/root.tar" -C "$work" t scene out
python3 "$root/runtime/tools/pack_rootfs.py" "$work/root.tar" "$work/root.pack"

guest() {
    node "$root/runtime/embed/js/node.mjs" --wasm "$modules/$module" \
        --image "blender=$work/root.pack" run --egress deny --root blender "$@"
}

for module in vmia.wasm vmia-mt.wasm; do
    echo "Checking dynamic loading, fork and Blender startup in $module"
    guest /t/dlopen /t/libdlopen.so many >"$work/dlopen.log"
    grep -Fx 'child value 1' "$work/dlopen.log"
    grep -Fx 'value 1' "$work/dlopen.log"
    guest /usr/bin/blender-headless --version >"$work/version.log"
    grep -E '^Blender [0-9]+\.[0-9]+' "$work/version.log"
done

echo "Checking shared memory and four guest threads in vmia-mt.wasm"
module=vmia-mt.wasm
guest /t/threads_test >"$work/threads.log"
grep -Fx 'THREADS_AND_MM_OK sum=400000 threads=4' "$work/threads.log"

if [ "${WASM_RENDER:-false}" = true ]; then
    failed=0
    for module in vmia.wasm vmia-mt.wasm; do
        echo "Rendering with $module"
        if guest /usr/bin/blender-headless -b --factory-startup -t 1 --python-exit-code 1 \
            -P /scene/scene.py -o '/out/frame_####' -f 1 -P /scene/verify_frame.py -- --small >"$work/render.log" &&
            grep -Fx 'BLENDER_FRAME_OK 96x64' "$work/render.log"; then
            continue
        fi
        tail -n 20 "$work/render.log" >&2
        failed=1
    done
    exit "$failed"
fi
