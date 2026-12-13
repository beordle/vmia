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

if [ "$target" != wasm ]; then
    cp "$tools/handoff.py" "$stage/"
fi

# Published bundles point to their tag. Preflight and dry-run labels can use the build commit.
doc_ref=$commit
if [ "$(git -C "$root" rev-parse --quiet --verify "refs/tags/$version^{commit}")" = "$commit" ]; then
    doc_ref=$version
fi
source_docs="https://github.com/beordle/vmia/blob/$doc_ref"

cp "$root/LICENSE" "$root/SECURITY.md" "$stage/"
sed "s|](tests/|]($source_docs/tests/|g" "$root/THIRD_PARTY_NOTICES.md" >"$stage/THIRD_PARTY_NOTICES.md"
sed -e "s|](tests/|]($source_docs/tests/|g" -e "s|](\.github/|]($source_docs/.github/|g" \
    "$root/RELEASE_SUPPORT.md" >"$stage/RELEASE_SUPPORT.md"

{
    printf '# VMIA Quick Start\n\nVMIA Alpha `%s` for `%s`.\n\n' "$version" "$target"
    case "$target" in
        linux-x86_64|macos-arm64)
            printf '%s\n\n' 'The Alpha release checks ELF execution, checkpoint and restore on this host.'
            if [ "$target" = macos-arm64 ]; then
                printf '%s\n\n' 'Keep `ELFRuntimeWorker.app` beside `vmia`.'
            fi
            printf '%s\n' 'From the extracted directory, run the following commands. The shell downloads Alpine on first use.' \
                '' '```sh' './vmia --version' './vmia shell -- cat /etc/alpine-release' './vmia shell' '```' \
                '' 'Expect 3.21.3 on a fresh install. Type `exit` to return. Your home and installed packages persist across launches.'
            ;;
        linux-aarch64|macos-rosetta-x86_64)
            printf '%s\n' 'This preview archive is checked for contents and build metadata. Use a trusted Alpine root filesystem for the guest architecture.' \
                '' '```sh' './vmia --version' './vmia run --root /path/to/rootfs:ro /bin/busybox uname -m' '```'
            ;;
        windows-*)
            if [ "$target" = windows-aarch64 ]; then
                printf '%s\n\n' 'ARM64 preview. Cross-compiled only. Native testing covers x64.'
            fi
            printf 'Extract the ZIP and double-click `%s` to open a Linux shell. The first launch needs internet access to download and verify Alpine.\n\n' "$exe"
            printf '%s\n' 'In the Linux shell, try the following commands.' '' '```sh' \
                'cat /etc/alpine-release' 'echo hello > /root/note' 'exit' '```' ''
            printf '%s\n' 'Open PowerShell in the extracted folder to read the saved file or start another shell.' '' '```powershell'
            printf '.\\%s shell -- cat /root/note\n.\\%s shell\n' "$exe" "$exe"
            printf '%s\n' '```' '' 'Your home and packages persist under `%LOCALAPPDATA%\VMIA`. Use Tab to complete a filename, Up to recall a command, Ctrl+C to interrupt a foreground command and Ctrl+D at an empty prompt to leave.' \
                '' 'Setup shows download progress and retries temporary connection failures twice. In the Linux shell, run `apk add vim nano` to install both editors. BusyBox includes `top`. Press `q` to exit Top.' \
                '' 'If setup fails, run the last command in PowerShell to see the error. Check internet access and write permissions, then retry.'
            ;;
        wasm)
            printf '%s\n' 'This preview archive contains `vmia.wasm` and `vmia-mt.wasm` for a browser or Node.js embedder. Both modules support x86-64 and AArch64 guests. Use the cookbook for the browser runner and a trusted root filesystem.'
            ;;
    esac
    if [ "$target" != wasm ]; then
        printf '\n%s\n' 'For controlled transfers of a pinned pack and its private writable upper, see [handoff.py](handoff.py) and the cookbook. The optional controller uses Python 3 with SQLite.'
    fi
    printf '\n%s\n\n' 'Use trusted programs, root filesystems, and snapshots. See the [security policy](SECURITY.md) for the trust model.'
    printf '%s\n\n' 'Check the archive against `SHA256SUMS.txt` from the same release. [BUILD-INFO](BUILD-INFO) records the version and commit.'
    printf '%s\n' '## Documentation' '' '- [Alpha release support](RELEASE_SUPPORT.md)' '- [Third-party notices](THIRD_PARTY_NOTICES.md)'
    printf '%s\n' "- [Source README]($source_docs/README.md)" "- [Installation and offline setup]($source_docs/docs/install.md)" "- [Cookbook]($source_docs/docs/cookbook.md)" \
        "- [Capability matrix]($source_docs/tests/matrix/CAPABILITY_MATRIX.md)"
} >"$stage/README.md"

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
