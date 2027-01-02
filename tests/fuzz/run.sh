#!/bin/sh
# Fuzzing of the parsers that read bytes from strangers (runtime/refactor/54-fuzzing.md): a shared
# snapshot (`vmia restore https://...`), a rootfs pack, an archive `vmia import` unpacks, the ELF
# files a guest runs, an HTTP/1.1 response and the URL in its Location. Each tests/fuzz/fuzz_*.c
# is a libFuzzer target, built with AddressSanitizer and UndefinedBehaviorSanitizer (every report
# fatal) against an instrumented library of core/ (as tests/core/run.sh builds it): the linker
# takes from it only what the harness calls.
#
#   sh tests/fuzz/run.sh [OUT_DIR [HARNESS ...]]
#
# 1. builds the harnesses (FUZZ_CC, default clang: it needs libFuzzer, -fsanitize=fuzzer; Ubuntu's
#    clang has it with libclang-rt-18-dev);
# 2. makes the seeds with the project's own tools (tests/fuzz/seeds.py: the archive vectors of
#    tests/core/archive_vectors.py, a pack of tools/pack_rootfs.py, ELF programs of the host's C
#    compiler, and snapshots that core's own writer takes of a process of the restore harness's
#    world, tests/fuzz/make_snapshots.c);
# 3. replays every seed and every regression input (tests/fuzz/regressions.py writes them: each
#    is a bug that was found, made again by a script);
# 4. fuzzes each harness FUZZ_SECONDS (default 30), from the seeds and what earlier runs found
#    (OUT_DIR/corpus/HARNESS, kept between runs with the same OUT_DIR).
#
# Fails on any finding: a crash, a sanitizer's report, a leak, a timeout (FUZZ_TIMEOUT seconds an
# input, default 10) or more than FUZZ_RSS_MB (default 2048) of memory. The input that did it is
# OUT_DIR/findings/HARNESS-*; `OUT_DIR/bin/HARNESS FILE` runs it again. HARNESS names (fuzz_archive,
# ...) pick some; FUZZ_SECONDS=0 only builds and replays. Exit status 77: no fuzzer here (it says
# why). A long campaign: refactor/54-fuzzing.md, "A long campaign".
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
runtime=$(CDPATH= cd -- "$here/../../runtime" && pwd)
cc=${FUZZ_CC:-clang}
seconds=${FUZZ_SECONDS:-30}
timeout=${FUZZ_TIMEOUT:-10}
rss=${FUZZ_RSS_MB:-2048}
if [ "$#" -gt 0 ]; then
    out=$1
    shift
    mkdir -p "$out"
else
    out=$(mktemp -d)
    trap 'rm -rf "$out"' EXIT
fi
out=$(CDPATH= cd -- "$out" && pwd)

harnesses=
if [ "$#" -eq 0 ]; then
    for harness in "$here"/fuzz_*.c; do harnesses="$harnesses $(basename "$harness" .c)"; done
else
    for name in "$@"; do
        case "$name" in
            fuzz_*) [ -f "$here/$name.c" ] || { printf 'fuzz: no harness %s\n' "$name" >&2; exit 2; } ;;
            *) printf 'fuzz: no harness %s\n' "$name" >&2; exit 2 ;;
        esac
        harnesses="$harnesses $name"
    done
fi

# The fuzzer's runtime first: without it there is nothing to run.
mkdir -p "$out/bin"
printf '#include <stddef.h>\n#include <stdint.h>\nint LLVMFuzzerTestOneInput(const uint8_t *d, size_t n) { (void)d; (void)n; return 0; }\n' \
    >"$out/bin/probe.c"
if ! "$cc" -fsanitize=fuzzer,address,undefined "$out/bin/probe.c" -o "$out/bin/probe" >"$out/bin/probe.log" 2>&1; then
    sed 's/^/    /' "$out/bin/probe.log" | tail -n 5
    printf 'fuzz: skipped: %s cannot build a libFuzzer target with AddressSanitizer (FUZZ_CC; Ubuntu: libclang-rt-18-dev)\n' "$cc"
    exit 77
fi
if ! command -v python3 >/dev/null 2>&1; then
    printf 'fuzz: skipped: no python3 to make the seeds and the regression inputs\n'
    exit 77
fi

. "$runtime/tools/sources.sh"
. "$runtime/tools/objects.sh"
objects_init "$runtime"

sanitize='-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer'
# shellcheck disable=SC2046 # "-I DIR" pairs; paths contain no spaces
set -- -std=c11 -D_GNU_SOURCE -O1 -g -Wall -Wextra -Werror -UNDEBUG $sanitize \
    -I "$runtime" -I "$runtime/core" -I "$here" $(runtime_cflags "$runtime" host-linux fetch)

# The library: what tests/core/run.sh builds, with the fuzzer's coverage. The seed generator links
# the same objects without the fuzzer's main (its coverage hooks are the sanitizers' runtime's).
sources="$({ find "$runtime/core" "$runtime/personality" "$runtime/abi" -type f -name '*.c'; runtime_sources "$runtime" host-linux cloudfs archive fetch fetch-linux ir-share-file | tr ' ' '\n'; } | grep . | LC_ALL=C sort -u | tr '\n' ' ')"
# shellcheck disable=SC2086 # one path per word; paths contain no spaces
if ! objects=$(objects_compile "$out/obj" "$cc" "$@" -fsanitize=fuzzer-no-link -- $sources); then
    # shellcheck disable=SC2086
    objects_failed "$out/obj" $sources | head -n 40
    printf 'fuzz: the library does not build\n'
    exit 1
