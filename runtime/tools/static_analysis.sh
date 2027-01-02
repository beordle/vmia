#!/bin/sh
# Static analysis of the C code of the Linux x86-64 worker and of the core unit tests (check J of
# tools/check_build.sh; refactor/55-static-analysis.md says what is analysed, which checkers, what
# is suppressed and what is not covered).
#
#   sh runtime/tools/static_analysis.sh OUT_DIR
#
# Writes OUT_DIR/compile_commands.json (the units, from sources.txt through tools/sources.sh), runs
# the Clang Static Analyzer (clang --analyze, with the checkers below) and clang-tidy (the checks
# of the repository's .clang-tidy) over every unit, and writes each finding once, "PATH:LINE:COL:
# MESSAGE [CHECKER]", to OUT_DIR/findings.txt. Exits 0 when tools/static_analysis_known.txt lists
# every finding and each of its lines still matches one, 1 otherwise (printing the new findings, or
# the lines to remove), 77 when a tool is missing (and says which), 2 when a unit does not compile
# for the analysis.
#
# runtime/third_party/ is not analysed: it is vendored unchanged, and a finding in one of its
# headers is not reported.
#
# Every unit goes through the shared cache of objects (tools/objects.sh), this script being the
# "compiler" (--unit): the key holds the tools' versions, .clang-tidy, this script and the unit as
# the preprocessor makes it, so a second run analyses only what changed.
#
# Environment: CLANG (default: clang-18, else clang), CLANG_TIDY (default: clang-tidy-18, else
# clang-tidy), BUILD_JOBS as for the builds.
set -eu

# The analyzer's checkers beyond its defaults (core, unix, deadcode, security.insecureAPI's default
# few, nullability). Why each, and why the ones left out or turned off: refactor/55-static-analysis.md,
# section 2.
analyzer_checkers='
unix.Malloc
unix.MallocSizeof
security.insecureAPI
alpha.security.ArrayBoundV2
alpha.unix.cstring.NotNullTerminated
'
analyzer_disabled='
security.insecureAPI.DeprecatedOrUnsafeBufferHandling
security.insecureAPI.strcpy
'

# --unit MODE STAMP ARG...: one unit, as tools/objects.sh runs a compiler: ARG holds "-c SOURCE"
# and either -E (the key: the preprocessed source, from the compiler) or "-o OBJECT" (the run: what
# the tool says goes to stderr, and OBJECT is an empty file). STAMP is only part of the key.
if [ "${1:-}" = --unit ]; then
    mode=$2
    shift 3
    source= object= preprocess=0
    for arg in "$@"; do
        shift
        case $arg in
            -E) preprocess=1 ;;
            -c) source=next ;;
            -o) object=next ;;
            *)
                if [ "$source" = next ]; then source=$arg
                elif [ "$object" = next ]; then object=$arg
                else set -- "$@" "$arg"
                fi
                ;;
        esac
    done
    if [ "$preprocess" = 1 ]; then
        exec "$CLANG" "$@" -E "$source"
    fi
    case $mode in
        analyze)
            checkers=
            for checker in $analyzer_checkers; do checkers="$checkers -Xanalyzer -analyzer-checker=$checker"; done
            for checker in $analyzer_disabled; do checkers="$checkers -Xanalyzer -analyzer-disable-checker=$checker"; done
            # shellcheck disable=SC2086 # options, one per word
            "$CLANG" --analyze --analyzer-output text $checkers "$@" "$source" -o /dev/null
            ;;
        tidy)
            # The findings are warnings; a unit that does not compile fails. The analyzer's checkers
            # (clang-analyzer-*, which .clang-tidy keeps for a by-hand run) are the analyze pass's,
            # with its alpha checkers: they would run twice.
            "$CLANG_TIDY" --quiet --checks=-clang-analyzer-* "$source" -- "$@"
            ;;
        *) exit 2 ;;
    esac
    : >"$object"
    exit 0
fi

