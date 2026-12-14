#!/bin/sh
# Undefined behaviour checks of the Linux x86-64 worker: the worker built with
# UndefinedBehaviorSanitizer (runtime/tools/build_linux.sh, SANITIZE=undefined) runs every guest
# program of tests/linux/run.sh, and each host process the worker is writes what it found to
# OUT_DIR/reports/ubsan.PID: a signed overflow, a shift past the width, a misaligned or null
# access, a value out of its enum or bool, an index past a fixed array, a pointer that wraps.
#
#   sh tests/ubsan/run.sh [OUT_DIR]
#
# Fails when a process reports, or when the guest programs did not run to their end
# (tests/linux/run.sh says what they need: zig, VMIA_TEST_ROOTFS). Which of them pass is check L's
# to judge, with the ordinary worker. Part of check K (runtime/tools/check_build.sh), after the
# leak checks.
#
# Why this build can run guests when AddressSanitizer's cannot (tests/leak/run.sh): UBSan keeps no
# shadow memory and no heap of its own. Its checks are inline compares on the worker's own code,
# and its runtime (clang's ubsan_standalone) takes a little memory for its reports wherever the host
# gives it. What it is built without, and why:
# - -fsanitize=function: the worker calls the code its engine generates through function pointers,
#   and that code carries no type signature before it for the check to read;
# - the runtime's handlers of deadly signals (handle_segv and the rest, off below): a guest's
#   faults are the worker's own SIGSEGV and SIGBUS handlers' (host/linux/), not crashes.
# The no-vector zone (core/no_vector.h) may call nothing outside it while the guest's vector
# registers are live: build_linux.sh builds its sources with -fsanitize-trap=undefined, so what it
# finds there stops the worker (SIGILL at a ud2) and fails a guest test rather than writing a report.
# The guest's translated code is not instrumented: UBSan checks the worker's C, not what the
# engine generates (refactor/53-fuzzing.md, section 5).
#
# CC (default: clang) must have UBSan's runtime: clang needs its compiler-rt (Debian and Ubuntu:
# libclang-rt-18-dev). suppressions.txt lists the reports known and why each is.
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

# The instrument first: built as the worker is, a signed overflow in a fork's child must be
# reported to the log, and the process must go on after it.
probe=$out/probe
cat >"$probe.c" <<'EOF'
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>
int main(int argc, char **argv) {
    (void)argv;
    pid_t child = fork();
    if (child == 0) {
        volatile int big = 0x7fffffff;
        int sum = big + argc; // argc is 1: overflows
        _exit(sum == (int)0x80000000u ? 0 : 3);
    }
    int status = 0;
    if (child < 0 || waitpid(child, &status, 0) != child) return 2;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 2;
}
EOF
if ! "$cc" -O2 -g -fPIE -pie -fsanitize=undefined -fno-omit-frame-pointer "$probe.c" -o "$probe" >"$probe.log" 2>&1; then
    sed 's/^/    /' "$probe.log"
    printf 'undefined behaviour checks: %s cannot build with UndefinedBehaviorSanitizer (CC; clang needs its compiler-rt)\n' "$cc"
    exit 1
fi
rm -f "$out"/probe.ubsan.*
status=0
UBSAN_OPTIONS=log_path=$out/probe.ubsan "$probe" || status=$?
if [ "$status" -ne 0 ] || ! cat "$out"/probe.ubsan.* 2>/dev/null | grep -q 'runtime error: signed integer overflow'; then
    printf 'undefined behaviour checks: the probe'"'"'s overflow in a fork child went unreported (status %s)\n' "$status"
    exit 1
fi

# Every run starts without the reports of an earlier one.
reports=$out/reports
mkdir -p "$reports"
rm -f "$reports"/ubsan.*
guests=0
# symbolize=0: a caged worker may not start the symbolizer (execve); the place of each report is
# in the report's first line all the same (the compiler wrote it in), and the stack is addresses.
options="log_path=$reports/ubsan:print_stacktrace=1:symbolize=0:report_error_type=1:suppressions=$here/suppressions.txt"
options="$options:handle_segv=0:handle_sigbus=0:handle_sigill=0:handle_sigfpe=0:handle_abort=0:handle_sigtrap=0"
WORKER_CC=$cc SANITIZE=undefined UBSAN_OPTIONS="$options${UBSAN_OPTIONS:+:$UBSAN_OPTIONS}" \
    sh "$here/../linux/run.sh" "$out/linux" >"$out/linux.log" 2>&1 || guests=1

found=
for report in "$reports"/ubsan.*; do
    [ -e "$report" ] || continue
    if grep -q 'runtime error:' "$report"; then found="$found $report"; fi
done
if [ -n "$found" ]; then
    # Each kind of report at each place, most often first.
    # shellcheck disable=SC2086 # one path per word
    cat $found | sed -n 's/^.*\/runtime\/\([^ ]*\): runtime error: \(.*\)$/runtime\/\1: \2/p' | sort | uniq -c | sort -rn
    # shellcheck disable=SC2086
    printf 'undefined behaviour checks: %s processes reported; reports:%s\n' "$(printf '%s\n' $found | wc -l)" "$found"
fi
ran=$(grep -c ': ok$' "$out/linux.log" || :)
ended=1
if ! grep -q '^linux engine tests' "$out/linux.log" || [ "$ran" -eq 0 ]; then
    tail -n 20 "$out/linux.log" | sed 's/^/    /'
    printf 'undefined behaviour checks: the guest programs did not run to their end (%s)\n' "$out/linux.log"
    ended=0
elif [ "$guests" -ne 0 ]; then
    printf 'undefined behaviour checks: guest tests that fail with this build (check L judges them): %s\n' \
        "$(sed -n 's/^linux engine tests failed://p' "$out/linux.log" | tr ' ' '\n' | sort -u | tr '\n' ' ')"
fi
if [ -n "$found" ] || [ "$ended" -eq 0 ]; then exit 1; fi
printf 'undefined behaviour checks: %s guest checks ran, no process reported\n' "$ran"
