# Sourced by build scripts. Reads runtime/sources.txt.
#
#   runtime_sources RUNTIME_DIR SECTION...   files of the sections, one absolute path per line
#   runtime_cflags  RUNTIME_DIR SECTION...   "-I DIR" for every "include DIR" line of the sections,
#                                            and "-DNAME=0x...ULL" for every "identity NAME DIR..."
#                                            line (runtime_identity)
#   runtime_identity RUNTIME_DIR DIR...      the first 64 bits of a SHA-256 over every .c, .h and .S
#                                            file under the DIRs, relative to RUNTIME_DIR: names and
#                                            contents, in byte order of their paths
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
        $1 == "identity" { if (mode == "cflags") print; next }
        mode == "sources" { print root "/" $1 }
        END { for (s in missing) { print "sources.txt: no section [" s "]" > "/dev/stderr"; bad = 1 } exit bad }
    ' "$_root/sources.txt"
}
runtime_sources() { _runtime_manifest sources "$@"; }
runtime_identity() {
    (
        cd "$1" && shift &&
            find "$@" -type f \( -name '*.c' -o -name '*.h' -o -name '*.S' \) | LC_ALL=C sort |
            while IFS= read -r _file; do printf '%s\n' "$_file"; cat "$_file"; done
    ) | { sha256sum 2>/dev/null || shasum -a 256; } | cut -c1-16
}
runtime_cflags() {
    _cflags=$(_runtime_manifest cflags "$@") || return 1
    printf '%s\n' "$_cflags" | while read -r _word _name _dirs; do
        case $_word in
            identity)
                # shellcheck disable=SC2086 # a list of directories without spaces
                _id=$(runtime_identity "$1" $_dirs) && [ ${#_id} -eq 16 ] || {
                    echo "sources.txt: cannot hash $_dirs for $_name" >&2
                    exit 1
                }
                printf '%s\n' "-D$_name=0x${_id}ULL" ;;
            ?*) printf '%s %s\n' "$_word" "$_name" ;;
        esac
    done
}
