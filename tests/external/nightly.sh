#!/bin/sh
# The full compatibility matrix (tests/external/README.md, section 6): every external suite, every
# case, on x86-64 linux-native (the oracle), the Linux worker (aot, shadow, and aot with the
# x86-64-v2 baseline) and, where wine is present, the Windows x64 worker under wine; and the aarch64
# builds. Needs an x86-64 Linux host.
#
#   sh tests/external/nightly.sh OUT
#
# Writes OUT/results/<suite>/<cell>.json (with logs of every case that does not pass),
# OUT/summary.json for a dashboard and OUT/summary.md, the pass counts per suite and cell and the
# largest failure clusters. Builds and the native cache live in OUT/work, so a second run reuses
# them. Exits 1 on any regression, unexpected pass or stale expectation, 2 on a setup error.
#
# Environment: ZIG (default: zig on PATH), WINE and WINEPREFIX as for wine, JOBS (default: the CPU
# count).
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
repository=$(CDPATH= cd -- "$here/../.." && pwd)
if [ "$#" -ne 1 ]; then
    printf 'usage: sh tests/external/nightly.sh OUT\n' >&2
    exit 2
fi
mkdir -p "$1"
out=$(CDPATH= cd -- "$1" && pwd)
zig=${ZIG:-zig}
jobs=${JOBS:-$(getconf _NPROCESSORS_ONLN)}

set -- --cell x86_64-linux-native --cell x86_64-linux-worker-aot --cell x86_64-linux-worker-shadow \
    --cell x86_64-linux-worker-aot@x86-64-v2
if command -v "${WINE:-wine}" >/dev/null 2>&1; then
    set -- "$@" --cell x86_64-windows-wine-shadow
else
    printf 'nightly: wine not found; the windows-wine cell is skipped\n'
fi

status=0
note() { # exit status of a step: keep the worst
    if [ "$1" -gt "$status" ]; then status=$1; fi
}
python3 "$here/import.py" --check || note 2
for suite in ltp gvisor; do
    step=0
    python3 "$repository/tests/elf-runtime/suite.py" --suite "$suite" "$@" --work "$out/work" \
        --results "$out/results" --zig "$zig" --jobs "$jobs" || step=$?
    note "$step"
    step=0
    python3 "$repository/tests/elf-runtime/suite.py" --suite "$suite" --cell aarch64-linux-native --build-only \
        --work "$out/work" --zig "$zig" --jobs "$jobs" || step=$?
    note "$step"
done
python3 "$here/matrix.py" summary "$out/results" "$out" || note 2
printf 'nightly: %s\n' "$out/summary.md"
exit "$status"
