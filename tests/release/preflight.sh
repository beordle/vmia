#!/bin/sh
# Build and exercise the release archive for the current host.
set -eu

case "${1:-$(uname -s):$(uname -m)}" in
    linux-aarch64|macos-rosetta-x86_64|wasm) target=$1 ;;
    Linux:x86_64) target=linux-x86_64 ;;
    Darwin:arm64) target=macos-arm64 ;;
    *) echo 'Unsupported preflight target or host' >&2; exit 2 ;;
esac

root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
cd "$root"
python3 tests/release/test_distribution.py
python3 tests/release/check_distribution.py
python3 runtime/tools/collect_notices.py --check
commit=$(git rev-parse --verify HEAD)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM

sh runtime/tools/release_artifact.sh "$target" preflight "$work"
python3 tests/release/verify_archive.py "$target" "$work/vmia-$target.tar.gz" preflight "$commit"

# Keep the verified archive's executables together for subsequent CI checks.
if [ -n "${VMIA_PREFLIGHT_OUT:-}" ]; then
    mkdir -p "$VMIA_PREFLIGHT_OUT"
    tar -xzf "$work/vmia-$target.tar.gz" -C "$VMIA_PREFLIGHT_OUT"
fi
