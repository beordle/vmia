#!/bin/sh
# Builds libvmia_ios.a for iOS (device or arm64 simulator) using Xcode's real iOS SDK
# (worker/ios_aarch64.h; refactor/06-hosts.md, section 6.4).
#
#   sh runtime/tools/build_ios.sh BUILD_DIR [--sdk iphoneos|iphonesimulator]
#
# Produces:
#   BUILD_DIR/libvmia_ios.a      static library containing the iOS AArch64 worker (no-JIT threaded tier)
#   BUILD_DIR/include/ios_aarch64.h
set -eu

sdk=iphoneos
out_dir=
while [ "$#" -gt 0 ]; do
    case "$1" in
        --sdk)
            shift
            sdk=${1:?missing sdk}
            ;;
        --sdk=*)
            sdk=${1#--sdk=}
            ;;
        -*)
            printf '%s\n' 'usage: sh runtime/tools/build_ios.sh BUILD_DIR [--sdk iphoneos|iphonesimulator]' >&2
            exit 2
            ;;
        *)
            if [ -n "$out_dir" ]; then
                printf '%s\n' 'usage: sh runtime/tools/build_ios.sh BUILD_DIR [--sdk iphoneos|iphonesimulator]' >&2
                exit 2
            fi
            out_dir=$1
            ;;
    esac
    shift
done

if [ -z "$out_dir" ]; then
    printf '%s\n' 'usage: sh runtime/tools/build_ios.sh BUILD_DIR [--sdk iphoneos|iphonesimulator]' >&2
    exit 2
fi

case "$sdk" in
    iphoneos)
        target_flag="-target arm64-apple-ios17.4"
        ;;
    iphonesimulator)
        target_flag="-target arm64-apple-ios17.4-simulator"
        ;;
    *)
        printf 'build_ios.sh: unsupported sdk %s (expected iphoneos or iphonesimulator)\n' "$sdk" >&2
        exit 2
        ;;
esac

sdk_path=$(xcrun --sdk "$sdk" --show-sdk-path)
clang_path=$(xcrun --sdk "$sdk" --find clang)
ar_path=$(xcrun --sdk "$sdk" --find ar)

mkdir -p "$out_dir/include"
build_dir=$(CDPATH= cd -- "$out_dir" && pwd)
runtime=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)

cc=$build_dir/ios-clang-$sdk
printf '#!/bin/sh\nexec %s %s -isysroot %s "$@"\n' "'$clang_path'" "$target_flag" "'$sdk_path'" >"$cc.tmp"
chmod +x "$cc.tmp"
mv "$cc.tmp" "$cc"

. "$runtime/tools/sources.sh"
sources=$(runtime_target_sources "$runtime" ios-aarch64-worker)
cflags="$(runtime_target_cflags "$runtime" ios-aarch64-worker) ${EXTRA_CFLAGS:-}"

. "$runtime/tools/objects.sh"
objects_init "$runtime"
# shellcheck disable=SC2086
if ! objects=$(objects_compile "$build_dir/obj-$sdk" "$cc" -std=c11 -O2 -g \
        -Wall -Wextra -Werror -Wno-deprecated-declarations \
        -I "$runtime" $cflags -- $sources); then
    # shellcheck disable=SC2086
    objects_failed "$build_dir/obj-$sdk" $sources >&2
    exit 1
fi

rm -f "$build_dir/libvmia_ios.a"
# shellcheck disable=SC2086
"$ar_path" rcs "$build_dir/libvmia_ios.a" $objects
cp "$runtime/worker/ios_aarch64.h" "$build_dir/include/ios_aarch64.h"
printf 'Built %s (%s)\n' "$build_dir/libvmia_ios.a" "$sdk"
