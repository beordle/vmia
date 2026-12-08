#!/bin/sh
# Writes an entry of the golden snapshot corpus (runtime/refactor/11-snapshot.md, "黄金快照"): a
# guest of tests/linux/snapshot.c, frozen by a worker of one build, with what it must print when any
# later build restores it. Run it when a release ships, and in the commit that changes a section's
# format (its version) or a file kind's record, so that the corpus holds that build's form.
#
#   sh tests/snapshot-compat/add.sh [OPTIONS] ENTRY MODE ARGUMENT
#
#   ENTRY     the entry's directory, tests/snapshot-compat/ENTRY: lowercase letters, digits and '-',
#             by convention COMMIT-WRITER-MODE (27c2880-linux-counter)
#   MODE ARGUMENT   the guest: counter N, state, names N, or shm (tests/linux/snapshot.c; the file
#             that state and shm wait for is the corpus's own)
#
#   --writer linux|windows  the worker that freezes the guest (default linux); windows needs wine
#   --expected-by linux|windows  the worker of the same build whose restore gives expected.out
#                           (default: the writer); for an old Windows build that cannot restore its
#                           own snapshot (one with cwd /, before the fix in host/win32/dir_fs.c)
#   --linux WORKER          that build's Linux vmia (default: build this tree's)
#   --windows WORKER        that build's vmia-engine-test.exe (default: build this tree's)
#   --commit SHA            the commit those workers were built from (default: this tree's HEAD,
#                           which must then have no changes to runtime/)
#   --expect-user "UID GID" what the restored counter's "user" line must say (default: what the
#                           writing build says). A build from before credentials (0289191) records
#                           none, and a restore gives the guest the restoring worker's --user, which
#                           run.sh sets to 4242:4242: pass "4242 4242" for such a build
#   --restore "linux windows"  the workers that restore it (default: both)
#   --guest SOURCE          the guest program's source (default: tests/linux/snapshot.c); for an
#                           older build, its own commit's copy runs only what that build could do
#
# The entry holds the snapshot (snapshot.gz), the guest's stdout after the writer's own build
# restored it (expected.out, the "user" line as --expect-user says), and its manifest. Needs zig
# for the guest (ZIG); WINE and WINEPREFIX as tests/migrate/run.sh takes them.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
runtime=$(CDPATH= cd -- "$here/../../runtime" && pwd)
zig=${ZIG:-zig}
writer=linux expected_by= linux_worker= windows_worker= commit= expect_user= restorers="linux windows" source=$here/../linux/snapshot.c
while [ "$#" -gt 0 ]; do
    case "$1" in
        --writer) writer=$2; shift 2 ;;
        --expected-by) expected_by=$2; shift 2 ;;
        --linux) linux_worker=$2; shift 2 ;;
        --windows) windows_worker=$2; shift 2 ;;
        --commit) commit=$2; shift 2 ;;
        --expect-user) expect_user=$2; shift 2 ;;
        --restore) restorers=$2; shift 2 ;;
        --guest) source=$2; shift 2 ;;
        -*) printf 'add.sh: unknown option %s\n' "$1" >&2; exit 2 ;;
        *) break ;;
    esac
done
if [ "$#" -lt 2 ] || [ "$#" -gt 3 ]; then
    sed -n '7,9p' "$0" >&2
    exit 2
fi
entry=$1 mode=$2 argument=${3:-}
case $entry in *[!a-z0-9-]*|'') printf 'add.sh: ENTRY takes lowercase letters, digits and -\n' >&2; exit 2 ;; esac
case $mode in counter|names|state|shm) ;; *) printf 'add.sh: MODE is counter, names, state or shm\n' >&2; exit 2 ;; esac
dir=$here/$entry
[ ! -e "$dir" ] || { printf 'add.sh: %s exists\n' "$dir" >&2; exit 1; }

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
if [ -z "$commit" ]; then
    if [ -n "$(git -C "$runtime" status --porcelain -- .)" ]; then
        printf 'add.sh: runtime/ has changes: commit them, or name the build with --commit\n' >&2
        exit 1
    fi
    commit=$(git -C "$runtime" rev-parse HEAD)
fi
if [ -z "$linux_worker" ]; then
    ZIG=$zig sh "$runtime/tools/build_linux.sh" "$work/linux" >"$work/build-linux.log" 2>&1 || { tail -n 20 "$work/build-linux.log" >&2; exit 1; }
    linux_worker=$work/linux/vmia
fi
if [ -z "$windows_worker" ] && { [ "$writer" = windows ] || case " $restorers " in *" windows "*) true ;; *) false ;; esac; }; then
    sh "$runtime/tools/build_windows.sh" "$work/windows" --zig "$zig" --engine-test >"$work/build-windows.log" 2>&1 ||
        { tail -n 20 "$work/build-windows.log" >&2; exit 1; }
    windows_worker=$work/windows/vmia-engine-test.exe
