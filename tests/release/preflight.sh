#!/bin/sh
# Build and exercise the release archive for the current host.
set -eu

case "$(uname -s):$(uname -m)" in
    Linux:x86_64) target=linux-x86_64 ;;
    Darwin:arm64) target=macos-arm64 ;;
    *) echo 'Release preflight requires Linux x86-64 or Apple Silicon macOS' >&2; exit 2 ;;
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
