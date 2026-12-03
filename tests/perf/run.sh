#!/bin/sh
# Measures what the Linux x86-64 worker's translating engines cost against the host running the
# same programs natively: time on call-heavy code (calls.c, and the host's python3 running
# pyloop.py) and memory of many forked processes (forks.c). Results are for comparing builds on
# one machine; runtime/refactor/perf-shadow.md records them.
#
#   sh tests/perf/run.sh [OUT_DIR]
#
# Needs an x86-64 Linux host, zig for the static musl guest programs (ZIG, default: zig on PATH)
# and python3. CC selects the compiler for the worker and the dynamically linked programs.
# PERF_SCALE multiplies the work of calls.c (default 1); PERF_REPEAT is how often each timing runs,
# of which the fastest is reported (default 3); PERF_FORKS is the number of children forks.c
# starts (default 16); PERF_INSTANCES the number of separate python3 processes whose memory is
# measured together (default 4); PERF_ENGINES the engines to run (default "native shadow aot").
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
runtime=$(CDPATH= cd -- "$here/../../runtime" && pwd)
zig=${ZIG:-zig}
scale=${PERF_SCALE:-1}
repeat=${PERF_REPEAT:-3}
forks=${PERF_FORKS:-16}
instances=${PERF_INSTANCES:-4}
engines=${PERF_ENGINES:-native shadow aot}
if [ "$#" -gt 0 ]; then
    out=$1
    mkdir -p "$out"
else
    out=$(mktemp -d)
    trap 'rm -rf "$out"' EXIT
fi
out=$(CDPATH= cd -- "$out" && pwd)

sh "$runtime/linux/build.sh" "$out"
worker=$out/elfrun-linux
"$zig" cc -target x86_64-linux-musl -O2 -static "$here/calls.c" -o "$out/calls"
"$zig" cc -target x86_64-linux-musl -O2 -static "$here/forks.c" -o "$out/forks"
"${CC:-cc}" -O2 "$here/forks.c" -o "$out/forks_dynamic"
python=$(command -v python3)

# The AOT engine's cache starts empty: its first run translates (and is not timed), later runs
# load.
ELFRUN_CACHE_DIR=$out/cache
export ELFRUN_CACHE_DIR
rm -rf "$ELFRUN_CACHE_DIR"

# Runs PROGRAM with ARGS under ENGINE: natively for "native", else in the worker, with the
# engine's statistics on stderr.
run_engine() { # engine program args...
    engine=$1
    shift
    if [ "$engine" = native ]; then
        "$@"
    else
        env ELFRUN_ENGINE="$engine" ELFRUN_SHADOW_STATS=1 "$worker" "$@"
    fi
}

printf '== time (ms, fastest of %s runs; calls.c scale %s)\n' "$repeat" "$scale"
for engine in $engines; do
    if [ "$engine" = aot ]; then
        run_engine aot "$out/calls" all 1 >/dev/null 2>&1
        run_engine aot "$python" -S "$here/pyloop.py" >/dev/null 2>&1
    fi
    : >"$out/time.$engine"
    run=0
    while [ "$run" -lt "$repeat" ]; do
        run_engine "$engine" "$out/calls" all "$scale" >>"$out/time.$engine" 2>"$out/calls.$engine.err"
        run_engine "$engine" "$python" -S "$here/pyloop.py" >>"$out/time.$engine" 2>/dev/null
        run=$((run + 1))
    done
    # Each line is "NAME ... MS ms": keep the smallest MS per name, in first-seen order.
    awk -v engine="$engine" '
        { name = $1; ms = $(NF - 1) + 0
          if (!(name in best)) { order[++count] = name; best[name] = ms }
          else if (ms < best[name]) best[name] = ms }
        END { for (i = 1; i <= count; ++i) printf "%-7s %-9s %8.1f\n", engine, order[i], best[order[i]] }' \
        "$out/time.$engine"
    sed -n "s/^elfrun-x86-shadow: stats /$engine  stats /p" "$out/calls.$engine.err"
done

# Memory of `forks N` once every child is ready: the process tree's sum (memory.py), and how
# much the system's commit charge grew while it started (other processes on the machine add
# noise to the latter).
committed() { awk '/^Committed_AS:/ { print $2 }' /proc/meminfo; }
printf '== forks (%s children; KiB)\n' "$forks"
for program in forks forks_dynamic; do
    for engine in $engines; do
        fifo=$out/forks.fifo
        rm -f "$fifo"
        mkfifo "$fifo"
        before=$(committed)
        run_engine "$engine" "$out/$program" "$forks" <"$fifo" >"$out/$program.$engine.out" 2>"$out/$program.$engine.err" &
        pid=$!
        exec 3>"$fifo"
        tries=0
        until grep -q '^ready' "$out/$program.$engine.out" 2>/dev/null; do
            tries=$((tries + 1))
            if [ "$tries" -gt 600 ] || ! kill -0 "$pid" 2>/dev/null; then
                printf '%s %s: not ready\n' "$program" "$engine" >&2
                cat "$out/$program.$engine.err" >&2
                break
            fi
            sleep 0.1
        done
        sleep 0.2
        after=$(committed)
        printf '%-14s %-7s %s committed_delta %s\n' "$program" "$engine" "$(python3 "$here/memory.py" "$pid")" \
            "$((after - before))"
        exec 3>&-
        wait "$pid" || printf '%s %s: exit status %s\n' "$program" "$engine" "$?" >&2
        rm -f "$fifo"
    done
done

# Memory of separate processes running the same large program, the host's python3, once each has
# started: what they share is only what the host shares between unrelated processes (with AOT, the
# translated code mapped from the cache).
printf '== python3 instances (%s processes; KiB)\n' "$instances"
for engine in $engines; do
    fifo=$out/instances.fifo
    rm -f "$fifo"
    mkfifo "$fifo"
    pids=
    instance=0
    while [ "$instance" -lt "$instances" ]; do
        run_engine "$engine" "$python" -S -c 'import sys; print("ready", flush=True); sys.stdin.read()' \
            <"$fifo" >"$out/instance.$instance.out" 2>/dev/null &
        pids="$pids $!"
        instance=$((instance + 1))
    done
    exec 3>"$fifo"
    instance=0
    tries=0
    while [ "$instance" -lt "$instances" ] && [ "$tries" -le 600 ]; do
        if grep -q '^ready' "$out/instance.$instance.out" 2>/dev/null; then
            instance=$((instance + 1))
        else
            tries=$((tries + 1))
            sleep 0.1
        fi
    done
    # shellcheck disable=SC2086
    printf '%-7s %s\n' "$engine" "$(python3 "$here/memory.py" $pids)"
    exec 3>&-
    # shellcheck disable=SC2086
    wait $pids || printf 'instances %s: exit status %s\n' "$engine" "$?" >&2
    rm -f "$fifo"
done
