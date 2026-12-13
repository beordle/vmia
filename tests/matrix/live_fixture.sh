#!/bin/sh
# Single x86-64 userland for both workers. apk runs in vMIA without host privileges.
set -eu
out=$1
workloads=${2:-false}
packages="python3 nodejs"
if [ "$workloads" = true ]; then packages="$packages git"; fi
mkdir -p "$out/public" "$out/root"
python3 tests/matrix/live_handoff.py identity linux "$out" openssl
python3 tests/matrix/live_pages.py >"$out/native-pages.log"
cp tests/matrix/live_pages.py tests/matrix/handoff_soak.py tests/matrix/crash_after_commit.py tests/matrix/live_handoff.py runtime/tools/handoff.py "$out/public/"
sh runtime/tools/build_linux.sh "$out/linux" --arch x86_64
EXTRA_CFLAGS=-DVMIA_HANDOFF_PROFILE sh runtime/tools/build_windows.sh "$out/win"
cp "$out/win/vmia.exe" "$out/public/"
curl --retry 3 -fsSL -o "$out/base.tar.gz" \
    https://dl-cdn.alpinelinux.org/alpine/v3.21/releases/x86_64/alpine-minirootfs-3.21.3-x86_64.tar.gz
echo "1a694899e406ce55d32334c47ac0b2efb6c06d7e878102d1840892ad44cd5239  $out/base.tar.gz" | sha256sum -c -
tar -xzf "$out/base.tar.gz" -C "$out/root"
VMIA_HOME="$out/build-home" "$out/linux/vmia" run --root "$out/root:rw" \
    /sbin/apk add --no-cache --no-scripts $packages
test -x "$out/root/usr/bin/python3"
test -x "$out/root/usr/bin/node"
"${ZIG:-zig}" cc -target x86_64-linux-musl -O2 -fPIE -static -pie -Wl,-z,max-page-size=4096 \
    tests/matrix/counter.c -o "$out/root/usr/bin/counter"
cp tests/matrix/live_writer.* "$out/root/"
if [ "$workloads" = true ]; then
    src="$out/root/src"
    mkdir -p "$src"
    cp runtime/embed/web/*.mjs runtime/tools/pack_rootfs.py "$src/"
    cp tests/matrix/live_project.py tests/matrix/live_build.mjs "$out/root/"
    "${ZIG:-zig}" cc -target x86_64-linux-musl -Wall -Wextra -Werror -O2 -fPIE -static -pie \
        -Wl,-z,max-page-size=4096 tests/matrix/live_memory.c -o "$out/root/usr/bin/live_memory"
    # Native Linux reference. Run the same Alpine Node.js without a guest or a host installation.
    for job in project build memory; do
        mkdir -p "$out/native-$job"
        touch "$out/native-$job/stage-1" "$out/native-$job/stage-2"
    done
    (cd "$out/native-project"; python3 -B "$out/root/live_project.py" "$src") >"$out/project.expected"
    (cd "$out/native-build"; "$out/root/lib/ld-musl-x86_64.so.1" --library-path "$out/root/lib:$out/root/usr/lib" \
        "$out/root/usr/bin/node" "$out/root/live_build.mjs" "$src") >"$out/native-build.log"
    grep '^phase ' "$out/native-build.log" >"$out/build.expected"
    for n in 32 128 1024 1024-dense; do
        (cd "$out/native-memory"; "$out/root/usr/bin/live_memory" "$n") >"$out/memory-$n.expected"
    done
    cat "$out"/*.expected
fi
python3 runtime/tools/pack_rootfs.py "$out/root" "$out/public/guest.pack"
sha256sum "$out/public/guest.pack"
