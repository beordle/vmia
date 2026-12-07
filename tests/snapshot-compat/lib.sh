# Sourced by tests/snapshot-compat/add.sh and run.sh: running a guest of tests/linux/snapshot.c in
# the Linux x86-64 worker or, under wine, the Windows x64 shadow worker, and restoring a snapshot
# in either (runtime/refactor/11-snapshot.md, "黄金快照").
#
# The callers set: linux_worker (the Linux vmia), windows_worker (the engine-test build's
# vmia-engine-test.exe, or empty), wine (the wine executable) and prefix (WINEPREFIX).

# The files the guests reach by path: the same guest path on both workers, which a Windows host
# directory can only give with lowercase names (core/fs/namecodec.h).
compat_guest_dir=/tmp/vmia-snapshot-compat

# The value of KEY in manifest FILE: what follows "KEY " on its line.
manifest_value() { # file key
    sed -n "s/^$2 //p" "$1" | head -n 1
}

# Wine sees the Linux file system as drive Z:.
windows_path() { printf 'Z:%s' "$1" | tr / '\\'; }

# With wine_home set, the instances' names are kept there (VMIA_HOME, as a Windows path).
on_wine() { # arguments...
    env -i HOME="$HOME" PATH=/usr/bin:/bin WINEPREFIX="$prefix" WINEDEBUG=-all \
        ${wine_home:+"VMIA_HOME=$wine_home"} "$wine" "$windows_worker" "$@"
}

# Waits up to 30 seconds for a line matching PATTERN in FILE.
wait_line() { # file pattern
    tries=0
    until grep -q -- "$2" "$1" 2>/dev/null; do
        tries=$((tries + 1))
        [ "$tries" -le 600 ] || return 1
        sleep 0.05
    done
}

# Restores snapshot SNAP with WORKER (linux or windows) as manifest MANIFEST says: with the DNS
# setting the guest ran with and, given USER (UID:GID), with the worker's --user, which a snapshot
# that records credentials overrides. Creates the file the guest waits for, if it waits for one.
# The guest's stdout goes to OUT, without carriage returns; stderr to OUT.err. Returns the
# worker's status, which it also leaves in compat_status.
compat_restore() { # worker manifest snap out [user]
    cr_restorer=$1 cr_snap=$3 cr_out=$4 cr_user=${5:-}
    cr_go=$(manifest_value "$2" go)
    cr_egress=$(manifest_value "$2" egress)
    cr_dns=$(manifest_value "$2" dns)
    if [ -n "$cr_go" ]; then
        mkdir -p "${cr_go%/*}"
        touch "$cr_go"
    fi
    compat_status=0
    if [ "$cr_restorer" = linux ]; then
        set -- restore --root /
        [ -z "$cr_user" ] || set -- "$@" --user "$cr_user"
        [ -z "$cr_egress" ] || set -- "$@" --egress "$cr_egress"
        [ -z "$cr_dns" ] || set -- "$@" --dns "$cr_dns"
        (cd / && exec timeout 60 "$linux_worker" "$@" "$cr_snap") >"$cr_out.raw" 2>"$cr_out.err" </dev/null ||
            compat_status=$?
    else
        set -- restore --root 'Z:\'
        [ -z "$cr_user" ] || set -- "$@" --user "$cr_user"
        [ -z "$cr_egress" ] || set -- "$@" --egress "$cr_egress"
        [ -z "$cr_dns" ] || set -- "$@" --dns "$cr_dns"
        timeout 120 env -i HOME="$HOME" PATH=/usr/bin:/bin WINEPREFIX="$prefix" WINEDEBUG=-all "$wine" \
            "$windows_worker" "$@" "$(windows_path "$cr_snap")" >"$cr_out.raw" 2>"$cr_out.err" </dev/null || compat_status=$?
    fi
    tr -d '\r' <"$cr_out.raw" >"$cr_out"
    rm -f "$cr_out.raw"
    return "$compat_status"
}
