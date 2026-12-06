#!/bin/sh
# The static fixture isolates exec/FD/wait from dyld. The other modes use the installed Apple
# system volume read-only, with the exact dyld and frameworks shipped by that macOS build.
set -eu
unset ELFRUN_WRITABLE_ROOT

if [ "$#" -ne 3 ]; then
    echo "usage: $0 /absolute/path/to/elfrun OUT static|libsystem|bootstrap|windowserver|screens|appkit" >&2
    exit 2
fi
elfrun=$1
mkdir -p "$2"
out=$(cd "$2" && pwd -P)
mode=$3
here=$(cd "$(dirname "$0")" && pwd -P)
fixtures="$here/fixtures"
mkdir -p "$out/root"

if [ -n "${LINUX_PARENT_ELF:-}" ]; then
    cp "$LINUX_PARENT_ELF" "$out/root/parent"
else
    "${ZIG:-zig}" cc -target aarch64-linux-musl -O2 -static -Wl,-z,max-page-size=16384 \
        "$fixtures/darwin_exec_parent.c" -o "$out/root/parent"
fi

case "$mode" in
static)
    xcrun clang -arch arm64 -mmacosx-version-min=13.0 -c "$fixtures/darwin_pipe_child.S" -o "$out/pipe.o"
    xcrun ld -arch arm64 -platform_version macos 13.0 13.0 -e _start -static \
        -o "$out/root/pipe-child" "$out/pipe.o"
    exec "$elfrun" run --rootfs "$out/root" /parent /pipe-child
    ;;
libsystem)
    xcrun clang -arch arm64 -O2 "$fixtures/darwin_libsystem_child.c" -o "$out/root/libsystem-child"
    exec "$elfrun" run --rootfs / "$out/root/parent" "$out/root/libsystem-child"
    ;;
bootstrap)
    xcrun clang -arch arm64 -O2 "$fixtures/darwin_bootstrap_child.c" -o "$out/root/bootstrap-child"
    exec "$elfrun" run --rootfs / "$out/root/parent" "$out/root/bootstrap-child"
    ;;
windowserver)
    xcrun clang -arch arm64 -O2 "$fixtures/darwin_windowserver_child.c" -o "$out/root/windowserver-child"
    exec "$elfrun" run --rootfs / "$out/root/parent" "$out/root/windowserver-child"
    ;;
screens)
    xcrun clang -arch arm64 -O2 "$fixtures/darwin_screens_child.c" -framework CoreGraphics \
        -o "$out/root/screens-child"
    exec "$elfrun" run --rootfs / "$out/root/parent" "$out/root/screens-child"
    ;;
appkit)
    xcrun clang -arch arm64 -fobjc-arc "$fixtures/darwin_appkit_child.m" -framework AppKit \
        -o "$out/root/appkit-child"
    exec "$elfrun" run --rootfs / "$out/root/parent" "$out/root/appkit-child"
    ;;
*)
    echo "unknown mode: $mode" >&2
    exit 2
    ;;
esac
