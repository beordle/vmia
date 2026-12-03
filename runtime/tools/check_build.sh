#!/bin/sh
# Build checks that run on any Linux machine. Every refactoring step must pass them.
#
#   sh runtime/tools/check_build.sh [--full | --all-quick | --only A,B,...] [OUT_DIR]
#
# Levels. The default checks what the changes call for: the letters that the table "scenarios"
# below gives the paths changed since the merge base with CHECK_BASE (committed or not, and new
# files), with one line that says which letters and for which paths; a path the table does not
# know checks the development level. --all-quick is the development level: everything builds on
# every host (A B C D G W), the unit tests pass (E X), the Linux worker runs its guests (L), and
# the golden snapshots restore (R). --full adds the slow checks that run guests under wine (S N M)
# and the external conformance suites (U);
# CI runs it, and it is the level for merging into the main branch.
# --only picks letters.
#
# Every C compilation goes through a cache of objects that all runs share (tools/objects.sh:
# keyed on the compiler, its arguments and the preprocessed source), and every zig through zig's
# own cache (ZIG_GLOBAL_CACHE_DIR): a second run recompiles only what changed.
#
# A  core/ compiles with the host C compiler (Linux)
# B  core/, display/, arch/aarch64/ and macos/ compile for aarch64-macos (zig)
# C  Windows x64 worker links (zig)
# D  Windows ARM64 worker links (zig)
# G  macOS worker and launcher link (zig; unsigned, catches missing symbols)
# E  core/ unit tests build and pass (host C compiler)
# W  Windows host layer tests (tests/windows) build (zig); tests/windows/run.sh also runs them under Wine
# X  x86-64 and aarch64 translator (arch/*/) unit tests build and pass (host C compiler; x86-64
#    Linux host, skipped on other machines); with qemu-aarch64, aarch64 guest code translated by
#    arch/aarch64/ also runs on several emulated CPUs (zig builds it)
# L  Linux x86-64 worker builds and runs guest programs with each engine (x86-64 Linux host; zig builds
#    the guest programs). Skipped on other machines.
# S  Windows x64 worker runs the guest smoke test under wine (tools/wine_smoke.sh), with
#    the failures tests/windows/smoke_expected_failures.txt lists, and the Windows host layer
#    tests (tests/windows) run under wine. Skipped where wine is missing.
# N  Windows x64 worker sends guest sockets through a SOCKS5 server under wine
#    (tests/net/run.sh; L runs the same cases with the Linux worker). Skipped where wine or
#    python3 is missing.
# M  Snapshots cross hosts: the Linux x86-64 worker's go on in the Windows x64 worker under
#    wine and the other way (tests/migrate/run.sh). Needs an x86-64 Linux host; skipped where wine
#    is missing.
# R  Golden snapshots (tests/snapshot-compat): every snapshot that older builds and this one wrote
#    is restored by this build's Linux x86-64 worker and, under wine, its Windows x64 shadow worker,
#    and goes on as it did (runtime/refactor/11-snapshot.md, "黄金快照"). Runs after M, with M's
#    workers. Needs an x86-64 Linux host; without wine, the Linux worker alone.
# U  External conformance suites (tests/external): the vendored trees match their UPSTREAM digests,
#    and the smoke subsets of LTP and gVisor, built with zig, run on x86-64 linux-native (the
#    oracle), the Linux worker (aot and shadow) and, where wine is present, the Windows x64 worker
#    under wine, against the expectation files; the smoke subsets also build for aarch64. Needs an
#    x86-64 Linux host and python3; skipped on other machines. Builds and the native results are
#    kept in OUT_DIR/U, so a rerun with the same OUT_DIR is faster. In --full, not the development
#    level: a cold run builds both suites (minutes). The full matrix (every case of both suites) is
#    sh tests/external/nightly.sh OUT.
# P  performance gate (tests/perf/bench.py gate): a fixed subset of the benchmark suite, native
#    and the Linux worker's engines, each case's ratio to native compared with
#    tests/perf/baseline/linux-x86_64.json; fails above 1.75x the baseline ratio after a retry,
#    warns above 1.25x. Skipped where L is, and when not root (native cases run in a chroot).
#    Not in the default set: run it with --only P (tests/perf/README.md says why).
#
# Environment:
#   ZIG        zig executable (default: zig on PATH). Version 0.15.2 is known to work:
#                pip download ziglang==0.15.2 -d "$tmp/whl" --no-deps
#                pip install --target "$tmp/zigpkg" "$tmp"/whl/*.whl
#   CC         host C compiler for checks A, E, X and L (default: cc)
#   MACOS_SDK  path to a macOS SDK; when unset, check B uses the declaration stubs in
#              tools/macos-sdk-stubs for the few SDK headers zig does not ship
#   WINE       wine executable for checks S, N, M, R and U (default: wine on PATH); WINEPREFIX as for wine
#   MIGRATE_ROOTFS  an Alpine root directory: check M also moves a busybox shell (tests/migrate/run.sh)
#   CHECK_BASE the branch the default level compares with (default: origin/claude/wonderful-gates-ph48lt)
#   VMIA_OBJECT_CACHE  the cache of objects (default: ~/.cache/vmia/objects; off turns it off)
#   BUILD_JOBS how many compilations one build runs at once (default: the CPU count)
#   JOBS       how many checks run at once (default: the CPU count; 1 runs them one by one). The
#              build checks run first, then L, S, N, M and U, then R, then P alone; each verdict
#              line ends with its time
set -eu

