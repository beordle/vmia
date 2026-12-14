# Reruns of a test case that failed, and the registry of known intermittent failures
# (runtime/refactor/49-flaky.md). Sourced by a harness that runs cases one by one:
#
#   . "$repository/tests/flaky/flaky.sh"
#   flaky_init ROOT SUITE DIR 'COMMAND {case}'
#                     # once: the repository, the suite's id, where records and attempt logs go,
#                     # and the command that reproduces one case alone ({case}: its id; a harness
#                     # may set flaky_reproduce again before a case that needs another)
#   if attempt NAME; then ...ok...
#   elif flaky_retry NAME 'LOG...' attempt NAME; then ...ok: a registered flake...
#   else ...failed...
#   fi
#   flaky_done                              # once, at the end: the suite ran (for the history)
#
# flaky_retry is called after a case's first attempt failed, with the files one attempt writes
# (words; paths without spaces) and the command that runs one attempt (its status: 0 passed). It
# keeps the failed attempt's files as DIR/NAME.attemptN.log, runs the case alone again up to
# flaky_reruns times, stopping at the first pass, and decides:
#
#   failed every attempt            a failure: returns 1 ("NAME: FAILED (failed all N attempts)")
#   failed, then passed             a flake. Returns 0 only when an entry of the registry
#                                   (tests/flaky/known.txt) names the suite and case, this cell,
#                                   and a signature every failed attempt's output matches; an
#                                   unregistered flake returns 1, labelled as a flake.
#
# Every case that failed an attempt is a line of DIR/flaky-records.tsv, which
# tests/flaky/flaky.py report gathers into the summary. FLAKY_REGISTRY names another registry (the
# self-test's), FLAKY_CELL the cell (default: the host's system and machine, linux-x86_64).
# Every variable here starts with flaky_: a harness's own are left alone.

flaky_reruns=2

flaky_init() { # root suite dir reproduce
    flaky_root=$1 flaky_suite=$2 flaky_dir=$3 flaky_reproduce=$4
    flaky_registry=${FLAKY_REGISTRY:-$flaky_root/tests/flaky/known.txt}
    flaky_cell=${FLAKY_CELL:-$(uname -s | tr '[:upper:]' '[:lower:]')-$(uname -m)}
    mkdir -p "$flaky_dir"
    rm -f "$flaky_dir/flaky-records.tsv" # an earlier run's, in a directory used again
}

# The registry's entries, one line each: LINE<tab>SUITE:CASE pattern<tab>cells<tab>signature.
flaky_entries() {
    [ -f "$flaky_registry" ] || return 0
    awk '
        function flush() { if (pattern != "") print line "\t" pattern "\t" cells "\t" signature; pattern = "" }
        function value(text) { sub(/^[ \t]+[a-z]+[ \t]+/, "", text); sub(/[ \t]+$/, "", text); return text }
        /^flaky[ \t]/ { flush(); line = NR; pattern = $2; cells = ""; signature = ""; next }
        /^[ \t]+cells[ \t]/ { cells = value($0); next }
        /^[ \t]+signature[ \t]/ { signature = value($0); next }
        END { flush() }
    ' "$flaky_registry"
}

# Prints the registry's line of the entry that excuses CASE on this cell, given its failed
# attempts' logs (words); with only a case, of any entry that names it here (signature ignored).
flaky_lookup() { # case [logs]
    flaky_id=$flaky_suite:$1 flaky_logs=${2-}
    flaky_entries | while IFS='	' read -r flaky_line flaky_pattern flaky_cells flaky_signature; do
        # shellcheck disable=SC2254 # the registry's patterns are globs
        case $flaky_id in $flaky_pattern) ;; *) continue ;; esac
        flaky_here_too=
        # Globs of cells, words: no expansion against the file system.
        flaky_noglob=; case $- in *f*) flaky_noglob=1 ;; esac
        set -f
        for flaky_one in $flaky_cells; do
            # shellcheck disable=SC2254
            case $flaky_cell in $flaky_one) flaky_here_too=1 ;; esac
        done
        [ -n "$flaky_noglob" ] || set +f
        [ -n "$flaky_here_too" ] || continue
        if [ "$#" -ge 2 ]; then
            [ -n "$flaky_signature" ] || continue
            flaky_all=1
            for flaky_log in $flaky_logs; do
                grep -Eq -- "$flaky_signature" "$flaky_log" || flaky_all=
            done
            [ -n "$flaky_all" ] || continue
        fi
        printf '%s\n' "$flaky_line"
        break
    done
}

