#!/bin/sh
set -eu

if [ "$#" -ne 1 ]; then
    printf '%s\n' 'usage: sh runtime/tools/build_macos.sh BUILD_DIRECTORY' >&2
    exit 2
fi
if [ "$(uname -s)" != Darwin ] || [ "$(uname -m)" != arm64 ]; then
    printf '%s\n' 'vmia builds on Apple Silicon macOS' >&2
    exit 2
fi

source_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
mkdir -p "$1"
build_dir=$(CDPATH= cd -- "$1" && pwd)
bundle="$build_dir/ELFRuntimeWorker.app"
mkdir -p "$bundle/Contents/MacOS"
cp "$source_dir/host/darwin/Info.plist" "$bundle/Contents/Info.plist"
. "$source_dir/tools/sources.sh"
# Variables first, so that a missing target stops the build (tools/sources.sh).
sources=$(runtime_target_sources "$source_dir" darwin-vmia)
# EXTRA_CFLAGS adds options to the compilation (such as -DAARCH64_SHADOW_COUNTERS=1, the engine's
# counting build: refactor/perf-shadow.md), as tools/build_linux.sh does.
cflags="$(runtime_target_cflags "$source_dir" darwin-vmia) ${EXTRA_CFLAGS:-}"
# One program: vmia, the command, and the worker of its instances (host/darwin/launch.c). The worker
# is its copy in the bundle, which alone is signed into the App Sandbox. IOKit for the serial ports;
# CoreFoundation, CFNetwork and Security for what core/fetch takes of the host: its trust of
# certificates and its proxies (refactor/34-fetch.md).
cocoa_src=$(runtime_sources "$source_dir" display-cocoa)
cocoa_obj="$build_dir/display_cocoa.o"
xcrun clang -O2 -Wall -Wextra -Werror -fobjc-arc -I "$source_dir" -c $cocoa_src -o "$cocoa_obj"
gpu_metal_obj="$build_dir/gpu_metal.o"
xcrun clang -O2 -Wall -Wextra -Werror -fobjc-arc -I "$source_dir" -c "$(runtime_sources "$source_dir" darwin-metal)" -o "$gpu_metal_obj"
rm -f "$build_dir/vmia" "$bundle/Contents/MacOS/ELFRuntimeWorker"
# shellcheck disable=SC2086 # one path or flag per word; paths contain no spaces
xcrun clang -O2 -Wall -Wextra -Werror -DVMIA_HAS_COCOA -I "$source_dir" $cflags $sources "$cocoa_obj" "$gpu_metal_obj" \
    -framework IOKit -framework CoreFoundation -framework CFNetwork -framework Security \
    -framework Cocoa -framework QuartzCore -framework IOSurface -framework ImageIO -framework Metal -o "$build_dir/vmia"
rm -f "$cocoa_obj" "$gpu_metal_obj"
cp "$build_dir/vmia" "$bundle/Contents/MacOS/ELFRuntimeWorker"
codesign --force --sign - --entitlements "$source_dir/host/darwin/hv.plist" "$build_dir/vmia"
# The sandbox grants the network on every build: whether the guest has one is the instance's egress
# setting (vmia run --egress, core/net/egress.h; deny keeps it off), the same on every host.
entitlements="$source_dir/host/darwin/sandbox.plist"
if [ "${ELFRUN_BUILD_SHARED_CODE:-1}" = "1" ]; then
    entitlements="$build_dir/sandbox-share.plist"
    cp "$source_dir/host/darwin/sandbox.plist" "$entitlements"
    /usr/libexec/PlistBuddy -c 'Add :com.apple.security.cs.allow-unsigned-executable-memory bool true' "$entitlements"
fi
codesign --force --sign - --options runtime --entitlements "$entitlements" "$bundle"
codesign --verify --strict "$bundle"
sdk_major="$(xcrun --show-sdk-version 2>/dev/null | cut -d. -f1)"
if [ -n "$sdk_major" ] && [ "$sdk_major" -ge 26 ] 2>/dev/null; then
    zipper_macos="macos${sdk_major}.0"
    zipper_macabi="ios${sdk_major}.0-macabi"
else
    zipper_macos="macos15.0"
    zipper_macabi="ios18.0-macabi"
fi
metal_bundle="$build_dir/VMIAMetal.bundle"
mkdir -p "$metal_bundle/Contents/MacOS"
cp "$source_dir/guest/darwin/VMIAMetal/Info.plist" "$metal_bundle/Contents/Info.plist"
for arch in arm64 arm64e; do
    xcrun clang -O2 -Wall -Wextra -Werror -fobjc-arc -bundle \
        -target "${arch}-apple-${zipper_macos}" -darwin-target-variant "${arch}-apple-${zipper_macabi}" \
        -I "$source_dir" "$(runtime_sources "$source_dir" guest-metal)" \
        -framework Foundation -framework Metal -framework IOKit -framework IOSurface \
        -o "$build_dir/VMIAMetal.${arch}"
done
lipo -create "$build_dir/VMIAMetal.arm64" "$build_dir/VMIAMetal.arm64e" \
    -output "$metal_bundle/Contents/MacOS/VMIAMetal"
