# Sourced by build and test scripts: compiles C and assembly sources into objects, many at once,
# through a cache of objects that every run, build directory and check shares.
#
#   objects_init RUNTIME_DIR
#       once, before the functions below, in the script's own shell
#   objects_compile DIR CC ARG... -- SOURCE...
#       compiles each SOURCE with "CC ARG... -c SOURCE" into DIR/NAME.o, NAME being SOURCE's path
#       below the repository with "/" made "_", BUILD_JOBS at once (default: the CPU count). What
#       the compiler printed goes to DIR/NAME.log. Prints the objects, one per line, in the order
#       of the sources, and fails, once every source was tried, when one did not compile.
#   objects_failed DIR SOURCE...
#       prints what the compiler said about each SOURCE that did not compile, indented
#   objects_name DIR SOURCE
#       prints the name of SOURCE's object in DIR
#   objects_cc OBJECT CC ARG...
#       one compilation, "CC ARG... -o OBJECT" (ARG holds -c SOURCE), through the cache
#
# The cache is VMIA_OBJECT_CACHE (default: ${XDG_CACHE_HOME:-$HOME/.cache}/vmia/objects; "off"
# turns it off): one object for each key, the SHA-256 of the compiler's identity (its path, its
# size and time, its --version), every argument, and the source as the preprocessor makes it
# ("CC ARG... -E"), which holds every header it read, with its contents, and every macro. ccache
# does the same in its preprocessor mode, and takes the place of this cache where it is
# installed. Only what compiled is stored, with what the compiler printed, which a hit prints
# again. Objects no run used in 30 days are removed. Without sha256sum or shasum, and for zig,
# which keeps a cache of its own, the compiler simply runs.
#
# zig's cache (ZIG_GLOBAL_CACHE_DIR; zig cc uses no other) holds its objects and links:
# objects_init exports zig's own default for it when it is unset, so that every zig every script
# runs uses that one, whatever environment it is given.

objects_init() { # runtime
    _objects_root=$(CDPATH= cd -- "$1/.." && pwd)
    : "${ZIG_GLOBAL_CACHE_DIR:=${XDG_CACHE_HOME:-$HOME/.cache}/zig}"
    export ZIG_GLOBAL_CACHE_DIR
    _objects_jobs=${BUILD_JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)}
    _objects_cache=${VMIA_OBJECT_CACHE:-${XDG_CACHE_HOME:-$HOME/.cache}/vmia/objects}
    _objects_ccache= _objects_hash= _objects_compiler=
    if [ "$_objects_cache" = off ]; then
        _objects_cache=
    elif command -v ccache >/dev/null 2>&1 && ccache --version >/dev/null 2>&1; then
        _objects_ccache=ccache _objects_cache=
    elif printf '' | sha256sum >/dev/null 2>&1; then
        _objects_hash=sha256sum
    elif printf '' | shasum -a 256 >/dev/null 2>&1; then
        _objects_hash='shasum -a 256'
    else
        _objects_cache=
    fi
    [ -n "$_objects_cache" ] || return 0
    mkdir -p "$_objects_cache"
    # At most once a day, what no run used in 30 days goes.
    if [ ! -f "$_objects_cache/pruned" ] || [ -n "$(find "$_objects_cache/pruned" -mtime +0 2>/dev/null)" ]; then
        touch "$_objects_cache/pruned"
        find "$_objects_cache" -type f ! -name pruned -mtime +30 -exec rm -f {} + 2>/dev/null || :
    fi
}

_objects_sha() { # SHA-256 of standard input
    # shellcheck disable=SC2086 # a command and its option
    $_objects_hash | cut -c1-64
}

# The identity of compiler $1 in _objects_id; computed again only for another compiler.
_objects_identity() {
    [ "$_objects_compiler" != "$1" ] || return 0
    _objects_compiler=$1
    _oi_path=$(command -v "$1" || printf '%s' "$1")
    # shellcheck disable=SC2012 # the size and time of one file, as ls prints them
    _objects_id=$({ printf '%s\n' "$_oi_path"; ls -lL "$_oi_path" 2>/dev/null | awk '{ print $5, $6, $7, $8 }'
        "$1" --version 2>&1; } | _objects_sha)
}

