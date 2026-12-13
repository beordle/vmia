#!/bin/sh
# Stage only the native Windows CLI and a known Linux ELF. No rootfs download.
set -eu
out=${1:?expected output directory}
mkdir -p "$out"
out=$(cd "$out" && pwd)
cd "$(dirname "$0")/../.."
build=$(mktemp -d)
trap 'rm -rf "$build"' EXIT
sh runtime/tools/release_artifact.sh windows-x86_64 preflight "$out"
python3 tests/release/verify_archive.py windows-x86_64 "$out/vmia-windows-x86_64.zip" preflight "$(git rev-parse HEAD)"
cp tests/release/guest_names.sh tests/release/windows_smoke.ps1 tests/release/windows_environment.ps1 tests/release/process_usage.py "$out/"
mkdir -p "$build/root/usr/bin"
"${ZIG:-zig}" cc -target x86_64-linux-musl -O2 -fPIE -static -pie \
    -Wl,-z,max-page-size=4096 tests/matrix/counter.c -o "$build/root/usr/bin/counter"
"${ZIG:-zig}" cc -target x86_64-linux-musl -O2 -Wall -Wextra -Werror -fPIE -static -pie \
    -Wl,-z,max-page-size=4096 tests/release/terminal_guest.c -o "$build/root/usr/bin/terminal"
"${ZIG:-zig}" cc -target x86_64-linux-musl -O2 -Wall -Wextra -Werror -fPIE -static -pie \
    -Wl,-z,max-page-size=4096 tests/release/overlay_fork.c -o "$build/root/usr/bin/overlay-fork"
"${ZIG:-zig}" cc -target x86_64-linux-musl -O2 -Wall -Wextra -Werror -fPIE -static -pie \
    -Wl,-z,max-page-size=4096 tests/release/guest_links.c -o "$build/root/usr/bin/guest-links"
if [ "$(uname -sm)" = "Linux x86_64" ]; then
    mkdir "$build/names"
    script=$PWD/tests/release/guest_names.sh
    (cd "$build/names" && sh "$script" linux)
    mkdir "$build/native"
    (cd "$build/native" && "$build/root/usr/bin/guest-links")
fi
"${ZIG:-zig}" cc -target x86_64-windows-gnu -std=c11 -O2 -Wall -Wextra -Werror \
    tests/release/windows_terminal.c -o "$out/terminal.exe"
# Pack the fixture so the launcher can hand over one read-only file handle.
# This requires no changes to directory permissions on the Windows host.
python3 runtime/tools/pack_rootfs.py "$build/root" "$out/counter.pack"
# A real donor running the same guest ABI. Only the isolated counter and its tick log cross hosts.
if [ "$(uname -sm)" = "Linux x86_64" ]; then
    sh runtime/tools/build_linux.sh "$build/donor" --arch x86_64
    for scenario in single pair; do
        set --
        if [ "$scenario" = pair ]; then set -- --fork; fi
        python3 tests/matrix/counter_migrate.py local --handoff "$@" --export "$out/linux-$scenario" \
            "$build/donor/vmia" "$out/counter.pack" shadow shadow
    done
fi