rm -f "$build_dir/VMIAMetal.arm64" "$build_dir/VMIAMetal.arm64e"
codesign --force --sign - "$metal_bundle"
audio_bundle="$build_dir/VMIAAudio.driver"
mkdir -p "$audio_bundle/Contents/MacOS"
cp "$source_dir/guest/darwin/VMIAAudio/Info.plist" "$audio_bundle/Contents/Info.plist"
xcrun clang -O2 -Wall -Wextra -Werror -bundle -arch arm64 -arch arm64e \
    "$(runtime_sources "$source_dir" guest-audio)" \
    -framework CoreFoundation \
    -o "$audio_bundle/Contents/MacOS/VMIAAudio"
codesign --force --sign - "$audio_bundle"
camera_bundle="$build_dir/VMIACamera.plugin"
mkdir -p "$camera_bundle/Contents/MacOS"
cp "$source_dir/guest/darwin/VMIACamera/Info.plist" "$camera_bundle/Contents/Info.plist"
xcrun clang -O2 -Wall -Wextra -Werror -bundle -arch arm64 -arch arm64e \
    "$(runtime_sources "$source_dir" guest-camera)" \
    -framework CoreFoundation -framework CoreMedia -framework CoreVideo -framework CoreMediaIO \
    -o "$camera_bundle/Contents/MacOS/VMIACamera"
codesign --force --sign - "$camera_bundle"
for arch in arm64 arm64e; do
    xcrun clang -O2 -Wall -Wextra -Werror -fobjc-arc -dynamiclib \
        -target "${arch}-apple-${zipper_macos}" -darwin-target-variant "${arch}-apple-${zipper_macabi}" \
        -install_name "@rpath/VMIACompositor.dylib" \
        -Wl,-U,_SLSHWCaptureWindowListInRect \
        -Wl,-U,_CGSCurrentInputPointerPosition \
        -Wl,-U,_CGSGetOnScreenWindowCount \
        -Wl,-U,_CGSGetOnScreenWindowList \
        "$(runtime_sources "$source_dir" guest-compositor)" \
        -framework AppKit -framework CoreGraphics -framework IOSurface -framework Metal -framework QuartzCore \
        -o "$build_dir/VMIACompositor.${arch}.dylib"
done
lipo -create "$build_dir/VMIACompositor.arm64.dylib" "$build_dir/VMIACompositor.arm64e.dylib" \
    -output "$build_dir/VMIACompositor.dylib"
rm -f "$build_dir/VMIACompositor.arm64.dylib" "$build_dir/VMIACompositor.arm64e.dylib"
codesign --force --sign - "$build_dir/VMIACompositor.dylib"
if xcrun --sdk iphonesimulator --show-sdk-path >/dev/null 2>&1; then
    xcrun --sdk iphonesimulator clang -O2 -Wall -Wextra -Werror -fobjc-arc -dynamiclib \
        -target arm64-apple-ios18.0-simulator -I "$source_dir" \
        -install_name "@rpath/VMIASimMetal.dylib" "$(runtime_sources "$source_dir" guest-metal)" \
        -framework Foundation -framework Metal -framework IOSurface -framework IOKit \
        -o "$build_dir/VMIASimMetal.dylib"
    codesign --force --sign - "$build_dir/VMIASimMetal.dylib"
    mkdir -p "$build_dir/MTLSimDriver.framework"
    cp "$build_dir/VMIASimMetal.dylib" "$build_dir/MTLSimDriver.framework/MTLSimDriver"
    sfb_framework="$build_dir/VMIASimFramebuffer.framework"
    mkdir -p "$sfb_framework"
    xcrun --sdk iphonesimulator clang -O2 -Wall -Wextra -Werror -fobjc-arc -dynamiclib \
        -target arm64-apple-ios18.0-simulator \
        -install_name "@rpath/VMIASimFramebuffer.framework/VMIASimFramebuffer" \
        "$(runtime_sources "$source_dir" guest-sim-framebuffer)" \
        -framework CoreFoundation -framework CoreGraphics -framework Foundation -framework IOSurface -framework IOKit \
        -o "$sfb_framework/VMIASimFramebuffer"
    codesign --force --sign - "$sfb_framework/VMIASimFramebuffer"
    hid_bundle="$build_dir/VMIASimHID.bundle"
    mkdir -p "$hid_bundle/Contents/MacOS"
    cp "$source_dir/guest/darwin/VMIASimHID/Info.plist" "$hid_bundle/Contents/Info.plist"
    xcrun --sdk iphonesimulator clang -O2 -Wall -Wextra -Werror -fobjc-arc -bundle \
        -target arm64-apple-ios18.0-simulator \
        "$(runtime_sources "$source_dir" guest-sim-hid)" \
        -framework CoreFoundation -framework Foundation -framework IOKit \
        -o "$hid_bundle/Contents/MacOS/VMIASimHID"
    codesign --force --sign - "$hid_bundle"
    xcrun --sdk iphonesimulator clang -O2 -Wall -Wextra -Werror -fobjc-arc \
        -target arm64-apple-ios18.0-simulator \
        "$(runtime_sources "$source_dir" ios-surface-remote)" \
        -framework Foundation -framework IOKit \
        -o "$build_dir/VMIASurfaceRemote"
    codesign --force --sign - "$build_dir/VMIASurfaceRemote"
fi
