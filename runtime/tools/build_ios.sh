#!/bin/sh
# Builds libvmia_ios.a (or VMIA.xcframework) for iOS using Xcode's real iOS SDK
# (worker/ios_aarch64.h; refactor/06-hosts.md, section 6.4).
#
#   sh runtime/tools/build_ios.sh BUILD_DIR [--sdk iphoneos|iphonesimulator]
#   sh runtime/tools/build_ios.sh BUILD_DIR --xcframework
#
# Produces:
#   BUILD_DIR/libvmia_ios.a         static library (single-SDK mode)
#   BUILD_DIR/include/              public C headers + module.modulemap (import VMIA)
#   BUILD_DIR/VMIA.xcframework      universal XCFramework (ios-arm64 + ios-arm64-simulator)
set -eu

sdk=iphoneos
xcframework=0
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
        --xcframework)
            xcframework=1
            ;;
        -*)
            printf '%s\n' 'usage: sh runtime/tools/build_ios.sh BUILD_DIR [--sdk iphoneos|iphonesimulator | --xcframework]' >&2
            exit 2
            ;;
        *)
            if [ -n "$out_dir" ]; then
                printf '%s\n' 'usage: sh runtime/tools/build_ios.sh BUILD_DIR [--sdk iphoneos|iphonesimulator | --xcframework]' >&2
                exit 2
            fi
            out_dir=$1
            ;;
    esac
    shift
done

if [ -z "$out_dir" ]; then
    printf '%s\n' 'usage: sh runtime/tools/build_ios.sh BUILD_DIR [--sdk iphoneos|iphonesimulator | --xcframework]' >&2
    exit 2
fi

mkdir -p "$out_dir"
build_dir=$(CDPATH= cd -- "$out_dir" && pwd)
runtime=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)

stage_headers() {
    inc_dir=$1
    mkdir -p "$inc_dir/core/instance" "$inc_dir/display"
    cp "$runtime/worker/ios_aarch64.h" "$inc_dir/ios_aarch64.h"
    cp "$runtime/core/instance/run_spec.h" "$inc_dir/core/instance/run_spec.h"
    cp "$runtime/display/display_hal.h" "$inc_dir/display/display_hal.h"
    cp "$runtime/display/window_size_limits.h" "$inc_dir/display/window_size_limits.h"
    cat >"$inc_dir/module.modulemap" <<'EOF'
module VMIA {
    header "ios_aarch64.h"
    export *
    link "objc"
    link framework "CoreFoundation"
    link framework "CFNetwork"
    link framework "Security"
}
EOF
}

build_one() {
    one_sdk=$1
    one_dir=$2
    case "$one_sdk" in
        iphoneos)
            target_flag="-target arm64-apple-ios17.4"
            ;;
        iphonesimulator)
            target_flag="-target arm64-apple-ios17.4-simulator"
            ;;
        *)
            printf 'build_ios.sh: unsupported sdk %s (expected iphoneos or iphonesimulator)\n' "$one_sdk" >&2
            exit 2
            ;;
    esac

    sdk_path=$(xcrun --sdk "$one_sdk" --show-sdk-path)
    clang_path=$(xcrun --sdk "$one_sdk" --find clang)
    ar_path=$(xcrun --sdk "$one_sdk" --find ar)

    mkdir -p "$one_dir"
    cc=$one_dir/ios-clang-$one_sdk
    printf '#!/bin/sh\nexec %s %s -isysroot %s "$@"\n' "'$clang_path'" "$target_flag" "'$sdk_path'" >"$cc.tmp"
    chmod +x "$cc.tmp"
    mv "$cc.tmp" "$cc"

    . "$runtime/tools/sources.sh"
    sources=$(runtime_target_sources "$runtime" ios-aarch64-worker)
    cflags="$(runtime_target_cflags "$runtime" ios-aarch64-worker) ${EXTRA_CFLAGS:-}"

    . "$runtime/tools/objects.sh"
    objects_init "$runtime"
    # shellcheck disable=SC2086
    if ! objects=$(objects_compile "$one_dir/obj-$one_sdk" "$cc" -std=c11 -O2 -g \
            -Wall -Wextra -Werror -Wno-deprecated-declarations \
            -I "$runtime" $cflags -- $sources); then
        # shellcheck disable=SC2086
        objects_failed "$one_dir/obj-$one_sdk" $sources >&2
        exit 1
    fi

    rm -f "$one_dir/libvmia_ios.a"
    # shellcheck disable=SC2086
    "$ar_path" rcs "$one_dir/libvmia_ios.a" $objects
    stage_headers "$one_dir/include"
    printf 'Built %s (%s)\n' "$one_dir/libvmia_ios.a" "$one_sdk"
}

if [ "$xcframework" = 1 ]; then
    build_one iphoneos "$build_dir/iphoneos"
    build_one iphonesimulator "$build_dir/iphonesimulator"
    rm -rf "$build_dir/VMIA.xcframework"
    xcodebuild -create-xcframework \
        -library "$build_dir/iphoneos/libvmia_ios.a" -headers "$build_dir/iphoneos/include" \
        -library "$build_dir/iphonesimulator/libvmia_ios.a" -headers "$build_dir/iphonesimulator/include" \
        -output "$build_dir/VMIA.xcframework"
    printf 'Built %s\n' "$build_dir/VMIA.xcframework"
else
    build_one "$sdk" "$build_dir"
fi