runtime=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
quick=ABCDEGWXLR
full=ABCDEGWXLSNMRU

# What a changed path makes the default level check: the first pattern that matches it decides,
# "*" being the development level (--all-quick) and "-" none. Patterns are the shell's, on paths
# relative to the repository; a path that none matches checks the development level. The letters
# follow the builds' sections (sources.txt) and what each test script reads. A header counts for
# every build that can include it: abi/ and core/ include headers of arch/ and engine/, and every
# build has core/, so those headers check everything.
scenarios='
*.md                                -
runtime/refactor/*                  -
.github/*                           -
tests/elf-runtime/backends.py       U
tests/elf-runtime/suite.py          U
tests/elf-runtime/*                 -
tests/perf/*                        -
runtime/cli/*                       -
runtime/tools/macos-sdk-stubs/*     BG
runtime/tools/wine_smoke.sh         S
runtime/core/snapshot*              *M
runtime/core/*                      *
runtime/abi/*                       *
runtime/arch/*.h                    *
runtime/arch/x86_64/*               CLRX
runtime/arch/aarch64/*              BDGX
runtime/engine/*.h                  *
runtime/engine/*                    CLR
runtime/host/posix/*                ABEGLR
runtime/host/linux/*                AELR
runtime/host/darwin/*               BG
runtime/host/win32/*                CDWS
runtime/linux/*                     LR
runtime/windows/build.py            CS
runtime/windows/snapshot*           CDWSRM
runtime/windows/*                   CDWS
runtime/macos/*                     BG
runtime/display/*                   B
tests/core/*                        EX
tests/arch/*                        X
tests/windows/*                     WS
tests/linux/net.c                   LN
tests/linux/loopback.c              LN
tests/linux/*                       L
tests/net/*                         LN
tests/migrate/*                     M
tests/snapshot-compat/*             R
tests/external/*                    U
'

# The default level: the letters that the changes since the merge base with CHECK_BASE (default:
# origin/claude/wonderful-gates-ph48lt) call for, committed or not, with the files git does not
# track yet. Sets only, and prints one line that says which letters and for which paths.
choose_by_changes() {
    base_ref=${CHECK_BASE:-origin/claude/wonderful-gates-ph48lt}
    top=$(CDPATH= cd -- "$runtime/.." && pwd)
    if ! base=$(cd "$top" && git merge-base HEAD "$base_ref" 2>/dev/null); then
        only=$quick
        printf 'checks: %s (no merge base with %s; set CHECK_BASE)\n' "$only" "$base_ref"
        return
    fi
    changed=$(cd "$top" && { git diff --name-only "$base" && git ls-files --others --exclude-standard; } | sort -u)
    only= why=
    for path in $changed; do
        letters='*' pattern='(unlisted)'
        # The table's lines are two words each, and its patterns stay patterns.
        set -f
        # shellcheck disable=SC2086
        set -- $scenarios
        set +f
        while [ "$#" -ge 2 ]; do
            # shellcheck disable=SC2254 # the table holds patterns
            case $path in $1) pattern=$1 letters=$2; break ;; esac
            shift 2
        done
        [ "$pattern" != '(unlisted)' ] || pattern=$path
        case $letters in -) continue ;; \**) letters="$quick${letters#\*}" ;; esac
        only="$only$letters"
        case " $why " in *" $pattern "*) ;; *) why="$why $pattern" ;; esac
    done
    only=$(printf '%s' "$only" | fold -w1 | sort -u | tr -d '\n')
    if [ -z "$changed" ]; then
        printf 'checks: none, nothing changed since %s (--all-quick or --full check anyway)\n' "$base_ref"
    else
        printf 'checks: %s, for what changed since %s:%s\n' "${only:-none}" "$base_ref" "$why"
    fi
}

only=
while [ "$#" -gt 0 ]; do
    case "$1" in
        --full) only=$full; shift ;;
        --all-quick) only=$quick; shift ;;
        --only) only=$(printf '%s' "$2" | tr -d ', '); shift 2 ;;
        -h|--help) sed -n '2,/^set -eu/{/^set -eu/!p}' "$0"; exit 0 ;;
        -*) printf 'unknown option: %s\n' "$1" >&2; exit 2 ;;
        *) break ;;
    esac
done
[ -n "$only" ] || choose_by_changes
if [ "$#" -gt 0 ]; then
    out=$1
    mkdir -p "$out"
else
    out=$(mktemp -d)
    trap 'rm -rf "$out"' EXIT
fi
out=$(CDPATH= cd -- "$out" && pwd)
zig=${ZIG:-zig}
cc=${CC:-cc}
failed=

. "$runtime/tools/sources.sh"
. "$runtime/tools/objects.sh"
objects_init "$runtime"

want() { case "$only" in *"$1"*) return 0 ;; esac; return 1; }
pass() { printf 'check %s: ok\n' "$1"; }
skip() { printf 'check %s: skipped (%s)\n' "$1" "$2"; }
fail() { printf 'check %s: FAILED (%s)\n' "$1" "$2"; failed="$failed $1"; }
need_zig() {
    if ! command -v "$zig" >/dev/null 2>&1; then
        fail "$1" "zig not found; set ZIG"
        return 1
    fi
}

# Files that cannot compile in a check yet, with the reason. Each entry is
# "check:path:reason". Remove an entry in the commit that fixes it.
known_failures='
'

known() { # check path -> prints reason or nothing
    printf '%s\n' "$known_failures" | awk -F: -v c="$1" -v p="$2" '$1 == c && $2 == p { sub(/^[^:]*:[^:]*:/, ""); print }'
}

# compile_each CHECK DIR COMMAND... : compiles each of $files separately, many at once and through
# the shared cache of objects (tools/objects.sh), so that one failure does not hide the others;
# known failures are reported but tolerated.
compile_each() {
    check=$1; dir=$2; shift 2
    # shellcheck disable=SC2086 # one path per word; paths contain no spaces
    objects_compile "$dir" "$@" -- $files >/dev/null || :
    errors=0
    for file in $files; do
        rel=${file#"$runtime"/}
        object=$(objects_name "$dir" "$file")
        if [ ! -f "${object%.o}.failed" ]; then
            if [ -n "$(known "$check" "$rel")" ]; then
                printf '  %s: listed as a known failure but compiles now; remove it from known_failures\n' "$rel"
                errors=$((errors + 1))
            fi
        else
            reason=$(known "$check" "$rel")
            if [ -n "$reason" ]; then
                printf '  %s: known failure (%s)\n' "$rel" "$reason"
            else
                printf '  %s: error\n' "$rel"
                sed 's/^/    /' "${object%.o}.log" | head -n 20
                errors=$((errors + 1))
            fi
        fi
    done
    return "$errors"
}

check_A() {
    files="$(ls "$runtime"/core/*.c "$runtime"/core/fs/*.c "$runtime"/core/fs/fuse/*.c "$runtime"/core/net/*.c) $(runtime_sources "$runtime" host-linux)"
    # shellcheck disable=SC2046 # "-I DIR" pairs; paths contain no spaces
    if compile_each A "$out/A" "$cc" -std=c11 -D_GNU_SOURCE -O1 -Wall -Wextra -Werror -I "$runtime" \
            $(runtime_cflags "$runtime" host-linux); then
        pass A
    else
        fail A "core/ does not compile on Linux"
    fi
}

check_B() {
    need_zig B || return 0
    files=$(ls "$runtime"/core/*.c "$runtime"/core/fs/*.c "$runtime"/core/fs/fuse/*.c "$runtime"/core/net/*.c "$runtime"/display/*.c "$runtime"/host/darwin/*.c "$runtime"/arch/aarch64/*.c "$runtime"/abi/aarch64/*.c "$runtime"/abi/*.c \
               "$runtime"/arch/aarch64/*.S "$runtime"/macos/*.c)
    # shellcheck disable=SC2046
    set -- "$zig" cc -target aarch64-macos -std=c11 -O2 -Wall -Wextra -Werror -I "$runtime" \
        $(runtime_cflags "$runtime" host-darwin)
    if [ -n "${MACOS_SDK:-}" ]; then
        set -- "$@" -isysroot "$MACOS_SDK"
    else
        set -- "$@" -isystem "$runtime/tools/macos-sdk-stubs"
    fi
    if compile_each B "$out/B" "$@"; then pass B; else fail B "macOS objects"; fi
}

check_G() {
    need_zig G || return 0
    mkdir -p "$out/G"
    if [ -n "${MACOS_SDK:-}" ]; then sdk="-isysroot $MACOS_SDK"; else sdk="-isystem $runtime/tools/macos-sdk-stubs"; fi
    g_failed=
    for target in worker:"core core-macos host-darwin abi-aarch64 arch-aarch64 macos-worker" launcher:"core host-darwin macos-launcher"; do
        name=${target%%:*}
        sections=${target#*:}
        files=$(runtime_sources "$runtime" $sections)
        cflags=$(runtime_cflags "$runtime" $sections)
        # shellcheck disable=SC2086 # word lists; paths contain no spaces
        if ! "$zig" cc -target aarch64-macos -O2 -Wall -Wextra -Werror -I "$runtime" $cflags $sdk \
                $files -o "$out/G/$name" >"$out/G/$name.log" 2>&1; then
            sed 's/^/    /' "$out/G/$name.log" | tail -n 30
            g_failed="$g_failed $name"
        fi
    done
    if [ -z "$g_failed" ]; then pass G; else fail G "macOS link:$g_failed"; fi
}

check_C() {
    need_zig C || return 0
    if sh "$runtime/windows/build_x86_64.sh" "$out/C" --zig "$zig" >"$out/C.log" 2>&1; then
        pass C
    else
        sed 's/^/    /' "$out/C.log" | tail -n 30
        fail C "Windows x64 worker"
    fi
}

check_D() {
    need_zig D || return 0
    if sh "$runtime/windows/build_aarch64.sh" "$out/D" --zig "$zig" >"$out/D.log" 2>&1; then
        pass D
    else
        sed 's/^/    /' "$out/D.log" | tail -n 30
        fail D "Windows ARM64 worker"
    fi
}

check_E() {
    if [ -x "$runtime/../tests/core/run.sh" ] || [ -f "$runtime/../tests/core/run.sh" ]; then
        if CC="$cc" sh "$runtime/../tests/core/run.sh" "$out/E"; then pass E; else fail E "core unit tests"; fi
    else
        fail E "tests/core/run.sh is missing"
    fi
}

check_W() {
    need_zig W || return 0
    if ZIG="$zig" sh "$runtime/../tests/windows/run.sh" --build-only "$out/W" >"$out/W.log" 2>&1; then
        pass W
    else
        sed 's/^/    /' "$out/W.log" | tail -n 30
        fail W "Windows host layer tests"
    fi
}

check_X() {
    if [ "$(uname -s)" != Linux ] || [ "$(uname -m)" != x86_64 ]; then
        skip X "needs an x86-64 Linux host"
    elif CC="$cc" sh "$runtime/../tests/arch/run.sh" x86_64 "$out/X/x86_64" &&
        ZIG="$zig" CC="$cc" sh "$runtime/../tests/arch/run.sh" aarch64 "$out/X/aarch64"; then
        pass X
    else
        fail X "translator unit tests"
    fi
}

check_L() {
    if [ "$(uname -s)" != Linux ] || [ "$(uname -m)" != x86_64 ]; then
        skip L "needs an x86-64 Linux host"
    elif need_zig L; then
        if ZIG="$zig" CC="$cc" sh "$runtime/../tests/linux/run.sh" "$out/L" >"$out/L.log" 2>&1; then
            pass L
        else
            sed 's/^/    /' "$out/L.log" | tail -n 40
            fail L "Linux worker engines"
        fi
    fi
}

check_S() {
    if ! command -v "${WINE:-wine}" >/dev/null 2>&1; then
        skip S "wine not found; set WINE"
    elif need_zig S; then
        # The Windows host layer tests too (W builds them), among them the instance broker's
        # refusal across instances (tests/windows/test_broker.c).
        wine_command="env -i HOME=$HOME PATH=/usr/bin:/bin WINEPREFIX=${WINEPREFIX:-$out/S/wineprefix} WINEDEBUG=-all $(command -v "${WINE:-wine}")"
        if ZIG="$zig" sh "$runtime/tools/wine_smoke.sh" "$out/S" >"$out/S.log" 2>&1 &&
                ZIG="$zig" WINE="$wine_command" sh "$runtime/../tests/windows/run.sh" "$out/S/host" >>"$out/S.log" 2>&1; then
            # Checks that pass now although they are listed are reported, not failed.
            grep 'passes now' "$out/S.log" | sed 's/^/  /' || true
            pass S
        else
            sed 's/^/    /' "$out/S.log" | tail -n 40
            fail S "wine smoke test"
        fi
    fi
}

check_N() {
    if ! command -v "${WINE:-wine}" >/dev/null 2>&1; then
        skip N "wine not found; set WINE"
    elif ! command -v python3 >/dev/null 2>&1; then
        skip N "python3 not found"
    elif need_zig N; then
        if sh "$runtime/windows/build_x86_64.sh" "$out/N/build" --zig "$zig" --engine-test >"$out/N.log" 2>&1 &&
                ZIG="$zig" sh "$runtime/../tests/net/run.sh" wine "$out/N/build/elfrun-engine-test.exe" \
                    "$out/N" >>"$out/N.log" 2>&1; then
            pass N
        else
            sed 's/^/    /' "$out/N.log" | tail -n 40
            fail N "guest sockets under wine"
        fi
    fi
}

check_M() {
    if [ "$(uname -s)" != Linux ] || [ "$(uname -m)" != x86_64 ]; then
        skip M "needs an x86-64 Linux host"
    elif ! command -v "${WINE:-wine}" >/dev/null 2>&1; then
        skip M "wine not found; set WINE"
    elif need_zig M; then
        if ZIG="$zig" sh "$runtime/../tests/migrate/run.sh" "$out/M" >"$out/M.log" 2>&1; then
            grep 'skipped' "$out/M.log" | sed 's/^/  /' || true
            pass M
        else
            sed 's/^/    /' "$out/M.log" | tail -n 40
            fail M "snapshots across hosts"
        fi
    fi
}

check_U() {
    if [ "$(uname -s)" != Linux ] || [ "$(uname -m)" != x86_64 ]; then
        skip U "needs an x86-64 Linux host"
        return 0
    elif ! command -v python3 >/dev/null 2>&1; then
        skip U "python3 not found"
        return 0
    fi
    need_zig U || return 0
    set -- --cell x86_64-linux-native --cell x86_64-linux-worker-aot --cell x86_64-linux-worker-shadow
    if command -v "${WINE:-wine}" >/dev/null 2>&1; then
        set -- "$@" --cell x86_64-windows-wine-shadow
    else
        printf '  U: wine not found; the windows-wine cell is skipped\n'
    fi
    # The two suites run side by side, each with a quarter of the CPUs: L, S, N and M run guests
    # beside U. Each builds for aarch64 after its x86-64 run.
    u_jobs=$(( ($(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4) + 3) / 4 ))
    suite=$runtime/../tests/elf-runtime/suite.py
    u_failed=
    python3 "$runtime/../tests/external/import.py" --check >"$out/U.log" 2>&1 || u_failed="$u_failed vendored-trees"
    for name in ltp gvisor; do
        (
            python3 "$suite" --suite "$name" --subset smoke "$@" --work "$out/U" --zig "$zig" --jobs "$u_jobs" \
                >"$out/U-$name.log" 2>&1 || echo "$name" >>"$out/U-$name.failed"
            python3 "$suite" --suite "$name" --subset smoke --cell aarch64-linux-native --build-only \
                --work "$out/U" --zig "$zig" --jobs "$u_jobs" >>"$out/U-$name.log" 2>&1 ||
                echo "$name-aarch64" >>"$out/U-$name.failed"
        ) &
    done
    wait
    for name in ltp gvisor; do
        cat "$out/U-$name.log" >>"$out/U.log"
        if [ -f "$out/U-$name.failed" ]; then
            u_failed="$u_failed $(tr '\n' ' ' <"$out/U-$name.failed")"
            rm -f "$out/U-$name.failed"
        fi
    done
    grep -E '^x86_64-[a-z0-9@-]+: [0-9]+/[0-9]+ valid' "$out/U.log" | sed 's/^/  /' || true
    if [ -z "$u_failed" ]; then
        pass U
    else
        sed 's/^/    /' "$out/U.log" | tail -n 40
        fail U "external suites:$u_failed"
    fi
}

check_R() {
    if [ "$(uname -s)" != Linux ] || [ "$(uname -m)" != x86_64 ]; then
        skip R "needs an x86-64 Linux host"
        return
    fi
    # M's workers when M built them (R runs after it), else its own.
    linux=$out/M/linux/elfrun-linux windows=$out/M/windows/elfrun-engine-test.exe
    if [ ! -x "$linux" ]; then
        linux=$out/R/linux/elfrun-linux
        if ! sh "$runtime/linux/build.sh" "$out/R/linux" >"$out/R.log" 2>&1; then
            sed 's/^/    /' "$out/R.log" | tail -n 40
            fail R "Linux worker build"
            return
        fi
    fi
    if ! command -v "${WINE:-wine}" >/dev/null 2>&1; then
        windows=
    elif [ ! -f "$windows" ]; then
        windows=$out/R/windows/elfrun-engine-test.exe
        need_zig R || return 0
        if ! sh "$runtime/windows/build_x86_64.sh" "$out/R/windows" --zig "$zig" --engine-test >>"$out/R.log" 2>&1; then
            sed 's/^/    /' "$out/R.log" | tail -n 40
            fail R "Windows worker build"
            return
        fi
    fi
    if sh "$runtime/../tests/snapshot-compat/run.sh" --linux "$linux" ${windows:+--windows "$windows"} "$out/R" >>"$out/R.log" 2>&1; then
        [ -n "$windows" ] || printf '  restored by the Linux worker only: wine not found; set WINE\n'
        pass R
    else
        sed 's/^/    /' "$out/R.log" | tail -n 40
        fail R "golden snapshots"
    fi
}

check_P() {
    if [ "$(uname -s)" != Linux ] || [ "$(uname -m)" != x86_64 ]; then
        skip P "needs an x86-64 Linux host"
    elif [ "$(id -u)" != 0 ]; then
        skip P "needs root"
    elif ! command -v python3 >/dev/null 2>&1; then
        skip P "python3 not found"
    elif need_zig P; then
        if ZIG="$zig" CC="$cc" python3 "$runtime/../tests/perf/bench.py" gate --out "$out/P" >"$out/P.log" 2>&1; then
            grep '^gate: \(warning\|improved\)' "$out/P.log" | sed 's/^/  /' || true
            pass P
        else
            grep '^gate: ' "$out/P.log" | sed 's/^/    /'
            tail -n 20 "$out/P.log" | grep -v '^gate: ' | sed 's/^/    /'
            fail P "performance gate"
        fi
    fi
}

# The checks run in stages, each check of a stage in parallel: first those that only build or
# run unit tests, then those that run guest programs (L, S, N, M, U), so that the guests' timeouts do
# not compete with the builds for the CPU, then R, which restores with M's workers, and last the
# performance gate (P) on its own, since it measures. JOBS bounds how many run at once (default:
# the CPU count; JOBS=1 runs them one after another). Each check writes its report to
# $out/<check>.report; the
# reports are printed in the order below as their stage ends, with how long each check took.
jobs=${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)}
now() { date +%s; }

run_stage() {
    pids=
    for check in "$@"; do
        want "$check" || continue
        # POSIX sh cannot wait for whichever job ends first: when the stage is full, wait for the
        # oldest one still listed.
        set -- $pids
        if [ "$#" -ge "$jobs" ]; then
            wait "$1" || true
            shift
            pids=$*
        fi
        (
            began=$(now)
            "check_$check"
            printf '%s\n' "$(( $(now) - began ))" >"$out/$check.seconds"
        ) >"$out/$check.report" 2>&1 &
        pids="$pids $!"
    done
    wait
}

# Prints the reports of the checks given, in that order, and notes the failed ones.
report_stage() {
    for check in "$@"; do
        want "$check" || continue
        seconds=$(cat "$out/$check.seconds" 2>/dev/null || echo '?')
        # The verdict line gains the time; detail lines print as they are.
        sed "s/^\(check $check: .*\)\$/\1 [${seconds}s]/" "$out/$check.report"
        if grep -q "^check $check: FAILED" "$out/$check.report"; then
            failed="$failed $check"
        elif ! grep -q "^check $check: " "$out/$check.report"; then
            # The check stopped before its verdict (set -e in its subshell).
            printf 'check %s: FAILED (stopped before its verdict) [%ss]\n' "$check" "$seconds"
            failed="$failed $check"
        fi
    done
}

started=$(now)
run_stage A B G C D E W X
report_stage A B G C D E W X
run_stage L S N M U
report_stage L S N M U
run_stage R
report_stage R
run_stage P
report_stage P
if [ -n "$failed" ]; then
    printf 'failed checks:%s [%ss]\n' "$failed" "$(( $(now) - started ))"
    exit 1
fi
printf 'all requested checks passed [%ss]\n' "$(( $(now) - started ))"
