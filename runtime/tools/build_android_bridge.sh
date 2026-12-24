#!/bin/sh
# Make the directory that, laid over an x86-64 Android 10 image, lets it run apps whose libraries are
# arm64 only (runtime/refactor/60-native-bridge.md, section 9). Neither image is changed.
#
# Usage:
#   sh runtime/tools/build_android_bridge.sh OUT X86_64_ROOT ARM64_ROOT
#
# X86_64_ROOT, ARM64_ROOT: the two images' unpacked roots (tests/android/unpack_layer.py). The
# AArch64 dynamic linker, C library and the few libraries that ask nothing of the rest of the process
# are the arm64 image's, copied: VMIA has and distributes none.
# OUT gets: system/lib64/libvmia_bridge.so, system/lib64/arm64/, system/etc/ld.config.arm64.txt, and
# the image's property files with the bridge and the ABI in them.
# Give it as the writable layer over the image: vmia run --isa aarch64 --root X86_64_ROOT:ro --upper OUT ...
set -eu

if [ $# -ne 3 ]; then
    echo "usage: $0 OUT X86_64_ROOT ARM64_ROOT" >&2
    exit 2
fi
out=$1 image=$2 arm=$3
runtime="$(cd "$(dirname "$0")/.." && pwd)"
apex=$arm/system/apex/com.android.runtime.debug
[ -d "$apex" ] || apex=$arm/system/apex/com.android.runtime.release
for file in "$image/system/build.prop" "$image/system/etc/prop.default" "$apex/bin/linker64"; do
    [ -f "$file" ] || { echo "$0: no $file: not an unpacked Android 10 root" >&2; exit 1; }
done
if [ "$(od -An -tx1 -j18 -N1 "$apex/bin/linker64" | tr -d ' ')" != b7 ]; then
    echo "$0: $apex/bin/linker64 is not an AArch64 program" >&2
    exit 1
fi

lib=$out/system/lib64/arm64
mkdir -p "$lib/runtime" "$out/system/etc"
sh "$runtime/tools/build_guest_bridge.sh" "$out/system/lib64"
cp "$runtime/guest/bridge/etc/ld.config.arm64.txt" "$out/system/etc/ld.config.arm64.txt"
cp "$apex/bin/linker64" "$lib/linker64"
for name in libc libm libdl; do cp "$apex/lib64/bionic/$name.so" "$lib/$name.so"; done
# Section 7.1's libraries that are the arm64 image's own, and libnetd_client.so, which libc opens.
for name in libdl_android libstdc++ libc++ liblog libz libsync libnetd_client; do
    cp "$arm/system/lib64/$name.so" "$lib/$name.so"
done
for name in libicuuc libicui18n libandroidicu; do cp "$apex/lib64/$name.so" "$lib/runtime/$name.so"; done

# property FILE NAME VALUE: the line of NAME is NAME=VALUE, wherever the image has it, or one at the end.
property() {
    awk -v name="$2" -v value="$3" '
        index($0, name "=") == 1 { if (!done++) print name "=" value; next }
        { print }
        END { if (!done) print name "=" value }' "$1" >"$1.new"
    cat "$1.new" >"$1"
    rm "$1.new"
}
# edit PATH: the copy to change, the image's when OUT has none yet.
edit() {
    if [ ! -f "$out/$1" ]; then
        mkdir -p "$out/$(dirname "$1")"
        cp -p "$image/$1" "$out/$1"
    fi
}
edit system/build.prop
edit system/etc/prop.default
property "$out/system/etc/prop.default" ro.dalvik.vm.native.bridge libvmia_bridge.so
property "$out/system/build.prop" ro.product.cpu.abilist x86_64,x86,arm64-v8a
property "$out/system/build.prop" ro.product.cpu.abilist64 x86_64,arm64-v8a
property "$out/system/build.prop" ro.dalvik.vm.isa.arm64 x86_64
if [ -f "$image/vendor/build.prop" ] && grep -q '^ro.vendor.product.cpu.abilist=' "$image/vendor/build.prop"; then
    edit vendor/build.prop
    property "$out/vendor/build.prop" ro.vendor.product.cpu.abilist x86_64,x86,arm64-v8a
    property "$out/vendor/build.prop" ro.vendor.product.cpu.abilist64 x86_64,arm64-v8a
fi
echo "made $out: lay it over the image (vmia run --isa aarch64 --root $image:ro --upper $out)"
