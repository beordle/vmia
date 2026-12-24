#!/bin/sh
# What earlier jobs of a project runner left, taken away before a job's build
# (runtime/refactor/53-merge-queue.md, section 6.5; .github/actions/setup-moon-zig).
#
#   runner_clean.sh guests           end the guests still running. The runner ends a finished job's
#                                    processes by a variable of their environment, which a guest does
#                                    not have. A runner has a user of its own and runs one job at a
#                                    time, so before the build a guest of this user is no one's.
#   runner_clean.sh cache [LIMIT_KB] remove zig's cache when it is over the limit (20 GiB), measured
#                                    at most every six hours. zig never removes anything from it, and
#                                    it goes whole: its manifests name the objects beside them.
set -eu

guests() {
    user=$(id -u)
    for process in /proc/[0-9]*; do
        [ "$(stat -c %u "$process" 2>/dev/null)" = "$user" ] || continue
        program=$(readlink "$process/exe" 2>/dev/null) || continue
        program=${program% (deleted)}
        case ${program##*/} in
        vmia | vmia-* | vmia_*)
            echo "left by an earlier job, ended: ${process#/proc/} $program"
            kill -9 "${process#/proc/}" 2>/dev/null || :
            ;;
        esac
    done
}

cache() { # limit in KiB
    directory=${ZIG_GLOBAL_CACHE_DIR:-${XDG_CACHE_HOME:-$HOME/.cache}/zig}
    [ -d "$directory" ] || return 0
    measured=$directory/vmia-measured
    [ -z "$(find "$measured" -mmin -360 2>/dev/null)" ] || return 0
    used=$(du -sk "$directory" 2>/dev/null | cut -f1)
    if [ "${used:-0}" -gt "$1" ]; then
        echo "zig's cache is $((used / 1024)) MiB, over $(($1 / 1024)): removed"
        # Only what zig makes there: the variable could name any directory.
        for part in b h o tmp z; do rm -rf "${directory:?}/$part"; done
    fi
    touch "$measured"
}

case ${1:-} in
guests) guests ;;
cache) cache "${2:-20971520}" ;;
*) echo "usage: $0 guests | cache [LIMIT_KB]" >&2; exit 2 ;;
esac
