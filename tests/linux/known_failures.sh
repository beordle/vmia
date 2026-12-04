# Compares what a guest check program printed with its list of known failures. Sourced by
# tests/linux/run.sh and runtime/tools/wine_smoke.sh for the object scope checks (tests/linux/scope.c).
#
#   known_failures OUTPUT LIST LABEL
#
# OUTPUT holds the program's lines, "ok NAME" or "FAIL NAME: DETAIL", and a last line "DONE". LIST
# names one check per line ("#" starts a comment). Prints a line for each check that fails and is
# not listed, each listed check that passes now (take it off the list) or did not run, and returns
# 1 when a check failed that is not listed or the program did not finish.
known_failures() { # output list label
    _kf_dir=$(mktemp -d)
    sed -e 's/#.*//' -e 's/[[:space:]]//g' -e '/^$/d' "$2" | sort -u >"$_kf_dir/expected"
    tr -d '\r' <"$1" | sed -n 's/^FAIL \([^:]*\):.*/\1/p' | sort -u >"$_kf_dir/failed"
    tr -d '\r' <"$1" | sed -n 's/^ok \([^ ]*\)$/\1/p' | sort -u >"$_kf_dir/passed"
    _kf_status=0
    if ! tr -d '\r' <"$1" | grep -qx DONE; then
        printf '%s: the program did not finish; last output:\n' "$3"
        tail -n 20 "$1" | sed 's/^/    /'
        _kf_status=1
    fi
    for _kf_name in $(comm -23 "$_kf_dir/failed" "$_kf_dir/expected"); do
        printf '%s: %s fails and is not a known failure:\n' "$3" "$_kf_name"
        tr -d '\r' <"$1" | grep "^FAIL $_kf_name:" | sed 's/^/    /'
        _kf_status=1
    done
    for _kf_name in $(comm -12 "$_kf_dir/passed" "$_kf_dir/expected"); do
        printf '%s: %s passes now; remove it from %s\n' "$3" "$_kf_name" "$2"
    done
    for _kf_name in $(comm -23 "$_kf_dir/expected" "$_kf_dir/failed" | comm -23 - "$_kf_dir/passed"); do
        printf '%s: %s is a known failure but did not run\n' "$3" "$_kf_name"
    done
    rm -rf "$_kf_dir"
    return "$_kf_status"
}