objects_cc() { # object cc arg...
    _oc_object=$1
    shift
    if [ -n "$_objects_ccache" ]; then
        "$_objects_ccache" "$@" -o "$_oc_object"
        return
    fi
    case ${1##*/} in zig*) _oc_cache= ;; *) _oc_cache=$_objects_cache ;; esac
    # Without a preprocessed source there is no key: the compiler runs and says what is wrong.
    if [ -z "$_oc_cache" ] || ! "$@" -E >"$_oc_object.i" 2>/dev/null; then
        rm -f "$_oc_object.i"
        "$@" -o "$_oc_object"
        return
    fi
    _objects_identity "$1"
    _oc_key=$({ printf 'vmia objects 1\n%s\n' "$_objects_id"; printf '%s\n' "$@"; cat "$_oc_object.i"; } | _objects_sha)
    rm -f "$_oc_object.i"
    _oc_entry=$_oc_cache/$(printf '%s' "$_oc_key" | cut -c1-2)/$_oc_key
    if [ -f "$_oc_entry.o" ] && cp "$_oc_entry.o" "$_oc_object" 2>/dev/null; then
        cat "$_oc_entry.log" >&2 2>/dev/null || :
        touch "$_oc_entry.o" "$_oc_entry.log" 2>/dev/null || :
        return 0
    fi
    _oc_status=0
    "$@" -o "$_oc_object" 2>"$_oc_object.stderr" || _oc_status=$?
    cat "$_oc_object.stderr" >&2
    if [ "$_oc_status" = 0 ] && mkdir -p "${_oc_entry%/*}" 2>/dev/null; then
        # Checks that store the same key at once each write a file of their own and rename it:
        # a reader finds a whole object or none.
        if cp "$_oc_object.stderr" "$_oc_entry.log.$$" && cp "$_oc_object" "$_oc_entry.o.$$"; then
            mv -f "$_oc_entry.log.$$" "$_oc_entry.log" && mv -f "$_oc_entry.o.$$" "$_oc_entry.o"
        fi
        rm -f "$_oc_entry.log.$$" "$_oc_entry.o.$$"
    fi
    rm -f "$_oc_object.stderr"
    return "$_oc_status"
}

# The object of source $2 in directory $1.
objects_name() {
    printf '%s/%s.o\n' "$1" "$(printf '%s' "${2#"$_objects_root"/}" | tr / _)"
}

objects_compile() { # dir cc arg... -- source...
    _ob_dir=$1
    shift
    mkdir -p "$_ob_dir"
    # The command stays in "$@", the sources go to a list: each argument goes round once.
    _ob_sources= _ob_left=$#
    while [ "$_ob_left" -gt 0 ]; do
        _ob_arg=$1
        shift
        _ob_left=$((_ob_left - 1))
        if [ "$_ob_arg" = -- ]; then
            # The sources are the arguments not yet gone round, at the front.
            while [ "$_ob_left" -gt 0 ]; do
                _ob_sources="$_ob_sources $1"
                shift
                _ob_left=$((_ob_left - 1))
            done
        else
            set -- "$@" "$_ob_arg"
        fi
    done
    [ -z "$_objects_cache" ] || _objects_identity "$1"
    # At most BUILD_JOBS at once. POSIX sh cannot wait for whichever job ends first: with the pool
    # full, it waits for the oldest. A job that fails leaves DIR/NAME.failed.
    _ob_pids= _ob_running=0
    for _ob_source in $_ob_sources; do
        _ob_object=$(objects_name "$_ob_dir" "$_ob_source")
        rm -f "$_ob_object" "${_ob_object%.o}.failed"
        if [ "$_ob_running" -ge "$_objects_jobs" ]; then
            wait "${_ob_pids%% *}" || :
            _ob_pids=${_ob_pids#* }
            _ob_running=$((_ob_running - 1))
        fi
        (objects_cc "$_ob_object" "$@" -c "$_ob_source" >"${_ob_object%.o}.log" 2>&1 || : >"${_ob_object%.o}.failed") &
        _ob_pids="$_ob_pids$! "
        _ob_running=$((_ob_running + 1))
    done
    for _ob_pid in $_ob_pids; do wait "$_ob_pid" || :; done
    _ob_status=0
    for _ob_source in $_ob_sources; do
        _ob_object=$(objects_name "$_ob_dir" "$_ob_source")
        if [ -f "${_ob_object%.o}.failed" ]; then _ob_status=1; else printf '%s\n' "$_ob_object"; fi
    done
    return "$_ob_status"
}

objects_failed() { # dir source...
    _of_dir=$1
    shift
    for _of_source in "$@"; do
        _of_object=$(objects_name "$_of_dir" "$_of_source")
        [ -f "${_of_object%.o}.failed" ] || continue
        printf '  %s: error\n' "${_of_source#"$_objects_root"/}"
        sed 's/^/    /' "${_of_object%.o}.log" | head -n 20
    done
}
