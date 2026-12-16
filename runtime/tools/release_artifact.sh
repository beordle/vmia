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

cross=0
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
        # One universal vmia, its arm64 and x86_64 slices each signed and then joined
        # (tools/macho_fat.py), and the arm64 worker beside it. The arm64 slice runs AArch64 guests
        # and starts its own x86_64 slice for an x86-64 guest, which Rosetta runs; an Intel Mac runs
        # the x86_64 slice alone (refactor/06-hosts.md section 6.4.7). On a Mac, with Xcode;
        # elsewhere cross-built with zig, without Cocoa and Metal, and signed with rcodesign
        # (refactor/51-release.md).
        if [ "$(uname -s)" = Darwin ]; then
            sh "$tools/build_macos.sh" "$build"
            sh "$tools/build_macos_rosetta.sh" "$build/vmia-x86_64"
            python3 "$tools/macho_fat.py" "$build/vmia.universal" "$build/vmia" "$build/vmia-x86_64"
            mv -f "$build/vmia.universal" "$build/vmia"
        else
            cross=1
            sh "$tools/build_macos_cross.sh" "$build"
        fi
        cp -p "$build/vmia" "$stage/"
        cp -pR "$build/ELFRuntimeWorker.app" "$stage/"
        ;;
    macos-rosetta-x86_64)
        if [ -n "${VMIA_X86_COMPAT_UNICORN:-}" ]; then
            echo 'Release archives cannot include the optional Unicorn backend' >&2
            exit 2
        fi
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
        for module in vmia.wasm vmia-mt.wasm; do
            python3 "$tools/wasm_strip_debug.py" "$build/$module" "$stage/$module"
        done
        ;;
esac

# Published bundles point to their tag. Preflight and dry-run labels can use the build commit.
doc_ref=$commit
if [ "$(git -C "$root" rev-parse --quiet --verify "refs/tags/$version^{commit}")" = "$commit" ]; then
    doc_ref=$version
fi
source_docs="https://github.com/beordle/vmia/blob/$doc_ref"

cp "$root/LICENSE" "$root/SECURITY.md" "$stage/"

{
    printf '# VMIA Quick Start\n\nVMIA Alpha `%s` for `%s`.\n\n' "$version" "$target"
    case "$target" in
        linux-x86_64|macos-arm64)
            if [ "$cross" = 1 ]; then
                printf '%s\n\n' 'This build was cross-compiled on Linux and signed ad hoc there. The release workflow runs it on GitHub'"'"'s hosted macOS runners, Apple Silicon and Intel, which are virtual machines: not on a Mac with a user'"'"'s own setup. It has no window (`--gui` takes only `--gui=headless`) and no GPU (`--gpu`). If macOS refuses to open it, run `xattr -dr com.apple.quarantine .` once in this directory.'
            else
                printf '%s\n\n' 'The Alpha release checks ELF execution, checkpoint and restore on this host.'
            fi
            if [ "$target" = macos-arm64 ]; then
                printf '%s\n\n' 'Keep `ELFRuntimeWorker.app` beside `vmia`. `vmia` is one universal executable for Apple Silicon and Intel Macs. On Apple Silicon it runs AArch64 guests itself and runs an x86-64 guest (an x86-64 program, or a snapshot of one, such as the browser page saves) with its x86-64 part, which needs Rosetta: `softwareupdate --install-rosetta --agree-to-license`. On an Intel Mac it runs x86-64 guests only.'
            fi
            printf '%s\n' 'From the extracted directory, run the following commands. The shell downloads Alpine on first use.' \
                '' '```sh' './vmia --version' './vmia shell' '```'
            ;;
        linux-aarch64|macos-rosetta-x86_64)
            printf '%s\n' 'This preview archive is checked for contents and build metadata. Use a trusted Alpine root filesystem for the guest architecture.' \
                '' '```sh' './vmia --version' './vmia run --root /path/to/rootfs:ro /bin/busybox uname -m' '```'
            ;;
        windows-*)
            printf '%s\n' 'This preview archive is checked for contents and build metadata. Use a trusted Alpine root filesystem for the guest architecture. In PowerShell, run the following commands from the extracted directory.' \
                '' '```powershell'
            printf '.\\%s --version\n' "$exe"
            printf '.\\%s run --root "C:\\path\\to\\rootfs:ro" /bin/busybox uname -m\n' "$exe"
            printf '%s\n' '```'
            ;;
        wasm)
            printf '%s\n' 'This preview archive contains `vmia.wasm` and `vmia-mt.wasm` for a browser or Node.js embedder. Both modules support x86-64 and AArch64 guests. Use the cookbook for the browser runner and a trusted root filesystem.'
            ;;
    esac
    printf '\n%s\n\n' 'Use trusted programs, root filesystems, and snapshots. See the [security policy](SECURITY.md) for the trust model.'
    printf '%s\n\n' 'Check the archive against `SHA256SUMS.txt` from the same release. [BUILD-INFO](BUILD-INFO) records the version and commit.'
    printf '%s\n' '## Documentation' '' '- [Alpha release support](RELEASE_SUPPORT.md)' '- [Third-party notices](THIRD_PARTY_NOTICES.md)'
    printf '%s\n' "- [Source README]($source_docs/README.md)" "- [Cookbook]($source_docs/docs/cookbook.md)" \
        "- [Capability matrix]($source_docs/tests/matrix/CAPABILITY_MATRIX.md)"
} >"$stage/README.md"

while IFS= read -r notice; do
    mkdir -p "$stage/$(dirname "$notice")"
    cp "$root/$notice" "$stage/$notice"
done <"$tools/release_notices.txt"
printf 'vmia %s (%s)\n' "$version" "$commit" >"$stage/BUILD-INFO"
# The packaged documents, once everything else is staged: a relative link stays when the archive
# holds what it names, and points at the source at $doc_ref otherwise (CHANGELOG.md, tests/,
# .github/, ...); tests/release/verify_archive.py checks that no link is left broken.
for doc in THIRD_PARTY_NOTICES.md RELEASE_SUPPORT.md; do
    python3 "$tools/release_links.py" "$root/$doc" "$stage" "$source_docs" >"$stage/$doc"
done

case "$target" in
    windows-*) (cd "$work" && zip -qr "$name.zip" "$name"); extension=zip ;;
    *)
        # Keep AppleDouble sidecars out of signed bundles extracted by non-Apple tar readers.
        COPYFILE_DISABLE=1 tar --no-xattrs -C "$work" -czf "$work/$name.tar.gz" "$name"
        extension=tar.gz
        ;;
esac
mv -f "$work/$name.$extension" "$out/"
