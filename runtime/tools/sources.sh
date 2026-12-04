# Sourced by build scripts. Reads runtime/sources.txt.
#
#   runtime_sources        RUNTIME_DIR SECTION...  files of the sections, one absolute path per line,
#                                                  each once
#   runtime_cflags         RUNTIME_DIR SECTION...  "-I DIR" for every "include DIR" line of the sections
#   runtime_target_sources RUNTIME_DIR TARGET...   runtime_sources of the targets' sections
#   runtime_target_cflags  RUNTIME_DIR TARGET...   runtime_cflags of the targets' sections
#   runtime_target_sections RUNTIME_DIR TARGET...  the targets' sections, one per line
#
# All fail when a section or a target does not exist, so a typo cannot silently drop files.
_runtime_manifest() {
    _mode=$1
    _root=$2
    shift 2
    awk -v mode="$_mode" -v root="$_root" -v want=" $* " '
        BEGIN { n = split(want, w, " "); for (i = 1; i <= n; i++) missing[w[i]] = 1 }
        /^[ \t]*(#|$)/ { next }
        $1 == "target" { next }
        /^\[/ { section = substr($1, 2, length($1) - 2); delete missing[section]; next }
        !index(want, " " section " ") { next }
        $1 == "include" { if (mode == "cflags" && !seen[$2]++) print "-I " root "/" $2; next }
        mode == "sources" && !seen[$1]++ { print root "/" $1 }
        END { for (s in missing) { print "sources.txt: no section [" s "]" > "/dev/stderr"; bad = 1 } exit bad }
    ' "$_root/sources.txt"
}
runtime_sources() { _runtime_manifest sources "$@"; }
runtime_cflags() { _runtime_manifest cflags "$@"; }

runtime_target_sections() {
    _root=$1
    shift
    awk -v want=" $* " '
        BEGIN { n = split(want, w, " "); for (i = 1; i <= n; i++) missing[w[i]] = 1 }
        $1 == "target" {
            name = $2; sub(/:$/, "", name)
            if (!index(want, " " name " ")) next
            delete missing[name]
            for (i = 3; i <= NF; i++) if (!seen[$i]++) print $i
        }
        END { for (t in missing) { print "sources.txt: no target " t > "/dev/stderr"; bad = 1 } exit bad }
    ' "$_root/sources.txt"
}
# The sections go through a variable, so that a missing target fails before any section is read.
runtime_target_sources() {
    _sections=$(runtime_target_sections "$@") || return 1
    # shellcheck disable=SC2046,SC2086 # section names are words
    runtime_sources "$1" $_sections
}
runtime_target_cflags() {
    _sections=$(runtime_target_sections "$@") || return 1
    # shellcheck disable=SC2086
    runtime_cflags "$1" $_sections
}
