#!/bin/sh
# The recompiler on two whole programs, by hand: too long for check X, and their source is not in
# the repository (runtime/refactor/63-recompiler-handoff.md says where it is from).
#
#   sh tests/recompiler/programs.sh PROGRAM SOURCE BUILT OUT STEP...
#
# PROGRAM  lua or sqlite. SOURCE: the directory with lvm.c, or with sqlite3.c.
# BUILT    the directory a whole tests/recompiler/run.sh BUILT left: its runner, rc_guest.
# OUT      everything written; a step uses what an earlier one left there.
# STEP     alone    the reading form built as a program of its own (rc_alone.c) against the native one
#          reading  every function of the reading form a run calls, beside the interpreter
#          running  the running form (level 10), a library a function, beside the interpreter; a
#                   library whose C has not changed since the last time is not compiled again
#          speed    lua only: three runs each of the native program and of the one `alone` left
# CC and ZIG are as for run.sh; OPT (default -O1) is how `alone` is compiled; it is built again each
# time. Exit status 1 and the differences when something is not the same.
set -eu
[ "$#" -ge 5 ] || { sed -n '2,/^set -eu/{/^set -eu/d;s/^# \{0,1\}//;p;}' "$0" >&2; exit 2; }
program=$1
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
runtime=$(CDPATH= cd -- "$here/../../runtime" && pwd)
source=$(CDPATH= cd -- "$2" && pwd)
built=$(CDPATH= cd -- "$3" && pwd)
mkdir -p "$4"
out=$(CDPATH= cd -- "$4" && pwd)
shift 4
cc=${CC:-cc}
zig=${ZIG:-zig}
jobs=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 1)
inputs=$here/programs
fail() { echo "programs: $program: $*" >&2; exit 1; }
[ -x "$built/rc_guest" ] || fail "no $built/rc_guest: sh tests/recompiler/run.sh $built first"

guest_flags="-target x86_64-linux-musl -mcpu=x86_64 -O2 -fno-sanitize=all -static -fno-pie -no-pie -Wl,--image-base=0x1000000"
guest=$out/$program
if [ ! -f "$guest" ]; then
    # shellcheck disable=SC2086,SC2046 # one flag or path per word
    case $program in
    lua)
        (cd "$source" && "$zig" cc $guest_flags -fno-vectorize -fno-slp-vectorize -fno-stack-protector -DLUA_USE_POSIX \
            $(ls ./*.c | grep -v -E '/(luac|onelua|ltests)\.c$') -lm -o "$guest.symbols")
        ;;
    sqlite)
        "$zig" cc $guest_flags -g -DSQLITE_THREADSAFE=0 -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_ENABLE_MATH_FUNCTIONS \
            -I "$source" "$source/sqlite3.c" "$inputs/sqlite.c" -o "$guest.symbols"
        ;;
    *) fail "not a program this knows" ;;
    esac
    strip -s -o "$guest" "$guest.symbols" # the recompiler is given no names
fi

# The run the C is made from, and that the comparisons repeat: `run_it DIR COMMAND...` has the
# command run the program on it, in a directory of its own.
run_it() {
    mkdir -p "$1"
    dir=$1
    shift
    case $program in
    lua) (cd "$dir" && "$@" "$guest" -e 'ROUNDS=3' "$inputs/lua-rounds.lua") ;;
    sqlite) (cd "$dir" && rm -f t.db t.db-journal t.db-wal t.db-shm && "$@" "$guest" t.db) ;;
    esac
}
run_it "$out/in.native" env >"$out/native.out"

emit() { # LEVEL DIR
    mkdir -p "$2"
    run_it "$out/in.emit" "$built/rc_guest" emit "$1" "$2" >"$2/emit.out" 2>"$2/emit.log" || { tail -3 "$2/emit.log" >&2; fail "the run that emits level $1 failed"; }
    cmp "$out/native.out" "$2/emit.out"
}
reading_form() { [ -f "$out/reading/reading.c" ] && [ "$out/reading/reading.c" -nt "$built/rc_guest" ] || emit 9 "$out/reading"; }
common="-std=c11 -D_GNU_SOURCE -fno-strict-aliasing -fwrapv -ffp-contract=off -I $runtime -I $runtime/host/posix"
loose="-Wno-int-conversion -Wno-incompatible-pointer-types"

alone() {
    reading_form
    # shellcheck disable=SC2086,SC2046
    (cd "$out/reading" && flags="$common -fno-pie -fno-builtin -DRC_ALONE" &&
        "$cc" $common -O2 -fno-pie -fno-builtin -Wall -Wextra -Werror -c "$here/rc_alone.c" && "$cc" $flags $loose ${OPT:--O1} -c reading_run.c && "$cc" $flags -c alone_data.c &&
        "$cc" -no-pie $(cat alone.flags) rc_alone.o reading_run.o alone_data.o reading.ld "$built"/runtime/*.o -lm -o "$out/alone") || fail "the text does not build"
    if [ "$program" = sqlite ]; then
        mkdir -p "$out/in.alone"
        (cd "$out/in.alone" && rm -f t.db t.db-journal t.db-wal t.db-shm && "$out/alone" t.db) >"$out/alone.out" 2>&1 || fail "alone: exit status $?"
        cmp "$out/native.out" "$out/alone.out" || { diff "$out/native.out" "$out/alone.out" | head -20; fail "alone: another output"; }
        echo "programs: sqlite: alone: the same $(wc -l <"$out/alone.out") lines"
        return
    fi
    mkdir -p "$out/in.alone"
    cp "$inputs"/lua/*.lua "$out/in.alone/" # an error says the script's name as it was given
    for script in "$inputs"/lua/*.lua; do
        name=${script##*/} want=0 got=0
        (cd "$out/in.alone" && "$guest" "$name") >"$out/want" 2>&1 || want=$?
        (cd "$out/in.alone" && "$out/alone" "$name") >"$out/got" 2>&1 || got=$?
        [ "$want" = "$got" ] && cmp "$out/want" "$out/got" || { diff "$out/want" "$out/got" | head -20; fail "alone: $name: exit status $got, native $want, or another output"; }
        echo "programs: lua: alone: $name: the same"
    done
}

