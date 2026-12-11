#!/bin/sh
# Build and package one release target with only its deliverables and notices.
# Usage: sh runtime/tools/release_artifact.sh TARGET VERSION OUT_DIR
set -eu

if [ "$#" -ne 3 ]; then
    echo "usage: $0 TARGET VERSION OUT_DIR" >&2
    exit 2
fi

target=$1
version=$2
case "$version" in
    ''|*[!a-zA-Z0-9._+-]*) echo "invalid release version: $version" >&2; exit 2 ;;
esac
case "$target" in
    linux-x86_64|linux-aarch64|macos-arm64|macos-rosetta-x86_64|windows-x86_64|windows-aarch64|wasm) ;;
    *) echo "unknown release target: $target" >&2; exit 2 ;;
esac

root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
mkdir -p "$3"
out=$(CDPATH= cd -- "$3" && pwd)
commit=$(git -C "$root" rev-parse --verify HEAD)
export EXTRA_CFLAGS="${EXTRA_CFLAGS:-} -DVMIA_BUILD_VERSION=\"$version\" -DVMIA_BUILD_COMMIT=\"$commit\""

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
name=vmia-$target
stage=$work/$name
build=$work/build
tools=$root/runtime/tools
mkdir "$stage"

case "$target" in
    linux-*)
        sh "$tools/build_linux.sh" "$build" --arch "${target#linux-}"
        cp -p "$build/vmia" "$stage/"
        ;;
    macos-arm64)
        sh "$tools/build_macos.sh" "$build"
        cp -p "$build/vmia" "$stage/"
        cp -pR "$build/ELFRuntimeWorker.app" "$stage/"
        ;;
    macos-rosetta-x86_64)
        sh "$tools/build_macos_rosetta.sh" "$stage/vmia"
        ;;
    windows-*)
        sh "$tools/build_windows.sh" "$build" --arch "${target#windows-}"
        case "$target" in windows-x86_64) exe=vmia.exe ;; *) exe=vmia-arm64.exe ;; esac
        cp -p "$build/$exe" "$stage/"
        ;;
    wasm)
        sh "$tools/build_wasm.sh" "$build"
        sh "$tools/build_wasm.sh" "$build" --mt
        cp -p "$build/vmia.wasm" "$build/vmia-mt.wasm" "$stage/"
        ;;
esac

cp "$root/LICENSE" "$root/README.md" "$root/SECURITY.md" "$root/THIRD_PARTY_NOTICES.md" "$root/RELEASE_SUPPORT.md" "$stage/"
while IFS= read -r notice; do
    mkdir -p "$stage/$(dirname "$notice")"
    cp "$root/$notice" "$stage/$notice"
done <"$tools/release_notices.txt"
printf 'vmia %s (%s)\n' "$version" "$commit" >"$stage/BUILD-INFO"

case "$target" in
    windows-*) (cd "$work" && zip -qr "$name.zip" "$name"); extension=zip ;;
    *)
        # Keep AppleDouble sidecars out of signed bundles extracted by non-Apple tar readers.
        COPYFILE_DISABLE=1 tar --no-xattrs -C "$work" -czf "$work/$name.tar.gz" "$name"
        extension=tar.gz
        ;;
esac
mv -f "$work/$name.$extension" "$out/"
