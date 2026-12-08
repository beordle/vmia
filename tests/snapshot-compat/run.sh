#!/bin/sh
# The golden corpus holds retired shared snapshot images. Check that the current
# worker rejects their format before running guest code.
#
#   sh tests/snapshot-compat/run.sh --linux WORKER [--windows WORKER] OUT_DIR
#
#   --linux WORKER     this build's Linux vmia
#   --windows WORKER   this build's vmia-engine-test.exe: the entries that list windows
#                      under "restore" are restored with it too, under wine (WINE, WINEPREFIX as
#                      tests/migrate/run.sh takes them)
#
# The restores run at once. Prints a line for each; exits 0 when all pass.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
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
wine=$(command -v "${WINE:-wine}" || true)
prefix=${WINEPREFIX:-$out/wineprefix}
. "$here/lib.sh"
if [ -n "$windows_worker" ]; then
    [ -n "$wine" ] || { printf 'snapshot-compat: wine not found; set WINE\n' >&2; exit 2; }
    windows_worker=$(windows_path "$(CDPATH= cd -- "$(dirname -- "$windows_worker")" && pwd)/${windows_worker##*/}")
    # The prefix is made here, once: the entries below start wine at once, and wines that each find
    # no prefix race to make it and its wineserver (one then fails with status 1, before vmia runs).
    timeout 300 env -i HOME="$HOME" PATH=/usr/bin:/bin WINEPREFIX="$prefix" WINEDEBUG=-all "$wine" wineboot -i \
        >"$out/wineboot.log" 2>&1 </dev/null || {
        printf 'snapshot-compat: wineboot failed (%s/wineboot.log)\n' "$out" >&2
        exit 1
    }
fi

# Restores ENTRY with RESTORER and writes its verdict line to OUT/ENTRY-RESTORER.verdict.
check() { # entry restorer
    name=$1-$2
    gzip -dc "$here/$1/snapshot.gz" >"$out/$1.snap.$2"
    if compat_restore "$2" "$here/$1/manifest" "$out/$1.snap.$2" "$out/$name.out" 4242:4242; then
        printf '%s: FAILED (accepted the retired snapshot format)\n' "$name"
    elif [ "$compat_status" -eq 125 ] && [ ! -s "$out/$name.out" ] &&
        grep -q 'unsupported snapshot format' "$out/$name.out.err"; then
        printf '%s: ok\n' "$name"
        return 0
    else
        printf '%s: FAILED (expected format rejection, received status %s)\n' "$name" "$compat_status"
    fi
    sed 's/^/    stderr: /' "$out/$name.out.err" | tail -n 5
}

# The entries at once; one entry's restores one after the other, since its guest takes the same
# files and ports in each.
pids=
for manifest in "$here"/*/manifest; do
    entry=$(basename "$(dirname "$manifest")")
    rm -f "$out/$entry"-*.verdict
    for restorer in $(manifest_value "$manifest" restore); do
        if [ "$restorer" = windows ] && [ -z "$windows_worker" ]; then
            printf '%s-windows: skipped (no Windows worker)\n' "$entry" >"$out/$entry-windows.verdict"
            continue
        fi
        check "$entry" "$restorer" >"$out/$entry-$restorer.verdict" 2>&1
    done &
    pids="$pids $!"
done
for pid in $pids; do wait "$pid" || :; done

passed=0 failed=
for verdict in "$out"/*.verdict; do
    cat "$verdict"
    case $(head -n 1 "$verdict") in
        *': ok') passed=$((passed + 1)) ;;
        *': skipped'*) ;;
        *) failed="$failed $(basename "$verdict" .verdict)" ;;
    esac
done
if [ -n "$failed" ]; then
    printf 'snapshot-compat: %d obsolete images refused, failed:%s\n' "$passed" "$failed"
    exit 1
fi
printf 'snapshot-compat: %d obsolete images refused\n' "$passed"
