#!/bin/sh
# Prints the path of rcodesign, the Mach-O signer that tools/build_macos_cross.sh signs with on a
# host that is not a Mac (refactor/49-release.md, section 3). One pinned release of
# apple-codesign (https://github.com/indygreg/apple-platform-rs, MPL-2.0), checked against the
# SHA-256 below (the values of that release's own SHA256SUMS) before it is run, and kept in
# DIR (default ~/.cache/vmia/rcodesign-VERSION).
#
#   sh runtime/tools/rcodesign.sh [DIR]
#
# RCODESIGN, when set, names an rcodesign to use instead; it must be this version.
set -eu

version=0.29.0
if [ -n "${RCODESIGN:-}" ]; then
    found=$("$RCODESIGN" --version 2>/dev/null || true)
    if [ "$found" != "apple-codesign $version" ]; then
        printf 'rcodesign.sh: RCODESIGN=%s is "%s", not apple-codesign %s\n' "$RCODESIGN" "$found" "$version" >&2
        exit 1
    fi
    printf '%s\n' "$RCODESIGN"
    exit 0
fi
case "$(uname -s)-$(uname -m)" in
    Linux-x86_64)
        asset=apple-codesign-$version-x86_64-unknown-linux-musl
        sum=dbe85cedd8ee4217b64e9a0e4c2aef92ab8bcaaa41f20bde99781ff02e600002
        ;;
    Linux-aarch64)
        asset=apple-codesign-$version-aarch64-unknown-linux-musl
        sum=4af92c87ddf52f5f2d1258a3b4e56c7dcb8f1b2468df744976c5f139e031961f
        ;;
    *)
        printf 'rcodesign.sh: no pinned rcodesign for %s %s; on a Mac, build with build_macos.sh\n' \
            "$(uname -s)" "$(uname -m)" >&2
        exit 1
        ;;
esac
dir=${1:-${HOME:?HOME is not set}/.cache/vmia/rcodesign-$version}
if [ -x "$dir/rcodesign" ] && [ "$("$dir/rcodesign" --version 2>/dev/null)" = "apple-codesign $version" ]; then
    printf '%s\n' "$dir/rcodesign"
    exit 0
fi
mkdir -p "$dir"
work=$(mktemp -d "$dir/fetch.XXXXXX")
trap 'rm -rf "$work"' EXIT
url="https://github.com/indygreg/apple-platform-rs/releases/download/apple-codesign%2F$version/$asset.tar.gz"
curl --proto '=https' -fsSL --retry 3 -o "$work/a.tar.gz" "$url" >&2
actual=$(sha256sum "$work/a.tar.gz" | cut -d' ' -f1)
if [ "$actual" != "$sum" ]; then
    printf 'rcodesign.sh: %s has SHA-256 %s, not %s\n' "$url" "$actual" "$sum" >&2
    exit 1
fi
tar -xzf "$work/a.tar.gz" -C "$work" "$asset/rcodesign" "$asset/COPYING"
mv -f "$work/$asset/COPYING" "$dir/COPYING"
mv -f "$work/$asset/rcodesign" "$dir/rcodesign"
printf '%s\n' "$dir/rcodesign"
