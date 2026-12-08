#!/bin/sh
# Runs the shared translation tests (tests/linux/share.c; runtime/refactor/27-shared-translations.md)
# with the Windows x64 worker under wine, as tests/linux/run.sh runs them with the Linux worker: once
# with the instance's processes sharing translations, checking the engine's statistics as run.sh
# does, and once with --debug shadow-no-share, where the same programs pass and no process shares.
#
#   sh runtime/tools/wine_share.sh [OUT_DIR]
#
# The test is a glibc program that loads its libraries with dlopen, so it runs in a root directory
# with them and the host's dynamic linker and libc at their own paths (as wine_smoke.sh's dlopen
# checks do); it runs itself by the path SHARE_SELF names. Not run: `share reload` and `share fixed`, which map a
# library or a page of their own over a library's code (MAP_FIXED): the Windows worker's loader
# refuses that, sharing or not (host/win32/image.c, map_file).
#
# `share linked` hangs where the diverter cannot find a shared block the process never looked up
# while it leaves sharing (engine/shadow/x86_64.c, share_block_at_locked): TIMEOUT ends it.
#
# Each process's statistics are its own here: a fork child is a new worker, which starts with none
# (the Linux worker's count its parent's until the fork).
#
# Environment:
#   ZIG         zig executable (default: zig on PATH)
#   WINE        wine executable (default: wine on PATH)
#   WINEPREFIX  wine prefix to run in (default: OUT_DIR/wineprefix, created on the first run)
#   TIMEOUT     seconds a test may run (default: 300)
#   CC          host C compiler (default: cc)
set -eu

runtime=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
repository=$(CDPATH= cd -- "$runtime/.." && pwd)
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
wine=$(command -v "$wine") || { printf 'wine_share: wine not found; set WINE\n' >&2; exit 2; }
command -v "${CC:-cc}" >/dev/null 2>&1 && command -v ldd >/dev/null 2>&1 ||
    { printf 'wine_share: no host C compiler (CC) or ldd\n' >&2; exit 2; }

sh "$runtime/tools/build_windows.sh" "$out/build" --zig "$zig" --engine-test >"$out/build.log" 2>&1 || {
    tail -n 30 "$out/build.log" >&2
    exit 1
}
# Wine sees the Linux file system as drive Z:.
windows_path() { printf 'Z:%s' "$1" | tr / '\\'; }
worker=$(windows_path "$out/build/vmia-engine-test.exe")

root=$out/share-root
rm -rf "$root"
mkdir -p "$root/t"
"${CC:-cc}" -O1 -pthread "$repository/tests/linux/share.c" -o "$root/t/share" -ldl
"${CC:-cc}" -O1 -shared -fPIC -DLIBRARY_VALUE=1 "$repository/tests/linux/share.c" -o "$root/t/libshare_a.so"
"${CC:-cc}" -O1 -shared -fPIC -DLIBRARY_VALUE=2 "$repository/tests/linux/share.c" -o "$root/t/libshare_b.so"
for file in $(ldd "$root/t/share" | sed -n 's/^[^/]*\(\/[^ ]*\) (0x[0-9a-f]*)$/\1/p'); do
    mkdir -p "$root$(dirname "$file")"
    cp -L "$file" "$root$file"
done

problems=0
passed=0
# Runs `share ARGS...` as test NAME with the engine's statistics, the instance's processes sharing
# translations (SHARE 1) or not (0, --debug shadow-no-share): it must exit 0 and print PASSED.
run() { # name share args...
    name=$1 share=$2
    shift 2
    status=0
    if [ "$share" = 0 ]; then share='--debug shadow-no-share'; else share=; fi
    # shellcheck disable=SC2086 # $share is an option and its value, or nothing
    (cd "$out" && timeout "${TIMEOUT:-300}" env -i HOME="$HOME" PATH=/usr/bin:/bin WINEPREFIX="$prefix" \
        WINEDEBUG=-all "$wine" "$worker" run --debug shadow-stats $share -e SHARE_SELF=/t/share \
        --root "$(windows_path "$root")" /t/share "$@") >"$out/$name.raw" 2>&1 \
        </dev/null || status=$?
    tr -d '\r' <"$out/$name.raw" >"$out/$name.out"
    if [ "$status" -eq 0 ] && grep -qx PASSED "$out/$name.out"; then
        passed=$((passed + 1))
        return 0
    fi
    printf 'wine share: %s failed (status %s):\n' "$name" "$status"
    grep -v '^vmia-x86-shadow: stats ' "$out/$name.out" | tail -n 20 | sed 's/^/    /'
    problems=1
    return 1
}
# Statistic FIELD of the Nth process of test NAME to end.
stat() { # name n field
    sed -n 's/^vmia-x86-shadow: stats //p' "$out/$1.out" | sed -n "$2p" | tr ' ' '\n' | sed -n "s/^$3=//p"
}
# Checks CONDITION, a shell expression, for test NAME.
check() { # name description condition
    if eval "$3" 2>/dev/null; then
        passed=$((passed + 1))
    else
        printf 'wine share: %s: %s failed:\n' "$1" "$2"
        grep '^vmia-x86-shadow: stats ' "$out/$1.out" | sed 's/^/    /'
        problems=1
    fi
}

