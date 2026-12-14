#!/bin/sh
# Builds the Apple Silicon macOS vmia on a host that is not a Mac (the release archive
# macos-arm64, refactor/51-release.md): zig cc for aarch64-macos, as check G links it, with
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
# Then it signs ad hoc as build_macos.sh does, with rcodesign (tools/rcodesign.sh) for Apple's
# codesign: vmia with the hypervisor entitlement (host/darwin/hv.plist), and ELFRuntimeWorker.app,
# its copy, with the App Sandbox's (host/darwin/sandbox.plist) and the hardened runtime.
#
#   sh runtime/tools/build_macos_cross.sh BUILD_DIR [--no-sign]
#
# ZIG names zig (default: zig on PATH; 0.15.2), RCODESIGN rcodesign (default: tools/rcodesign.sh
# fetches the pinned release). EXTRA_CFLAGS adds options to every compilation. --no-sign leaves
# zig's own ad hoc signature, without entitlements: check G's link, not a program to run.
#
# What it makes was compiled here and has not been run on a Mac until someone runs
# tests/release/macos_cross.sh there. The x86-64 vmia that Rosetta runs is not built: zig's
# Mach-O linker takes no x86-64 assembly (check G).
set -eu

case "$#:${2:-}" in
    1:|2:--no-sign) ;;
    *)
        printf '%s\n' 'usage: sh runtime/tools/build_macos_cross.sh BUILD_DIR [--no-sign]' >&2
        exit 2
        ;;
esac
out_dir=$1
sign=1
[ "$#" = 1 ] || sign=0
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
sources="$(runtime_target_sources "$runtime" darwin-vmia) $(runtime_sources "$runtime" darwin-objc-absent)"
cflags="$(runtime_target_cflags "$runtime" darwin-vmia) ${EXTRA_CFLAGS:-}"
stubs=$runtime/tools/macos-sdk-stubs
cc=$build_dir/zig-cc-aarch64-macos
printf '#!/bin/sh\nexec %s cc -target aarch64-macos.13.0 "$@"\n' "'$zig'" >"$cc.tmp"
chmod +x "$cc.tmp"
mv "$cc.tmp" "$cc"

. "$runtime/tools/objects.sh"
objects_init "$runtime"
# shellcheck disable=SC2086 # one path or flag per word; paths contain no spaces
if ! objects=$(objects_compile "$build_dir/obj" "$cc" -O2 -Wall -Wextra -Werror -I "$runtime" \
        -isystem "$stubs" $cflags -- $sources); then
    # shellcheck disable=SC2086
    objects_failed "$build_dir/obj" $sources >&2
    exit 1
fi
# The frameworks of build_macos.sh but Cocoa, QuartzCore and Metal, which only the Objective-C
# units use; CoreGraphics, which ImageIO's callers need and the SDK's Cocoa brings in.
# shellcheck disable=SC2086
"$cc" $objects -F "$stubs/Frameworks" -framework IOKit -framework CoreFoundation -framework CFNetwork \
    -framework Security -framework IOSurface -framework ImageIO -framework CoreGraphics -o "$build_dir/vmia"
rm -rf "$build_dir/obj" "$cc"

bundle=$build_dir/ELFRuntimeWorker.app
rm -rf "$bundle"
mkdir -p "$bundle/Contents/MacOS"
cp "$runtime/host/darwin/Info.plist" "$bundle/Contents/Info.plist"
cp "$build_dir/vmia" "$bundle/Contents/MacOS/ELFRuntimeWorker"
if [ "$sign" = 1 ]; then
    # rcodesign's own `verify` says it is not to be trusted yet: what is read back is the
    # signature's flags and entitlements; Apple's codesign --verify runs on a Mac
    # (tests/release/macos_cross.sh, tests/release/verify_archive.py).
    log=$build_dir/rcodesign.log
    # signed FILE FLAGS ENTITLEMENT: FILE carries an ad hoc signature with FLAGS and ENTITLEMENT.
    signed() {
        "$rcodesign" print-signature-info "$1" >"$log.info" 2>>"$log" &&
            grep -q "flags: CodeSignatureFlags($2)" "$log.info" && grep -q "<key>$3</key>" "$log.info"
    }
    if ! "$rcodesign" sign --entitlements-xml-file "$runtime/host/darwin/hv.plist" "$build_dir/vmia" >"$log" 2>&1 ||
            ! "$rcodesign" sign --code-signature-flags runtime \
                --entitlements-xml-file "$runtime/host/darwin/sandbox.plist" "$bundle" >>"$log" 2>&1 ||
            ! signed "$build_dir/vmia" ADHOC com.apple.security.hypervisor ||
            ! signed "$bundle/Contents/MacOS/ELFRuntimeWorker" 'ADHOC | RUNTIME' com.apple.security.app-sandbox; then
        tail -n 20 "$log" >&2
        printf '%s\n' 'build_macos_cross.sh: signing failed' >&2
        exit 1
    fi
    rm -f "$log" "$log.info"
fi