if [ "$#" -ne 1 ]; then
    printf '%s\n' 'usage: sh runtime/tools/static_analysis.sh OUT_DIR' >&2
    exit 2
fi
runtime=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
top=$(CDPATH= cd -- "$runtime/.." && pwd)
mkdir -p "$1"
out=$(CDPATH= cd -- "$1" && pwd)
self=$runtime/tools/static_analysis.sh

pick() { # variable default... : the first default on PATH, unless the variable is set
    eval "_value=\${$1:-}"
    if [ -n "$_value" ]; then printf '%s\n' "$_value"; return; fi
    shift
    for _candidate in "$@"; do
        if command -v "$_candidate" >/dev/null 2>&1; then printf '%s\n' "$_candidate"; return; fi
    done
    printf '%s\n' "$1"
}
CLANG=$(pick CLANG clang-18 clang)
CLANG_TIDY=$(pick CLANG_TIDY clang-tidy-18 clang-tidy)
export CLANG CLANG_TIDY
missing=
command -v "$CLANG" >/dev/null 2>&1 || missing="$missing $CLANG (set CLANG)"
command -v "$CLANG_TIDY" >/dev/null 2>&1 || missing="$missing $CLANG_TIDY (set CLANG_TIDY)"
if [ -n "$missing" ]; then
    printf 'static analysis: skipped, not found:%s\n' "$missing"
    exit 77
fi
if ! printf 'int main(void) { return 0; }\n' | "$CLANG" --analyze -x c - -o /dev/null >/dev/null 2>&1; then
    printf 'static analysis: skipped, %s has no static analyzer\n' "$CLANG"
    exit 77
fi

. "$runtime/tools/sources.sh"
. "$runtime/tools/objects.sh"
objects_init "$runtime"

# The units, each once, with the options of the build that compiles it: the worker's
# (tools/build_linux.sh, but for glibc's headers instead of musl's), then those only the core unit
# tests build (tests/core/run.sh), then the tests themselves (tests/core, tests/cli).
not_vendored() { grep -v "^$runtime/third_party/" || :; }
worker=$(runtime_target_sources "$runtime" linux-x86_64-worker | not_vendored | grep '\.c$')
# shellcheck disable=SC2046 # "-I DIR" pairs; paths contain no spaces
set -- -std=c11 -D_GNU_SOURCE -O2 -I "$runtime" $(runtime_target_cflags "$runtime" linux-x86_64-worker)
worker_flags=$*
core=$({ find "$runtime/core" "$runtime/personality" "$runtime/abi" -type f -name '*.c'
         runtime_sources "$runtime" host-linux cloudfs archive fetch fetch-linux host-gles-core; } |
       not_vendored | LC_ALL=C sort -u | grep -vxF "$worker" || :)
core_tests=$(find "$top/tests/core" -name 'test_*.c' | LC_ALL=C sort)
# shellcheck disable=SC2046
set -- -std=c11 -D_GNU_SOURCE -O1 -UNDEBUG -I "$runtime" -I "$runtime/core" -I "$top/tests/core" \
    $(runtime_cflags "$runtime" host-linux fetch)
core_flags=$*
cli_tests=$(find "$top/tests/cli" -name 'test_*.c' | LC_ALL=C sort)
cli_flags="-std=c11 -D_GNU_SOURCE -O1 -UNDEBUG -I $runtime -I $top/tests/core"

# The compilation database: what an editor or a by-hand clang-tidy reads too.
{
    printf '[\n'
    separator=
    for group in worker core core_tests cli_tests; do
        case $group in
            worker) files=$worker flags=$worker_flags ;;
            core) files=$core flags=$core_flags ;;
            core_tests) files=$core_tests flags=$core_flags ;;
            cli_tests) files=$cli_tests flags=$cli_flags ;;
        esac
        for file in $files; do
            printf '%s  {"directory": "%s", "file": "%s", "arguments": [' "$separator" "$top" "$file"
            printf '"%s"' "$CLANG"
            for flag in $flags; do printf ', "%s"' "$flag"; done
            printf ', "-c", "%s"]}' "$file"
            separator=',