reading() {
    reading_form
    flags="$common -O1 -shared -fPIC -finstrument-functions"
    # Twice, with other bytes in what no statement gave a value (run.sh).
    # shellcheck disable=SC2086
    (cd "$out/reading" && { "$cc" $flags $loose -ftrivial-auto-var-init=zero reading_run.c reading.ld -o reading_unset.so & first=$!; } &&
        "$cc" $flags $loose -ftrivial-auto-var-init=pattern reading_run.c reading.ld -o reading.so && wait "$first") || fail "the text does not build"
    pids=
    for share in 0 1 2 3; do
        run_it "$out/in.$share" "$built/rc_guest" "read-$share/4" "$out/reading" 20 >"$out/read.$share.out" 2>"$out/read.$share.log" &
        pids="$pids $!"
    done
    for pid in $pids; do wait "$pid" || fail "reading: a run failed: $out/read.*.log"; done
    for share in 0 1 2 3; do cmp "$out/native.out" "$out/read.$share.out"; done
    cat "$out"/read.?.log | sed -n 's/.*reading form run: \([0-9]*\) of \([0-9]*\) functions compared.*; \([0-9]*\) calls compared, \([0-9]*\) differ.*/\1 \2 \3 \4/p' |
        awk -v p="$program" '{f += $1; of = $2; c += $3; d += $4} END {printf "programs: %s: reading: %d of %d functions compared, %d calls, %d differ\n", p, f, of, c, d; exit NR != 4 || d != 0}' ||
        { grep -h ' differ' "$out"/reading/reading_run.?.txt | grep -v ', 0 differ' | head -20; fail "reading: not the same"; }
}

running() {
    form=$out/running
    emit 10 "$form"
    # A very large function is not optimized: the compiler's time grows faster than the text.
    # shellcheck disable=SC2086
    find "$form" -name 'f_*.c' -printf '%s %p\n' | sort -rn | while read -r bytes file; do
        [ -f "${file%.c}.so" ] && [ "${file%.c}.so" -nt "$file" ] || echo "$file" "$([ "$bytes" -gt 450000 ] && echo -O0 || echo -O1)"
    done | CC="$cc" FLAGS="$common -w -shared -fPIC" xargs -r -P "$jobs" -L1 sh -c '$CC $1 $FLAGS "$0" -o "${0%.c}.so.new" && mv "${0%.c}.so.new" "${0%.c}.so"' ||
        fail "running: a function does not build"
    run_it "$out/in.running" "$built/rc_guest" run "$form" 20 >"$out/running.out" 2>"$out/running.log" || { tail -3 "$out/running.log" >&2; fail "running: the run failed"; }
    cmp "$out/native.out" "$out/running.out"
    sed -n "s/^rc_guest: /programs: $program: running: /p" "$out/running.log"
    grep -q ' runs compared .*, 0 differ$' "$out/running.log" && grep -q ' checks of calls and returns, 0 failed$' "$out/running.log" || fail "running: not the same"
}

speed() {
    [ "$program" = lua ] && [ -x "$out/alone" ] || fail "speed: lua only, after alone"
    for round in 1 2 3; do
        for which in "$guest" "$out/alone"; do
            sh -c '"$1" "$2" >/dev/null; times' sh "$which" "$inputs/lua-speed.lua" | sed -n "2s|^\([^ ]*\) .*|programs: lua: speed: round $round: ${which##*/}: \1 user|p"
        done
    done
}

for step; do
    case $step in
    alone | reading | running | speed) "$step" ;;
    *) fail "no step $step" ;;
    esac
done