# Sharing. Two processes run the same program one after the other (forked and exec'd by a third):
# the second finds the blocks the first one translated in the index, and translates next to none.
if run adopt 1 adopt; then
    check adopt "the second process adopted the first one's blocks" \
        '[ "$(stat adopt 2 shared_adopted)" -ge 200 ] && [ "$(stat adopt 2 blocks)" -le 50 ]'
fi
# Statistic FIELD summed over the processes of test NAME.
total() { # name field
    sed -n 's/^vmia-x86-shadow: stats //p' "$out/$1.out" | tr ' ' '\n' | sed -n "s/^$2=//p" |
        awk '{ sum += $1 } END { print sum + 0 }'
}
# Two processes with the two libraries at each other's addresses, each calling its own.
if run hazard 1 hazard strict; then
    check hazard "the processes shared" '[ "$(total hazard shared_adopted)" -gt 0 ]'
fi
# The patcher shares the sibling's translations of the library, patches it while a thread runs it
# (it leaves sharing, its other thread stopped where it is in shared code: shared_diversions), and
# runs the new code; the sibling never leaves.
if run patch 1 patch strict; then
    check patch "the patcher shared and left sharing, its thread stopped in shared code, the sibling did not leave" \
        '[ "$(stat patch 1 shared_exits)" = 1 ] && [ "$(stat patch 2 shared_exits)" = 0 ] &&
         [ "$(stat patch 1 shared_adopted)" -gt "$(stat patch 3 shared_adopted)" ] &&
         [ "$(stat patch 1 shared_diversions)" -gt 0 ]'
fi
# A process that left sharing shares again after execve, and leaves again.
if run rejoin 1 rejoin first; then
    check rejoin "the process left sharing in both programs" '[ "$(stat rejoin 1 shared_exits)" = 2 ]'
fi
# A fork child and its parent translate at once, each into its own part of the shared banks.
if run forkspace 1 forkspace; then
    check forkspace "both published" '[ "$(stat forkspace 1 shared_published)" -gt 0 ] &&
        [ "$(stat forkspace 2 shared_published)" -gt 0 ]'
fi
# A fault in a shared block that the second process reached by a link the first one made: it is
# located through the index's pages.
if run fault 1 fault; then
    check fault "the fault was located through the index" \
        '[ "$(stat fault 2 shared_located)" -gt "$(stat fault 3 shared_located)" ]'
fi
# The second process leaves sharing while its thread loops in a shared block it reached only by the
# links the first one made: the diverter finds the block through the index (shared_located) and
# stops the thread there; without that the process would never finish leaving.
if run linked 1 linked; then
    check linked "the process left, its thread stopped in a block found through the index" \
        '[ "$(stat linked 2 shared_exits)" = 1 ] && [ "$(stat linked 2 shared_located)" -gt 0 ] &&
         [ "$(stat linked 2 shared_diversions)" -gt 0 ]'
fi

# --debug shadow-no-share: the same programs pass, and no process adopts or publishes anything.
for test in 'adopt' 'hazard strict' 'patch strict' 'rejoin first' 'forkspace' 'fault' 'linked'; do
    name=${test%% *}-unshared
    # shellcheck disable=SC2086 # the test's words are its arguments
    if run "$name" 0 $test; then
        check "$name" "no process shares" \
            '! sed -n "s/^vmia-x86-shadow: stats //p" "$out/$name.out" |
               grep -v " shared_adopted=0 shared_published=0 " | grep -q .'
    fi
done
printf 'wine share: %d checks passed\n' "$passed"
exit "$problems"
