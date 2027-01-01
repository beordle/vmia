#!/bin/sh
# Prepares a portable Alpine 3.21.3 rootfs (x86_64 or aarch64) with vmia's bare-syscall
# libEGL/libGLESv2 drivers (/usr/lib/vmia) and test fixtures (gl_triangle, audio_beep, counter, threads_test, mm_churn,
# spawn_big, aot_threads, membarrier, proc_peers, thread_signals).
#
# Usage:
#   sh tests/matrix/prepare_rootfs.sh OUT_DIR x86_64|aarch64
set -eu

if [ "$#" -lt 2 ]; then
    echo "usage: $0 OUT_DIR x86_64|aarch64" >&2
    exit 2
fi

OUT="$1"
ARCH="$2"
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
CACHE_DL="${VMIA_CACHE_DIR:-$HOME/.cache/vmia-matrix}/downloads"
mkdir -p "$CACHE_DL" "$OUT"

if [ -z "${ZIG:-}" ]; then
    if command -v zig >/dev/null 2>&1; then ZIG="$(command -v zig)"
    elif [ -x "$HOME/.local/bin/zig" ]; then ZIG="$HOME/.local/bin/zig"
    else echo "zig not found on PATH or \$HOME/.local/bin/zig" >&2; exit 1
    fi
fi
export ZIG

case "$ARCH" in
    x86_64)
        TARBALL="$CACHE_DL/alpine-3.21.3-x86_64.tar.gz"
        URL="https://dl-cdn.alpinelinux.org/alpine/v3.21/releases/x86_64/alpine-minirootfs-3.21.3-x86_64.tar.gz"
        SHA="1a694899e406ce55d32334c47ac0b2efb6c06d7e878102d1840892ad44cd5239"
        TARGET="x86_64-linux-musl"
        ;;
    aarch64)
        TARBALL="$CACHE_DL/alpine-3.21.3-aarch64.tar.gz"
        URL="https://dl-cdn.alpinelinux.org/alpine/v3.21/releases/aarch64/alpine-minirootfs-3.21.3-aarch64.tar.gz"
        SHA=""
        TARGET="aarch64-linux-musl"
        ;;
    *)
        echo "unsupported arch: $ARCH (expected x86_64 or aarch64)" >&2
        exit 2
        ;;
esac

if [ ! -f "$TARBALL" ]; then
    # Reuse /tmp cache if present, else fetch from Alpine CDN.
    if [ -f "/tmp/alpine-3.21.3-${ARCH}.tar.gz" ]; then
        cp "/tmp/alpine-3.21.3-${ARCH}.tar.gz" "$TARBALL"
    else
        curl -fsSL -o "$TARBALL.tmp" "$URL"
        mv "$TARBALL.tmp" "$TARBALL"
    fi
fi

if [ -n "$SHA" ] && command -v shasum >/dev/null 2>&1; then
    echo "$SHA  $TARBALL" | shasum -a 256 -c - >/dev/null
fi

ROOTFS="$OUT/rootfs-$ARCH"
if [ ! -x "$ROOTFS/bin/busybox" ]; then
    mkdir -p "$ROOTFS"
    tar -xzf "$TARBALL" -C "$ROOTFS"
fi

sh "$ROOT/runtime/tools/build_guest_gles.sh" "$OUT/guest-gles" "$ARCH" >/dev/null
mkdir -p "$ROOTFS/usr/lib/vmia" "$ROOTFS/usr/bin"
cp -a "$OUT/guest-gles/$ARCH/lib"*.so* "$ROOTFS/usr/lib/vmia/"

"$ZIG" cc -target "$TARGET" -fPIE -pie -O2 -Wall -Wextra -Werror \
    "$ROOT/tests/web/gl_triangle.c" \
    "$OUT/guest-gles/$ARCH/libEGL.so.1" "$OUT/guest-gles/$ARCH/libGLESv2.so.2" \
    -o "$ROOTFS/usr/bin/gl_triangle"
"$ZIG" cc -target "$TARGET" -fPIE -pie -O2 -Wall -Wextra -Werror \
    "$ROOT/tests/web/audio_beep.c" -lm -o "$ROOTFS/usr/bin/audio_beep"
"$ZIG" cc -target "$TARGET" -fPIE -pie -O2 -Wall -Wextra -Werror \
    "$ROOT/tests/matrix/counter.c" -o "$ROOTFS/usr/bin/counter"
"$ZIG" cc -target "$TARGET" -fPIE -pie -O2 -Wall -Wextra -Werror \
    "$ROOT/tests/matrix/threads_test.c" -lpthread -o "$ROOTFS/usr/bin/threads_test"
"$ZIG" cc -target "$TARGET" -fPIE -pie -O2 -Wall -Wextra -Werror \
    "$ROOT/tests/matrix/mm_churn.c" -lpthread -o "$ROOTFS/usr/bin/mm_churn"
"$ZIG" cc -target "$TARGET" -fPIE -pie -O2 -Wall -Wextra -Werror \
    "$ROOT/tests/matrix/spawn_big.c" -lpthread -o "$ROOTFS/usr/bin/spawn_big"
"$ZIG" cc -target "$TARGET" -fPIE -pie -O2 -Wall -Wextra -Werror \
    "$ROOT/tests/wasm/aot_threads.c" -lpthread -o "$ROOTFS/usr/bin/aot_threads"
"$ZIG" cc -target "$TARGET" -fPIE -pie -O2 -Wall -Wextra -Werror \
    "$ROOT/tests/wasm/replaced_chunks.c" -lpthread -o "$ROOTFS/usr/bin/replaced_chunks"
"$ZIG" cc -target "$TARGET" -fPIE -pie -O2 -Wall -Wextra -Werror \
    "$ROOT/tests/wasm/killed_threads.c" -lpthread -o "$ROOTFS/usr/bin/killed_threads"
for name in membarrier proc_peers thread_signals; do
    "$ZIG" cc -target "$TARGET" -fPIE -pie -O2 -Wall -Wextra -Werror \
        "$ROOT/tests/linux/$name.c" -lpthread -o "$ROOTFS/usr/bin/$name"
done
"$ZIG" cc -target "$TARGET" -fPIE -pie -O2 -Wall -Wextra -Werror \
    "$ROOT/tests/wasm/nommu_mmap_test.c" -o "$ROOTFS/usr/bin/nommu_mmap_test"
"$ZIG" cc -target "$TARGET" -fPIE -pie -O2 -Wall -Wextra -Werror -Wno-sign-compare \
    "$ROOT/tests/web/wl_window.c" -o "$ROOTFS/usr/bin/wl_window"
"$ZIG" cc -target "$TARGET" -fPIE -pie -O2 -Wall -Wextra -Werror \
    "$ROOT/tests/matrix/pty_migrate_test.c" -o "$ROOTFS/usr/bin/pty_migrate_test"

echo "prepared $ROOTFS ($ARCH)"
