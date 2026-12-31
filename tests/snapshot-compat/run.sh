#!/bin/sh
# Reject the streams of the retired formats 1 and 2 before any guest runs. No process memory belongs in Git.
#   sh tests/snapshot-compat/run.sh --linux WORKER [--windows WORKER] OUT_DIR
set -eu

linux_worker= windows_worker=
while [ "$#" -gt 0 ]; do
    case "$1" in
        --linux) linux_worker=$2; shift 2 ;;
        --windows) windows_worker=$2; shift 2 ;;
        -*) printf 'snapshot-compat: unknown option %s\n' "$1" >&2; exit 2 ;;
        *) break ;;
    esac
done
if [ "$#" -ne 1 ] || [ -z "$linux_worker" ]; then
    printf '%s\n' 'usage: sh tests/snapshot-compat/run.sh --linux WORKER [--windows WORKER] OUT_DIR' >&2
    exit 2
fi
mkdir -p "$1"
out=$(CDPATH= cd -- "$1" && pwd)

# The session probe reads 32 bytes. All retired samples had the same 16-byte
# preamble but for their format. Supply a synthetic first section header, with no guest payload.
for format in 1 2; do
    printf 'VMIASNAP\00'$format'\000\000\000\000\000\000\000\001\000\000\000\001\000\000\000\000\000\000\000\000\000\000\000' \
        >"$out/v$format.snap"
    test "$(wc -c <"$out/v$format.snap")" -eq 32
done

check() {
    label=$1
    shift
    status=0
    "$@" >"$out/$label.out" 2>"$out/$label.err" </dev/null || status=$?
    if [ "$status" -ne 125 ] || [ -s "$out/$label.out" ] ||
        ! grep -q 'unsupported snapshot format' "$out/$label.err"; then
        printf '%s: expected format rejection with status 125 and no guest output, got %s\n' "$label" "$status" >&2
        tail -n 5 "$out/$label.err" >&2
        exit 1
    fi
    printf '%s: ok\n' "$label"
}

for format in 1 2; do
    check "v$format-linux" timeout 60 "$linux_worker" restore --root / --user 4242:4242 "$out/v$format.snap"
done
if [ -n "$windows_worker" ]; then
    wine=$(command -v "${WINE:-wine}")
    prefix=${WINEPREFIX:-$out/wineprefix}
    windows_path() { printf 'Z:%s' "$1" | tr / '\\'; }
    exe=$(windows_path "$(CDPATH= cd -- "$(dirname -- "$windows_worker")" && pwd)/${windows_worker##*/}")
    for format in 1 2; do
        check "v$format-windows" timeout 300 env -i HOME="$HOME" PATH=/usr/bin:/bin WINEPREFIX="$prefix" WINEDEBUG=-all \
            "$wine" "$exe" restore --root 'Z:\' --user 4242:4242 "$(windows_path "$out/v$format.snap")"
    done
fi
