# Sourced by build scripts. Reads runtime/sources.txt.
#
#   runtime_sources RUNTIME_DIR SECTION...   files of the sections, one absolute path per line
#   runtime_cflags  RUNTIME_DIR SECTION...   "-I DIR" for every "include DIR" line of the sections
#
# Both fail when a section does not exist, so a typo cannot silently drop files.
_runtime_manifest() {
    _mode=$1
    _root=$2
    shift 2
    awk -v mode="$_mode" -v root="$_root" -v want=" $* " '
        BEGIN { n = split(want, w, " "); for (i = 1; i <= n; i++) missing[w[i]] = 1 }
        /^[ \t]*(#|$)/ { next }
        /^\[/ { section = substr($1, 2, length($1) - 2); delete missing[section]; next }
        !index(want, " " section " ") { next }
        $1 == "include" { if (mode == "cflags") print "-I " root "/" $2; next }
        mode == "sources" { print root "/" $1 }
        END { for (s in missing) { print "sources.txt: no section [" s "]" > "/dev/stderr"; bad = 1 } exit bad }
    ' "$_root/sources.txt"
}
runtime_sources() { _runtime_manifest sources "$@"; }
runtime_cflags() { _runtime_manifest cflags "$@"; }
