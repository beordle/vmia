#!/bin/sh
# Leak checks of the Linux x86-64 worker: the worker built with LeakSanitizer
# (runtime/tools/build_linux.sh, SANITIZE=leak) runs every guest program of tests/linux/run.sh, and
# each host process the worker is checks its heap as it ends (runtime/host/linux/leak_check.h). A
# heap block that nothing points to any more is a leak; what the process keeps until its end
# (its tables, its file systems) is reachable and no leak.
#
#   sh tests/leak/run.sh [OUT_DIR]
#
# Fails when a process reports a leak, or when the guest programs did not run to their end
# (tests/linux/run.sh says what they need: zig, ELFRUN_TEST_ROOTFS). Which of them pass is check L's
# to judge, with the ordinary worker: this one is another build, and LeakSanitizer's heap takes the
# addresses at MM_ARENA_END where the instance's shared translations go (host/linux/shadow_x86_64.c,
# linux_shadow_share_reserve), so the tests of shared and kept translations fail here and their
# failures are listed, not counted. The reports are in OUT_DIR/reports/lsan.PID, one for each
# process that leaked; suppressions.txt lists the leaks known and why each is.
#
# CC (default: clang) must be a compiler whose LeakSanitizer survives a fork of a process with
# several threads, as the worker's processes do: LLVM 18's compiler-rt does (Debian and Ubuntu:
# libclang-rt-18-dev). GCC 13's does not: a thread that held its thread registry's lock as another
# forked leaves the child's check waiting for good. AddressSanitizer, which would also find double
# frees and uses after free, cannot build a worker: its shadow memory lies in the guest's arena
# (core/mm/mm.h); the core unit tests run under it (tests/core/run.sh, CFLAGS).
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
if [ "$#" -gt 0 ]; then
    out=$1
    mkdir -p "$out"
else
    out=$(mktemp -d)
    trap 'rm -rf "$out"' EXIT
fi
out=$(CDPATH= cd -- "$out" && pwd)
cc=${CC:-clang}

# The instrument first: the worker's check (host/linux/leak_check.h), in the child of a fork by a
# second thread, must find a leak and must not take what the calling thread's stack holds for one.
probe=$out/fork_probe
runtime=$(CDPATH= cd -- "$here/../../runtime" && pwd)
. "$runtime/tools/sources.sh"
# shellcheck disable=SC2046 # one path per word; paths contain no spaces
if ! "$cc" -std=c11 -D_GNU_SOURCE -g -Wall -Wextra -Werror -fsanitize=leak -I "$runtime" \
    "$here/fork_probe.c" $(runtime_target_sources "$runtime" leak-check-probe) -o "$probe" -lpthread >"$probe.log" 2>&1; then
    sed 's/^/    /' "$probe.log"
    printf 'leak checks: %s cannot build with LeakSanitizer (CC; clang needs its compiler-rt)\n' "$cc"
    exit 1
fi
status=0
LSAN_OPTIONS=log_path=$out/fork_probe.lsan "$probe" || status=$?
case $status in
    0) rm -f "$out"/fork_probe.lsan.* ;;
    1) printf 'leak checks: the check misses a leak in a fork child (%s)\n' "$out/fork_probe.lsan.*"; exit 1 ;;
    2) printf 'leak checks: the check reports what the stack of a fork child holds (%s)\n' "$out/fork_probe.lsan.*"; exit 1 ;;
    *) printf 'leak checks: the fork probe failed (status %s)\n' "$status"; exit 1 ;;
esac

# Every run starts without the reports of an earlier one.
reports=$out/reports
mkdir -p "$reports"
rm -f "$reports"/lsan.*
guests=0
options="log_path=$reports/lsan:suppressions=$here/suppressions.txt:print_suppressions=0"
CC=$cc SANITIZE=leak LSAN_OPTIONS="$options${LSAN_OPTIONS:+:$LSAN_OPTIONS}" \
    sh "$here/../linux/run.sh" "$out/linux" >"$out/linux.log" 2>&1 || guests=1
# A report without a leak only says that a thread its process inherited from a fork could not be
# stopped (the thread is not in the child): not a leak. That the calling thread is among them is
# what host_leak_check makes up for (the probe above).

leaked=
for report in "$reports"/lsan.*; do
    if grep -q 'leak of' "$report"; then leaked="$leaked $report"; fi
done
if [ -n "$leaked" ]; then
    # What leaked, by the frame that allocated it (the first one in the runtime), most often first.
    # shellcheck disable=SC2086 # one path per word
    cat $leaked | awk '/leak of/ { want = 1; next } want && /\/runtime\// {
            sub(/^ *#[0-9]+ 0x[0-9a-f]+ in /, ""); sub(/ [^ ]*\/runtime\//, " runtime/"); print; want = 0 }' |
        sort | uniq -c | sort -rn
    # shellcheck disable=SC2086
    printf 'leak checks: %s processes leaked; reports:%s\n' "$(printf '%s\n' $leaked | wc -l)" "$leaked"
fi
ran=$(grep -c ': ok$' "$out/linux.log" || :)
ended=1
if ! grep -q '^linux engine tests' "$out/linux.log" || [ "$ran" -eq 0 ]; then
    tail -n 20 "$out/linux.log" | sed 's/^/    /'
    printf 'leak checks: the guest programs did not run to their end (%s)\n' "$out/linux.log"
    ended=0
elif [ "$guests" -ne 0 ]; then
    printf 'leak checks: guest tests that fail with this build (check L judges them): %s\n' \
        "$(sed -n 's/^linux engine tests failed://p' "$out/linux.log" | tr ' ' '\n' | sort -u | tr '\n' ' ')"
fi
if [ -n "$leaked" ] || [ "$ended" -eq 0 ]; then exit 1; fi
printf 'leak checks: %s guest checks ran, no process leaked\n' "$ran"