fi
wine=$(command -v "${WINE:-wine}" || true)
prefix=${WINEPREFIX:-$work/wineprefix}
. "$here/lib.sh"
if [ -n "$windows_worker" ]; then
    [ -n "$wine" ] || { printf 'add.sh: wine not found; set WINE\n' >&2; exit 1; }
    windows_worker=$(windows_path "$(CDPATH= cd -- "$(dirname -- "$windows_worker")" && pwd)/${windows_worker##*/}")
fi

mkdir -p "$compat_guest_dir"
program=$compat_guest_dir/snapshot-$$
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$source" -o "$program"
cpu=x86-64-v2
egress= dns= go=
case $mode in
    counter) ready='count 10' ;;
    names) ready='count 10' egress=socks5://127.0.0.1:9 dns='.test fake-ip:198.18.0.0/16' ;;
    state|shm)
        ready=ready
        go=$compat_guest_dir/$entry.go
        argument=$go
        ;;
esac
rm -f "${go:-/nonexistent}"

# The manifest: what run.sh needs to restore it, and where it came from.
mkdir -p "$work/entry"
{
    printf '# A golden snapshot: tests/snapshot-compat/add.sh wrote it, run.sh restores it.\n'
    printf 'commit %s\n' "$commit"
    printf 'written %s\n' "$(date -u +%Y-%m-%d)"
    printf 'writer %s\n' "$writer"
    printf 'cpu %s\n' "$cpu"
    printf 'guest %s %s\n' "$mode" "$argument"
    [ -z "$go" ] || printf 'go %s\n' "$go"
    [ -z "$egress" ] || printf 'egress %s\n' "$egress"
    [ -z "$dns" ] || printf 'dns %s\n' "$dns"
    printf 'restore %s\n' "$restorers"
} >"$work/entry/manifest"

# Freeze the guest once it is READY, in the writer, and have the worker exit.
snap=$work/entry/snapshot
if [ "$writer" = linux ]; then
    export VMIA_HOME=$work/home
    set -- run --name "compat-$$" --cpu "$cpu" --root /
    [ -z "$egress" ] || set -- "$@" --egress "$egress"
    [ -z "$dns" ] || set -- "$@" --dns "$dns"
    (cd / && exec "$linux_worker" "$@" "$program" "$mode" "$argument") >"$work/run.out" 2>"$work/run.err" </dev/null &
    guest=$!
    wait_line "$work/run.out" "$ready" &&
        timeout 30 "$linux_worker" snapshot --exit "compat-$$" "$snap" >>"$work/run.err" 2>&1 </dev/null || :
else
    # The root is the host's own, which wine's Z:\ is: the program is the same path in the guest.
    wine_home=$(windows_path "$work/home-windows")
    set -- run --name "compat-$$" --cpu "$cpu" --root 'Z:\'
    [ -z "$egress" ] || set -- "$@" --egress "$egress"
    [ -z "$dns" ] || set -- "$@" --dns "$dns"
    on_wine "$@" "$program" "$mode" "$argument" >"$work/run.out" 2>"$work/run.err" </dev/null &
    guest=$!
    wait_line "$work/run.out" "$ready" &&
        timeout 60 env -i HOME="$HOME" PATH=/usr/bin:/bin WINEPREFIX="$prefix" WINEDEBUG=-all \
            VMIA_HOME="$wine_home" "$wine" "$windows_worker" snapshot --exit "compat-$$" "$(windows_path "$snap")" \
            >>"$work/run.err" 2>&1 </dev/null || :
fi
status=0
wait "$guest" || status=$?
rm -f "$program"
if [ "$status" -ne 0 ] || [ ! -f "$snap" ]; then
    printf 'add.sh: the %s worker wrote no snapshot\n' "$writer" >&2
    cat "$work/run.out" "$work/run.err" >&2
    exit 1
fi

# What the guest prints once restored, by the writer's own build.
if ! compat_restore "${expected_by:-$writer}" "$work/entry/manifest" "$snap" "$work/entry/expected.out"; then
    printf 'add.sh: the %s worker of the same build did not restore it\n' "${expected_by:-$writer}" >&2
    cat "$work/entry/expected.out" "$work/entry/expected.out.err" >&2
    exit 1
fi
rm -f "$work/entry/expected.out.err"
if [ -n "$expect_user" ]; then
    sed "s/^user .*/user $expect_user/" "$work/entry/expected.out" >"$work/expected" && mv "$work/expected" "$work/entry/expected.out"
fi
gzip -9 -n "$snap"
mv "$work/entry" "$dir"
printf 'add.sh: wrote %s (%s bytes)\n' "$dir" "$(wc -c <"$dir/snapshot.gz" | tr -d ' ')"
