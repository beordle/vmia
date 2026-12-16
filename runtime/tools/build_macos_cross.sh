#!/bin/sh
# Builds a macOS vmia on a host that is not a Mac (the release archive macos-arm64,
# refactor/51-release.md): zig cc for aarch64-macos or x86_64-macos, as check G links them, with
#
# - the declaration stubs of tools/macos-sdk-stubs for the few SDK headers zig does not ship;
# - link stubs of the frameworks vmia calls (tools/macos-sdk-stubs/Frameworks/*.tbd): text files
#   written for VMIA, with each framework's install name and only the symbols VMIA uses, so that
#   the link fails when one is missing;
# - no Objective-C: zig has no Foundation, Cocoa or Metal to compile display/display_cocoa.m and
#   host/darwin/gpu_metal.m against. host/darwin/objc_absent.c stands in for them, and vmia
#   refuses --gui with a window and --gpu (host/darwin/launch.c, unsupported()); the guest
#   plug-ins that build_macos.sh also builds (VMIAMetal, VMIAAudio, VMIACamera) are not built.
#
# --arch universal (the default) is the release's vmia: BUILD_DIR/vmia, one universal (fat) Mach-O
# executable with the two slices below, each signed as below and then joined by tools/macho_fat.py
# (a slice's signature covers that slice alone, so joining keeps it), and ELFRuntimeWorker.app beside
# it. The arm64 slice runs AArch64 guests and starts its own x86_64 slice for an x86-64 guest
# (posix_spawnattr_setbinpref_np), which Rosetta runs on Apple Silicon and an Intel Mac runs
# natively (host/darwin/launch.c, host/darwin/slice.h, refactor/06-hosts.md section 6.4.7).
#
# --arch arm64 is the Apple Silicon vmia alone, target darwin-vmia: BUILD_DIR/vmia and its worker,
# ELFRuntimeWorker.app. --arch x86_64 is the x86-64 vmia alone, target darwin-x86_64-vmia, as
# build_macos_rosetta.sh builds it with Xcode: BUILD_DIR/vmia-x86_64, its own worker, laid out so
# that an x86-64 guest's addresses below 4 GiB are free (tools/macho_low.py: a page zero of one
# page, a reservation segment over the rest, not position-independent).
#
# ELFRuntimeWorker.app holds the arm64 slice alone: it is the AArch64 worker, which only the arm64
# slice starts; the x86_64 slice is its own worker (it enters the Seatbelt sandbox itself), so an
# x86_64 slice in the bundle would never run.
#
# Each is signed ad hoc as build_macos.sh and build_macos_rosetta.sh do, with rcodesign
# (tools/rcodesign.sh) for Apple's codesign: the arm64 vmia with the hypervisor entitlement
# (host/darwin/hv.plist), and ELFRuntimeWorker.app, its copy, with the App Sandbox's
# (host/darwin/sandbox.plist) and the hardened runtime; the x86-64 vmia with neither, as
# build_macos_rosetta.sh does (Rosetta has no Hypervisor.framework, and its worker enters the
# Seatbelt sandbox itself, host/darwin/launch.c).
#
#   sh runtime/tools/build_macos_cross.sh BUILD_DIR [--arch universal|arm64|x86_64] [--no-sign]
#
# ZIG names zig (default: zig on PATH; 0.15.2), RCODESIGN rcodesign (default: tools/rcodesign.sh
# fetches the pinned release). EXTRA_CFLAGS adds options to every compilation. --no-sign leaves
# zig's own ad hoc signature, without entitlements: check G's link, not a program to run.
#
# What it makes was compiled here and has not been run on a Mac until someone runs
# tests/release/macos_cross.sh there.
set -eu

usage() {
    printf '%s\n' 'usage: sh runtime/tools/build_macos_cross.sh BUILD_DIR [--arch universal|arm64|x86_64] [--no-sign]' >&2
    exit 2
}
[ "$#" -ge 1 ] || usage
out_dir=$1
shift
sign=1
arch=universal
while [ "$#" -gt 0 ]; do
    case "$1" in
        --no-sign) sign=0 ;;
        --arch)
            [ "$#" -ge 2 ] || usage
            arch=$2
            shift
            ;;
        *) usage ;;
    esac
    shift
done
if [ "$arch" = universal ]; then
    # Both slices, each built and signed alone, then joined; the thin x86-64 vmia goes.
    no_sign=
    [ "$sign" = 1 ] || no_sign=--no-sign
    sh "$0" "$out_dir" --arch arm64 $no_sign
    sh "$0" "$out_dir" --arch x86_64 $no_sign
    python3 "$(dirname -- "$0")/macho_fat.py" "$out_dir/vmia.universal" "$out_dir/vmia" "$out_dir/vmia-x86_64"
    mv -f "$out_dir/vmia.universal" "$out_dir/vmia"
    rm -f "$out_dir/vmia-x86_64"
    exit 0
fi
# macOS 15 at least (LC_BUILD_VERSION's minos): the oldest the release is checked on (macos-15 and
# macos-15-intel), and the first whose Rosetta runs AVX (host/darwin/rosetta_cpu.c).
case "$arch" in
    arm64) target=darwin-vmia triple=aarch64-macos.15.0 output=vmia ;;
    x86_64) target=darwin-x86_64-vmia triple=x86_64-macos.15.0 output=vmia-x86_64 ;;
    *) usage ;;