'
        done
    done
    printf '\n]\n'
} >"$out/compile_commands.json"

# What the key holds beyond the unit and its options: each pass's tool and its configuration (the
# checkers above; .clang-tidy and the options of its run).
stamp_analyze=$({ "$CLANG" --version; printf '%s\n' $analyzer_checkers -- $analyzer_disabled; } | sha256sum | cut -c1-16)
stamp_tidy=$({ "$CLANG_TIDY" --version; cat "$top/.clang-tidy"; grep -F '"$CLANG_TIDY" --quiet' "$self"; } |
    sha256sum | cut -c1-16)

# analyze GROUP: every unit of the group through the cache, into $out/MODE/; the units that do not
# compile are named.
status=0
run_units() { # mode files flags
    # shellcheck disable=SC2086 # options and paths, one per word
    eval "stamp=\$stamp_$1"
    if ! objects_compile "$out/$1" sh "$self" --unit "$1" "$stamp" $3 -- $2 >/dev/null; then
        # shellcheck disable=SC2086
        objects_failed "$out/$1" $2
        status=2
    fi
}
for mode in tidy analyze; do
    rm -rf "${out:?}/$mode"
    run_units "$mode" "$worker" "$worker_flags"
    run_units "$mode" "$core $core_tests" "$core_flags"
    run_units "$mode" "$cli_tests" "$cli_flags"
done
if [ "$status" != 0 ]; then
    printf 'static analysis: units above do not compile for the analysis\n'
    exit "$status"
fi

# The findings, each once, with paths relative to the repository; none in runtime/third_party/.
cat "$out"/analyze/*.log "$out"/tidy/*.log |
    sed -n 's|^\(/[^:]*\):\([0-9]*\):\([0-9]*\): warning: \(.*\)$|\1:\2:\3: \4|p' |
    sed -e ':up' -e 's|/[^/.][^/]*/\.\./|/|' -e 't up' -e "s|^$top/||" |
    grep -v -e '^runtime/third_party/' -e '^/' | LC_ALL=C sort -u >"$out/findings.txt" || :
count=$(wc -l <"$out/findings.txt" | tr -d ' ')

# tools/static_analysis_known.txt: the findings not fixed yet, "PATH: MESSAGE [CHECKER]" a line,
# without the line and column so that edits elsewhere in the file leave it alone. A finding it does
# not list fails, and so does a line no finding matches any more: the list only shrinks.
known=$runtime/tools/static_analysis_known.txt
sed 's|^\([^:]*\):[0-9]*:[0-9]*: |\1: |' "$out/findings.txt" | LC_ALL=C sort >"$out/found.keys"
grep -v -e '^#' -e '^[[:space:]]*$' "$known" | LC_ALL=C sort >"$out/known.keys" || :
LC_ALL=C comm -23 "$out/found.keys" "$out/known.keys" >"$out/new.keys"
LC_ALL=C comm -13 "$out/found.keys" "$out/known.keys" >"$out/stale.keys"
printf 'static analysis: %s units, %s findings, %s of them listed in tools/static_analysis_known.txt\n' \
    "$(printf '%s\n' $worker $core $core_tests $cli_tests | grep -c .)" "$count" \
    "$(($count - $(wc -l <"$out/new.keys")))"
status=0
if [ -s "$out/new.keys" ]; then
    printf 'static analysis: new findings (fix them; a false positive gets an assertion or a NOLINT, not a line in the list):\n'
    # Each new key with its places.
    while IFS= read -r key; do
        path=${key%%: *} rest=${key#*: }
        grep -F -- "$rest" "$out/findings.txt" | grep -F -- "$path:" || :
    done <"$out/new.keys" | LC_ALL=C sort -u
    status=1
fi
if [ -s "$out/stale.keys" ]; then
    printf 'static analysis: tools/static_analysis_known.txt lists findings that are gone; remove these lines:\n'
    cat "$out/stale.keys"
    status=1
fi
exit "$status"
