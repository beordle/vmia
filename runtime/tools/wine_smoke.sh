#!/bin/sh
# Runs the guest smoke test (tests/linux/smoke.c) with the Windows x64 shadow worker under wine,
# and compares the checks that fail with the list of known failures.
#
#   sh runtime/tools/wine_smoke.sh [OUT_DIR]
#
# The worker is the engine-test build (windows/build_x86_64_shadow.sh --engine-test), which runs
# the guest without an AppContainer, since wine has none. The run fails when a check fails that
# is not in tests/windows/smoke_expected_failures.txt, or when the guest does not finish, and it
# names the listed checks that pass now so that they can be taken off the list. It then runs the
# smoke test's instruction set checks (smoke isa) on an x86-64-v2 guest CPU, as tests/linux/run.sh
# does with the Linux worker, and its overlay checks with the root an overlay over a rootfs pack
# (--rootfs-writable), when python3 is there to pack it, and the FUSE test (tests/linux/fuse.c):
# a daemon and its clients in separate guest processes.
#
# Environment:
#   ZIG         zig executable (default: zig on PATH)
#   WINE        wine executable (default: wine on PATH)
#   WINEPREFIX  wine prefix to run in (default: OUT_DIR/wineprefix, created on the first run)
#   TIMEOUT     seconds the guest may run (default: 300)
set -eu

runtime=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
repository=$(CDPATH= cd -- "$runtime/.." && pwd)
expected_list=$repository/tests/windows/smoke_expected_failures.txt
zig=${ZIG:-zig}
wine=${WINE:-wine}
if [ "$#" -gt 0 ]; then
    out=$1
    mkdir -p "$out"
else
    out=$(mktemp -d)
    trap 'rm -rf "$out"' EXIT
fi
out=$(CDPATH= cd -- "$out" && pwd)
prefix=${WINEPREFIX:-$out/wineprefix}
wine=$(command -v "$wine") || { printf 'wine_smoke: wine not found; set WINE\n' >&2; exit 2; }

sh "$runtime/windows/build_x86_64_shadow.sh" "$out/build" --zig "$zig" --engine-test >"$out/build.log" 2>&1 || {
    tail -n 30 "$out/build.log" >&2
    exit 1
}
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$repository/tests/linux/smoke.c" -o "$out/smoke_pie"

# Wine sees the Linux file system as drive Z:.
windows_path() { printf 'Z:%s' "$1" | tr / '\\'; }
worker=$(windows_path "$out/build/elfrun-shadow-engine-test.exe")
guest=$(windows_path "$out/smoke_pie")

# The guest's standard streams are a terminal (script(1)), as when a person runs it, and its
# environment holds only what the run needs: the launcher passes its own environment on to the
# guest, and the smoke test checks that SMOKE_ENV arrives. The worker's /tmp is a tmpfs of each
# process, which a fork child does not see: the checks of files that several processes open
# (file locks) use a host directory mounted at /shared instead (SMOKE_SHARED_DIR).
rm -rf "$out/shared"
mkdir -p "$out/shared"
shared=$(windows_path "$out/shared")
# ELFRUN_TEST_HOOKS=1 tells the guest that the worker's test-only ioctls must answer (the
# engine-test build has them), so that the broker checks run rather than skip.
command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all SMOKE_ENV=yes ELFRUN_TEST_HOOKS=1"
command="$command SMOKE_SHARED_DIR=/shared '$wine' '$worker' run --mount '/shared=$shared' '$guest'"
status=0
(cd "$out" && timeout "${TIMEOUT:-300}" script -qfc "$command" /dev/null) >"$out/smoke.raw" 2>&1 </dev/null || status=$?
# The terminal's output has carriage returns and wine's cursor escapes; the checks print a line each.
escape=$(printf '\033')
tr -d '\r' <"$out/smoke.raw" | sed "s/$escape\\[[0-9;?]*[A-Za-z]//g" >"$out/smoke.out"

sed -e 's/#.*//' -e 's/[[:space:]]//g' -e '/^$/d' "$expected_list" | sort -u >"$out/expected"
# A check prints "ok NAME" or "FAIL NAME: DETAIL". Output of the guest's child processes can land
# inside a FAIL line before its colon (the worker does not keep a guest write in one piece yet);
# such a line names the longest listed check it starts with.
awk -v list="$out/expected" '
    BEGIN { while ((getline name < list) > 0) known[name] = 1 }
    /^ok / { print "ok", $2; next }
    /^FAIL / {
        name = substr($0, 6)
        if (index(name, ":")) name = substr(name, 1, index(name, ":") - 1)
        else for (k in known) if (index(name, k) == 1 && length(k) > length(best)) best = k
        if (best != "") name = best
        best = ""
        print "FAIL", name
    }' "$out/smoke.out" >"$out/results"
sed -n 's/^FAIL //p' "$out/results" | sort -u >"$out/failed"
sed -n 's/^ok //p' "$out/results" | sort -u >"$out/passed"

problems=0
if ! grep -qx 'PASSED\|FAILED' "$out/smoke.out"; then
    printf 'wine smoke: the guest did not finish (status %s); last output:\n' "$status"
    tail -n 20 "$out/smoke.out" | sed 's/^/    /'
    problems=1
