#!/bin/sh
set -eu

if [ "$#" -ne 1 ]; then
    printf '%s\n' 'usage: sh runtime/build.sh BUILD_DIRECTORY' >&2
    exit 2
fi
if [ "$(uname -s)" != Darwin ] || [ "$(uname -m)" != arm64 ]; then
    printf '%s\n' 'the first worker builds on Apple Silicon macOS' >&2
    exit 2
fi

source_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
mkdir -p "$1"
build_dir=$(CDPATH= cd -- "$1" && pwd)
bundle="$build_dir/ELFRuntimeWorker.app"
mkdir -p "$bundle/Contents/MacOS"
cp "$source_dir/host/darwin/Info.plist" "$bundle/Contents/Info.plist"
. "$source_dir/tools/sources.sh"
# Variables first, so that a missing target stops the build (tools/sources.sh).
launcher_sources=$(runtime_target_sources "$source_dir" darwin-launcher)
launcher_cflags=$(runtime_target_cflags "$source_dir" darwin-launcher)
worker_sources=$(runtime_target_sources "$source_dir" darwin-worker)
# EXTRA_CFLAGS adds options to the worker's compilation (such as -DAARCH64_SHADOW_COUNTERS=1, the
# engine's counting build: refactor/perf-shadow.md), as tools/build_linux.sh does.
worker_cflags="$(runtime_target_cflags "$source_dir" darwin-worker) ${EXTRA_CFLAGS:-}"
# shellcheck disable=SC2086 # one path or flag per word; paths contain no spaces
xcrun clang -O2 -Wall -Wextra -Werror -I "$source_dir" $launcher_cflags $launcher_sources \
    -framework IOKit -framework CoreFoundation -o "$build_dir/elfrun"
sh "$source_dir/macos/build_cli.sh" "$build_dir/vmia"
# shellcheck disable=SC2086
xcrun clang -O2 -Wall -Wextra -Werror -I "$source_dir" $worker_cflags $worker_sources \
    -framework IOKit -framework CoreFoundation -o "$bundle/Contents/MacOS/ELFRuntimeWorker"
# The sandbox grants the network on every build: whether the guest has one is the instance's egress
# setting (ELFRUN_EGRESS, core/net/egress.h; deny keeps it off), the same on every host.
entitlements="$source_dir/host/darwin/sandbox.plist"
if [ "${ELFRUN_BUILD_SHARED_CODE:-0}" = "1" ]; then
    entitlements="$build_dir/sandbox-share.plist"
    cp "$source_dir/host/darwin/sandbox.plist" "$entitlements"
    /usr/libexec/PlistBuddy -c 'Add :com.apple.security.cs.allow-unsigned-executable-memory bool true' "$entitlements"
fi
codesign --force --sign - --options runtime --entitlements "$entitlements" "$bundle"
codesign --verify --strict "$bundle"
