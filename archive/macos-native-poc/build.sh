#!/bin/sh
set -eu

if [ "$#" -ne 2 ]; then
    echo "usage: $0 ALPINE_ARM64_ROOTFS THREAD_FIXTURE_DIR" >&2
    exit 2
fi

poc_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
rootfs=$(CDPATH= cd -- "$1" && pwd)
fixtures=$(CDPATH= cd -- "$2" && pwd)
temporary=$(mktemp -d "$poc_dir/build.XXXXXX")
trap 'for file in "$temporary"/*; do if [ -f "$file" ]; then unlink "$file"; fi; done; rmdir "$temporary"' EXIT

rust_sysroot=$(rustc --print sysroot)
lld="$rust_sysroot/lib/rustlib/aarch64-apple-darwin/bin/rust-lld"
xcrun clang --target=aarch64-linux-gnu -c "$poc_dir/interrupt.S" -o "$temporary/interrupt.o"
"$lld" -flavor gnu -shared -z max-page-size=16384 -e keep_x18 "$temporary/interrupt.o" -o "$temporary/interrupt.elf"
python3 "$poc_dir/rewrite_x18.py" "$rootfs" "$temporary/interrupt.elf" \
    "pthread_tls=$fixtures/pthread_tls.elf" "clone_tid=$fixtures/clone_tid.elf" \
    "futex_private=$fixtures/futex_private.elf" "signal_thread=$fixtures/signal_thread.elf" >"$temporary/x18_patches.h"
mv "$temporary/x18_patches.h" "$poc_dir/x18_patches.h"
xcrun clang -O2 -Wall -Wextra -Werror "$poc_dir/run.c" "$poc_dir/guest_futex.c" "$poc_dir/guest_signals.c" \
    "$poc_dir/entry.S" "$poc_dir/hotloops.S" -o "$temporary/run"
codesign --force --sign - --options runtime --entitlements "$poc_dir/jit.plist" "$temporary/run"
codesign --verify --strict "$temporary/run"
mv "$temporary/interrupt.elf" "$poc_dir/interrupt.elf"
mv "$temporary/run" "$poc_dir/run"