fi
for name in $(comm -23 "$out/failed" "$out/expected"); do
    printf 'wine smoke: %s fails and is not a known failure:\n' "$name"
    grep "^FAIL $name:" "$out/smoke.out" | sed 's/^/    /'
    problems=1
done
for name in $(comm -12 "$out/passed" "$out/expected"); do
    printf 'wine smoke: %s passes now; remove it from %s\n' "$name" "${expected_list#"$repository"/}"
done
for name in $(comm -23 "$out/expected" "$out/failed" | comm -23 - "$out/passed"); do
    printf 'wine smoke: %s is a known failure but did not run\n' "$name"
done
# The instruction set (arch/x86_64/insn_isa.h): what x86-64-v2 lacks raises SIGILL at the
# instruction, with the registers before it, whose handler leaves by siglongjmp or returns past it
# with the red zone below RSP kept.
isa_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all"
isa_command="$isa_command '$wine' '$worker' run --cpu=x86-64-v2 '$guest' isa"
status=0
(cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$isa_command") >"$out/isa.raw" 2>&1 </dev/null || status=$?
tr -d '\r' <"$out/isa.raw" >"$out/isa.out"
for line in 'isa avx2 sigill' 'isa bmi2 sigill' 'isa movbe sigill' 'isa avx512 sigill' 'isa avx512-fp16 sigill' \
        'isa lzcnt 7' 'isa skip red zone 16'; do
    grep -qx "$line" "$out/isa.out" && continue
    printf 'wine smoke: smoke isa on x86-64-v2 did not print "%s" (status %s):\n' "$line" "$status"
    sed 's/^/    /' "$out/isa.out"
    problems=1
done

# FUSE inside the guest (refactor/12-fuse.md): a daemon on /dev/fuse and its clients, all guest
# processes; the mount point is in the host directory every process sees (/shared).
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$repository/tests/linux/fuse.c" -o "$out/fuse"
fuse_command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='$prefix' WINEDEBUG=-all"
fuse_command="$fuse_command '$wine' '$worker' run --mount '/shared=$shared' '$(windows_path "$out/fuse")' all /shared"
status=0
(cd "$out" && timeout "${TIMEOUT:-300}" sh -c "$fuse_command") >"$out/fuse.raw" 2>&1 </dev/null || status=$?
tr -d '\r' <"$out/fuse.raw" >"$out/fuse.out"
for line in 'client files checked' 'client daemon death checked' 'client umount checked' \
        'daemon passthrough checked' 'client passthrough checked' 'daemon read ends: ENODEV' PASSED; do
    grep -qx "$line" "$out/fuse.out" && continue
    printf 'wine smoke: fuse did not print "%s" (status %s):\n' "$line" "$status"
    tail -n 20 "$out/fuse.out" | sed 's/^/    /'
    problems=1
    break
done

# The root as an overlay of a tmpfs on a pack of the lower layer "smoke overlay" expects, which
# runtime/windows/build.py packs. The checks run in one process: a fork child would start from an
# empty tmpfs. The pack's files belong to root, as the guest is here (ELFRUN_FAKEROOT).
if command -v python3 >/dev/null 2>&1; then
    rm -rf "$out/lower" "$out/rootfs.bin"
    "$out/smoke_pie" overlay-lower "$out/lower"
    python3 -c 'import sys; from pathlib import Path; sys.path.insert(0, sys.argv[1]); from build import pack_rootfs
pack_rootfs(Path(sys.argv[2]), Path(sys.argv[3]).resolve(), (".",))' "$runtime/windows" "$out/lower" "$out/rootfs.bin"
    rootfs=$(windows_path "$out/rootfs.bin")
    status=0
    (cd "$out" && timeout "${TIMEOUT:-300}" env -i HOME="$HOME" PATH=/usr/bin:/bin WINEPREFIX="$prefix" WINEDEBUG=-all \
        ELFRUN_FAKEROOT=1 "$wine" "$worker" run --rootfs "$rootfs" --rootfs-writable "$guest" overlay) \
        >"$out/overlay.raw" 2>&1 </dev/null || status=$?
    tr -d '\r' <"$out/overlay.raw" >"$out/overlay.out"
    if [ "$status" -ne 0 ] || ! grep -qx PASSED "$out/overlay.out"; then
        printf 'wine smoke: the overlay checks failed (status %s):\n' "$status"
        grep -v '^ok ' "$out/overlay.out" | tail -n 20 | sed 's/^/    /'
        problems=1
    else
        printf 'wine smoke: %d overlay checks passed\n' "$(grep -c '^ok ' "$out/overlay.out")"
    fi
else
    printf 'wine smoke: overlay checks skipped (no python3 to pack a rootfs)\n'
fi
printf 'wine smoke: %d checks passed, %d failed (%d known)\n' "$(wc -l <"$out/passed")" \
    "$(wc -l <"$out/failed")" "$(comm -12 "$out/failed" "$out/expected" | wc -l)"
exit "$problems"