esac
runtime=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
mkdir -p "$out_dir"
build_dir=$(CDPATH= cd -- "$out_dir" && pwd)
zig=$(command -v "${ZIG:-zig}") || {
    printf '%s\n' 'build_macos_cross.sh: zig 0.15.2 is needed (ZIG; pip install ziglang==0.15.2)' >&2
    exit 1
}
if [ "$sign" = 1 ]; then
    rcodesign=$(sh "$runtime/tools/rcodesign.sh")
fi

. "$runtime/tools/sources.sh"
sources="$(runtime_target_sources "$runtime" "$target") $(runtime_sources "$runtime" darwin-objc-absent)"
cflags="$(runtime_target_cflags "$runtime" "$target") ${EXTRA_CFLAGS:-}"
stubs=$runtime/tools/macos-sdk-stubs
cc=$build_dir/zig-cc-$arch-macos
printf '#!/bin/sh\nexec %s cc -target %s "$@"\n' "'$zig'" "$triple" >"$cc.tmp"
chmod +x "$cc.tmp"
mv "$cc.tmp" "$cc"
objects_dir=$build_dir/obj-$arch

. "$runtime/tools/objects.sh"
objects_init "$runtime"
# shellcheck disable=SC2086 # one path or flag per word; paths contain no spaces
if ! objects=$(objects_compile "$objects_dir" "$cc" -O2 -Wall -Wextra -Werror -I "$runtime" \
        -isystem "$stubs" $cflags -- $sources); then
    # shellcheck disable=SC2086
    objects_failed "$objects_dir" $sources >&2
    exit 1
fi
set --
# Room after the load commands for rcodesign's LC_CODE_SIGNATURE, which zig adds itself to arm64
# images only (without it the x86_64 slice of a macOS 15 target has too little), and for
# tools/macho_low.py's segment.
[ "$arch" = arm64 ] || set -- -Wl,-headerpad,0x1000
# The frameworks of build_macos.sh but Cocoa, QuartzCore and Metal, which only the Objective-C
# units use; CoreGraphics, which ImageIO's callers need and the SDK's Cocoa brings in.
# shellcheck disable=SC2086
"$cc" $objects -F "$stubs/Frameworks" -framework IOKit -framework CoreFoundation -framework CFNetwork \
    -framework Security -framework IOSurface -framework ImageIO -framework CoreGraphics "$@" \
    -o "$build_dir/$output"
rm -rf "$objects_dir" "$cc"
# An x86-64 guest's addresses below 4 GiB (tools/macho_low.py), before the signature.
[ "$arch" = arm64 ] || python3 "$runtime/tools/macho_low.py" "$build_dir/$output"

bundle=
if [ "$arch" = arm64 ]; then
    bundle=$build_dir/ELFRuntimeWorker.app
    rm -rf "$bundle"
    mkdir -p "$bundle/Contents/MacOS"
    cp "$runtime/host/darwin/Info.plist" "$bundle/Contents/Info.plist"
    cp "$build_dir/vmia" "$bundle/Contents/MacOS/ELFRuntimeWorker"
fi
if [ "$sign" = 1 ]; then
    # rcodesign's own `verify` says it is not to be trusted yet: what is read back is the
    # signature's flags and entitlements; Apple's codesign --verify runs on a Mac
    # (tests/release/macos_cross.sh, tests/release/verify_archive.py).
    log=$build_dir/rcodesign-$arch.log
    : >"$log"
    # signed FILE FLAGS [ENTITLEMENT]: FILE carries an ad hoc signature with exactly FLAGS, and
    # ENTITLEMENT, or no entitlements at all without one.
    signed() {
        "$rcodesign" print-signature-info "$1" >"$log.info" 2>>"$log" &&
            grep -q "flags: CodeSignatureFlags($2)" "$log.info" || return 1
        if [ -n "${3:-}" ]; then grep -q "<key>$3</key>" "$log.info"; else ! grep -q '<key>' "$log.info"; fi
    }
    if [ "$arch" = arm64 ]; then
        if ! "$rcodesign" sign --entitlements-xml-file "$runtime/host/darwin/hv.plist" "$build_dir/vmia" >>"$log" 2>&1 ||
                ! "$rcodesign" sign --code-signature-flags runtime \
                    --entitlements-xml-file "$runtime/host/darwin/sandbox.plist" "$bundle" >>"$log" 2>&1 ||
                ! signed "$build_dir/vmia" ADHOC com.apple.security.hypervisor ||
                ! signed "$bundle/Contents/MacOS/ELFRuntimeWorker" 'ADHOC | RUNTIME' com.apple.security.app-sandbox; then
            tail -n 20 "$log" >&2
            printf '%s\n' 'build_macos_cross.sh: signing failed' >&2
            exit 1
        fi
    elif ! "$rcodesign" sign "$build_dir/$output" >>"$log" 2>&1 || ! signed "$build_dir/$output" ADHOC; then
        tail -n 20 "$log" >&2
        printf '%s\n' 'build_macos_cross.sh: signing failed' >&2
        exit 1
    fi
    rm -f "$log" "$log.info"
fi