fi
rm -f "$out/libfuzzcore.a"
# shellcheck disable=SC2086
ar rcs "$out/libfuzzcore.a" $objects

built=
for harness in $harnesses make_snapshots; do
    source=$here/$harness.c
    if [ "$harness" = make_snapshots ]; then link=$sanitize; else link="$sanitize -fsanitize=fuzzer"; fi
    # shellcheck disable=SC2086 # word lists
    if ! { object=$(objects_compile "$out/obj-$harness" "$cc" "$@" -fsanitize=fuzzer-no-link -- "$source") &&
           $cc $link "$object" "$out/libfuzzcore.a" -lpthread -lm -o "$out/bin/$harness"; } >"$out/bin/$harness.log" 2>&1; then
        objects_failed "$out/obj-$harness" "$source"
        sed 's/^/    /' "$out/bin/$harness.log" | tail -n 30
        printf 'fuzz: %s does not build\n' "$harness"
        exit 1
    fi
    built="$built $harness"
done

# Seeds and regression inputs, made again on every run.
rm -rf "$out/seeds" "$out/regressions"
if ! python3 "$here/seeds.py" "$out/seeds" --snapshots "$out/bin/make_snapshots" --cc "${CC:-cc}" >"$out/seeds.log" 2>&1; then
    sed 's/^/    /' "$out/seeds.log" | tail -n 30
    printf 'fuzz: the seeds cannot be made\n'
    exit 1
fi
python3 "$here/regressions.py" "$out/regressions" "$out/seeds"

failed=
rm -rf "$out/findings" "$out"/*.fuzz.log "$out"/*.fuzz.status
mkdir -p "$out/findings"
# Every seed and every regression input, once each.
for harness in $harnesses; do
    dirs=
    for dir in "$out/seeds/$harness" "$out/regressions/$harness"; do
        [ -d "$dir" ] && [ -n "$(ls "$dir")" ] && dirs="$dirs $dir"
    done
    [ -n "$dirs" ] || continue
    # shellcheck disable=SC2086
    if "$out/bin/$harness" -runs=0 -timeout="$timeout" -rss_limit_mb="$rss" \
            -artifact_prefix="$out/findings/$harness-" $dirs >"$out/$harness.replay.log" 2>&1; then
        printf '%s: replayed %s inputs\n' "$harness" "$(find $dirs -type f | wc -l)"
    else
        grep -E 'ERROR|SUMMARY|runtime error|broke its promise|Test unit written' "$out/$harness.replay.log" | head -n 20 | sed 's/^/    /'
        printf '%s: FAILED on a committed input (%s)\n' "$harness" "$out/$harness.replay.log"
        failed="$failed $harness"
    fi
done

# Then the fuzzing, as many harnesses at once as there are CPUs.
if [ "$seconds" -gt 0 ]; then
    jobs=${FUZZ_JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)}
    pids= running=0
    for harness in $harnesses; do
        case " $failed " in *" $harness "*) continue ;; esac
        mkdir -p "$out/corpus/$harness"
        dirs="$out/corpus/$harness"
        for dir in "$out/seeds/$harness" "$out/regressions/$harness"; do
            [ -d "$dir" ] && dirs="$dirs $dir"
        done
        if [ "$running" -ge "$jobs" ]; then
            wait "${pids%% *}" || :
            pids=${pids#* }
            running=$((running - 1))
        fi
        # shellcheck disable=SC2086
        { "$out/bin/$harness" -max_total_time="$seconds" -timeout="$timeout" -rss_limit_mb="$rss" \
              -max_len=1048576 -print_final_stats=1 -artifact_prefix="$out/findings/$harness-" $dirs \
              >"$out/$harness.fuzz.log" 2>&1; echo $? >"$out/$harness.fuzz.status"; } &
        pids="$pids$! "
        running=$((running + 1))
    done
    wait
    for harness in $harnesses; do
        [ -f "$out/$harness.fuzz.log" ] || continue
        status=$(cat "$out/$harness.fuzz.status" 2>/dev/null || echo '?')
        rm -f "$out/$harness.fuzz.status"
        # A finding fails the harness whatever its status said.
        if [ "$status" = 0 ] && [ -n "$(ls "$out/findings/$harness-"* 2>/dev/null)" ]; then status=found; fi
        runs=$(sed -n 's/^stat::number_of_executed_units: *//p' "$out/$harness.fuzz.log" | tail -n 1)
        cov=$(grep -o 'cov: [0-9]*' "$out/$harness.fuzz.log" | tail -n 1)
        if [ "$status" = 0 ]; then
            printf '%s: %s inputs in %ss, %s\n' "$harness" "${runs:-?}" "$seconds" "${cov:-cov: ?}"
        else
            grep -E 'ERROR|SUMMARY|runtime error|broke its promise|Test unit written|#[0-9]+ 0x' "$out/$harness.fuzz.log" |
                grep -v 'in fuzzer::\|in LLVMFuzzer\|libc\.so\|in main \|_start' | head -n 24 | sed 's/^/    /'
            printf '%s: FOUND something (status %s; %s; the input: %s)\n' "$harness" "$status" \
                "$out/$harness.fuzz.log" "$(ls "$out/findings/$harness-"* 2>/dev/null | head -n 1)"
            failed="$failed $harness"
        fi
    done
fi

if [ -n "$failed" ]; then
    printf 'fuzz: failed:%s\n' "$failed"
    exit 1
fi
printf 'fuzz: %s harnesses, no finding\n' "$(echo $harnesses | wc -w)"
