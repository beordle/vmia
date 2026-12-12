#!/bin/sh
# Exercise both Linux guest architectures on Apple Silicon macOS.
set -eu

if [ "$(uname -s)" != Darwin ] || [ "$(uname -m)" != arm64 ]; then
    printf '%s\n' 'This test requires Apple Silicon macOS.' >&2
    exit 2
fi
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/../.." && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

linker=${VMIA_ELF_LD:-ld.lld}
if [ -z "${VMIA_ELF_LD:-}" ] && ! command -v "$linker" >/dev/null && command -v rustc >/dev/null; then
    sysroot=$(rustc --print sysroot)
    linker="$sysroot/lib/rustlib/aarch64-apple-darwin/bin/gcc-ld/ld.lld"
fi
if ! command -v "$linker" >/dev/null; then
    printf '%s\n' 'Set VMIA_ELF_LD to an ELF-capable LLD executable.' >&2
    exit 2
fi

check_arm64() {
    xcrun clang --target=aarch64-linux-gnu -c "$here/fixtures/static_entry_aarch64.S" -o "$out/arm64.o" || return
    "$linker" -m aarch64elf -pie --no-dynamic-linker -z max-page-size=16384 \
        "$out/arm64.o" -o "$out/arm64.elf" || return
    sh "$root/runtime/tools/build_macos.sh" "$out/arm64-worker" || return
    code=0
    output=$("$out/arm64-worker/vmia" run --root "$out:ro" /arm64.elf ok) || code=$?
    if [ "$code" -ne 23 ] || [ "$output" != 'static entry ok' ]; then
        printf 'Linux arm64 smoke failed (status %s, stdout %s)\n' "$code" "$output" >&2
        return 1
    fi
    printf '%s\n' 'Native macOS arm64 smoke passed.'
    "${ZIG:-zig}" cc -target aarch64-linux-musl -static -fPIE -pie -Wall -Wextra -Werror -pthread \
        "$root/tests/android/hv_pages.c" -o "$out/hv-pages" || return
    "$out/arm64-worker/vmia" run --engine hv --debug aarch64-4k --root "$out:immutable" /hv-pages || return
    "${ZIG:-zig}" cc -target aarch64-linux-musl -static -fPIE -pie -Wall -Wextra -Werror \
        "$root/tests/android/proc_filesystems.c" -o "$out/proc-filesystems" || return
    "$out/arm64-worker/vmia" run --engine hv --debug aarch64-4k --root "$out:immutable" /proc-filesystems || return
    "${ZIG:-zig}" cc -target aarch64-linux-musl -static -fPIE -pie -Wall -Wextra -Werror -pthread \
        "$root/tests/android/binder_interrupt.c" -o "$out/binder-interrupt" || return
    "$out/arm64-worker/vmia" run --engine hv --debug aarch64-4k --root "$out:immutable" /binder-interrupt || return
    "${ZIG:-zig}" cc -target aarch64-linux-musl -static -fPIE -pie -Wall -Wextra -Werror \
        "$root/tests/android/binder_isolation.c" -o "$out/binder-isolation" || return
    "$out/arm64-worker/vmia" run --engine hv --debug aarch64-4k --root "$out:immutable" /binder-isolation || return
    "${ZIG:-zig}" cc -target aarch64-linux-musl -static -fPIE -pie -Wall -Wextra -Werror \
        "$root/tests/android/bind_mount.c" -o "$out/bind-mount" || return
    mkdir -p "$out/input/package/sub" || return
    touch "$out/input/package/sub/file" || return
    "$out/arm64-worker/vmia" run --engine hv --debug aarch64-4k --root "$out:ro" \
        -v "$out/input:/bind-input:immutable" /bind-mount || return
    "${ZIG:-zig}" cc -target aarch64-linux-musl -static -fPIE -pie -Wall -Wextra -Werror -pthread \
        "$root/tests/android/mount_namespace.c" -o "$out/mount-namespace" || return
    "$out/arm64-worker/vmia" run --engine hv --debug aarch64-4k --root "$out:immutable" /mount-namespace || return
    # The only vCPU has to give the FUSE daemon a turn while the caller is
    # still inside statfs. A second vCPU can conceal a scheduler deadlock.
    "${ZIG:-zig}" cc -target aarch64-linux-musl -static -fPIE -pie -Wall -Wextra -Werror \
        "$root/tests/linux/fuse.c" -o "$out/fuse" || return
    mkdir -p "$out/fuse-root/tmp" "$out/fuse-upper" || return
    cp "$out/fuse" "$out/fuse-root/fuse" || return
    "$out/arm64-worker/vmia" run --engine hv --debug aarch64-4k --debug hv-vcpus=1 \
        --root "$out/fuse-root:ro" --upper "$out/fuse-upper" /fuse bind /tmp || return
}

arm_status=0
printf '%s\n' 'Linux arm64'
check_arm64 || arm_status=$?

amd_status=0
printf '\n%s\n' 'Linux amd64'
VMIA_ELF_LD="$linker" sh "$here/rosetta_smoke.sh" "$@" || amd_status=$?

[ "$arm_status" -eq 0 ] && [ "$amd_status" -eq 0 ]