# Keeps an attempt's files as one log: DIR/CASE.attemptN.log, each file under a header.
flaky_keep() { # case number files
    flaky_kept=$flaky_dir/$1.attempt$2.log
    : >"$flaky_kept"
    for flaky_file in $3; do
        printf -- '--- %s\n' "$flaky_file" >>"$flaky_kept"
        cat "$flaky_file" >>"$flaky_kept" 2>/dev/null || printf '(none)\n' >>"$flaky_kept"
    done
}

flaky_record() { # verdict case attempts entry logs
    flaky_command=$(printf '%s\n' "$flaky_reproduce" | sed "s|{case}|$2|g")
    printf 'case\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$flaky_suite" "$2" "$flaky_cell" "$1" "$3" "$4" "$5" \
        "$flaky_command" >>"$flaky_dir/flaky-records.tsv"
}

flaky_retry() { # case 'files...' command...
    flaky_case=$1 flaky_files=$2
    shift 2
    flaky_keep "$flaky_case" 1 "$flaky_files"
    flaky_failed=$flaky_kept flaky_attempts=fail flaky_passed= flaky_number=1
    while [ "$flaky_number" -le "$flaky_reruns" ]; do
        flaky_number=$((flaky_number + 1))
        if "$@"; then
            flaky_attempts=$flaky_attempts,pass flaky_passed=$flaky_number
            printf '  %s: rerun %d of %d alone: passed\n' "$flaky_case" "$((flaky_number - 1))" "$flaky_reruns"
            break
        fi
        flaky_attempts=$flaky_attempts,fail
        flaky_keep "$flaky_case" "$flaky_number" "$flaky_files"
        flaky_failed="$flaky_failed $flaky_kept"
        printf '  %s: rerun %d of %d alone: failed\n' "$flaky_case" "$((flaky_number - 1))" "$flaky_reruns"
    done
    flaky_total=$(printf '%s\n' "$flaky_attempts" | tr ',' '\n' | wc -l | tr -d ' ')
    if [ -z "$flaky_passed" ]; then
        flaky_entry=$(flaky_lookup "$flaky_case")
        flaky_record fail "$flaky_case" "$flaky_attempts" "${flaky_entry:+$flaky_registry:$flaky_entry}" "$flaky_failed"
        if [ -n "$flaky_entry" ]; then
            printf '%s: FAILED (failed all %d attempts: a failure, though %s:%s registers it as flaky)\n' \
                "$flaky_case" "$flaky_total" "${flaky_registry#"$flaky_root"/}" "$flaky_entry"
        else
            printf '%s: FAILED (failed all %d attempts)\n' "$flaky_case" "$flaky_total"
        fi
        return 1
    fi
    flaky_entry=$(flaky_lookup "$flaky_case" "$flaky_failed")
    if [ -n "$flaky_entry" ]; then
        flaky_record flaky-registered "$flaky_case" "$flaky_attempts" "$flaky_registry:$flaky_entry" "$flaky_failed"
        printf '%s: ok (flaky, registered at %s:%s: failed, then passed on attempt %d; failed output: %s)\n' \
            "$flaky_case" "${flaky_registry#"$flaky_root"/}" "$flaky_entry" "$flaky_passed" "$flaky_failed"
        return 0
    fi
    flaky_record flaky "$flaky_case" "$flaky_attempts" '' "$flaky_failed"
    printf '%s: FAILED (flaky: failed, then passed on attempt %d alone; not registered in %s with a matching signature; failed output: %s)\n' \
        "$flaky_case" "$flaky_passed" "${flaky_registry#"$flaky_root"/}" "$flaky_failed"
    return 1
}

flaky_done() {
    printf 'ran\t%s\t%s\n' "$flaky_suite" "$flaky_cell" >>"$flaky_dir/flaky-records.tsv"
}
