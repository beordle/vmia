#!/bin/sh
# Guest sockets through the instance's egress handler (runtime/core/net/egress.h), end to end: a
# SOCKS5 server with its fixtures (socks5_server.py) serves test addresses that no host route
# reaches, and the guest program tests/linux/net.c checks what a worker makes of them.
#
#   sh tests/net/run.sh linux WORKER OUT_DIR       the Linux worker, configured by ELFRUN_EGRESS
#   sh tests/net/run.sh wine WORKER_EXE OUT_DIR    the Windows x64 worker under wine, by --egress
#
# For wine, WORKER_EXE is the engine-test build (windows/build_x86_64_shadow.sh --engine-test),
# which runs the guest without an AppContainer: wine has none. Needs python3, and zig (ZIG,
# default: zig on PATH) for the guest program. Prints a line for each case; exits 0 when all pass.
set -eu

if [ "$#" -ne 3 ] || { [ "$1" != linux ] && [ "$1" != wine ]; }; then
    printf '%s\n' 'usage: sh tests/net/run.sh linux|wine WORKER OUT_DIR' >&2
    exit 2
fi
kind=$1 worker=$2 out=$3
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
zig=${ZIG:-zig}
mkdir -p "$out"
out=$(CDPATH= cd -- "$out" && pwd)
command -v python3 >/dev/null 2>&1 || { printf 'net: python3 not found\n' >&2; exit 2; }

"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$here/../linux/net.c" -o "$out/net"
"$zig" cc -target x86_64-linux-musl -O1 -static -fPIE -pie "$here/../linux/loopback.c" -o "$out/loopback"

rm -f "$out/socks.ready" "$out/socks.log"
timeout 900 python3 -I "$here/socks5_server.py" --fixtures --user 'guest user' --password 'p@ss:word' \
    --ready "$out/socks.ready" --log "$out/socks.log" &
server=$!
trap 'kill "$server" 2>/dev/null || true' EXIT
tries=0
while [ ! -s "$out/socks.ready" ] && [ "$tries" -lt 100 ]; do sleep 0.1; tries=$((tries + 1)); done
read -r socks_port http_port echo_port <"$out/socks.ready"
: "$echo_port"
proxy="socks5://guest%20user:p%40ss%3Aword@127.0.0.1:$socks_port"

# guest NAME SETTING PROGRAM ARG...: runs PROGRAM with egress SETTING; its output goes to
# OUT_DIR/NAME.out, and its exit status to $status.
windows_path() { printf 'Z:%s' "$1" | tr / '\\'; }
guest() {
    name=$1 setting=$2
    shift 2
    status=0
    if [ "$kind" = linux ]; then
        env ELFRUN_EGRESS="$setting" timeout 60 "$worker" "$@" >"$out/$name.out" 2>&1 </dev/null || status=$?
    else
        # As tools/wine_smoke.sh runs the worker: on a terminal, with only what the run needs.
        command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='${WINEPREFIX:-$out/wineprefix}' WINEDEBUG=-all"
        command="$command '${WINE:-wine}' '$(windows_path "$worker")' run --egress '$setting'"
        program=$(windows_path "$1")
        shift
        command="$command '$program' $*"
        (cd "$out" && timeout 120 script -qfc "$command" /dev/null) 2>&1 </dev/null |
            tr -d '\r' | sed "s/$(printf '\033')\\[[0-9;?]*[A-Za-z]//g" >"$out/$name.out" || true
    fi
}

passed=0
failed=
# check NAME LINE STATUS SETTING PROGRAM ARG...: PROGRAM must print LINE and, on Linux, end with
# STATUS (script does not pass the status on under wine).
check() {
    name=$1 line=$2 expected=$3
    shift 3
    guest "$name" "$@"
    if grep -qx -- "$line" "$out/$name.out" && { [ "$kind" = wine ] || [ "$status" -eq "$expected" ]; }; then
        passed=$((passed + 1))
        printf 'net-%s: ok\n' "$name"
    else
        printf 'net-%s: FAILED (status %s)\n' "$name" "$status"
        sed 's/^/    /' "$out/$name.out" | tail -n 20
        failed="$failed $name"
    fi
}
# net NAME SETTING ARG...: the guest program, run with ARG, must print PASSED.
net() { net_name=$1 net_setting=$2; shift 2; check "$net_name" PASSED 0 "$net_setting" "$out/net" "$@"; }

for test in tcp nonblock refused udp environment; do net "$test" "$proxy" "$test"; done
# IPv6 destinations, where the host has IPv6.
if python3 -c 'import socket; socket.socket(socket.AF_INET6).bind(("::1", 0))' 2>/dev/null; then
    net tcp6 "$proxy" tcp6
fi
# The guest's loopback is the instance's own; the host is at the gateway, reached directly: the
# server sees no request for either.
net loopback "$proxy" loopback "$http_port"
if grep -q '127\.0\.0\.1\|10\.0\.2\.2' "$out/socks.log"; then
    printf 'net-loopback: FAILED (a loopback or gateway connection went through the server)\n'
    failed="$failed loopback-direct"
fi
net auth-denied "socks5://guest%20user:wrong@127.0.0.1:$socks_port" auth-denied
# The instance's loopback network across fork (refactor/10-network.md, "Loopback"): a child reaches
# its parent's listener and datagram socket by their guest names. On Windows the child shares the
# table through the section it inherits with the process table.
check loopback-fork 'tcp6 done' 0 "$proxy" "$out/loopback" all
net denied deny denied
if [ "$kind" = linux ]; then
    # A setting the worker cannot use stops it before the guest starts.
    check bad-setting 'elfrun-linux: .*' 125 socks5://proxy.example:1080 "$out/net" tcp
    # A program of the host's, through its dynamic linker: curl's own connect and poll loop.
    if [ -x /usr/bin/curl ]; then check curl proxied 0 "$proxy" /usr/bin/curl -sS -m 20 http://192.0.2.10/; fi
fi

if [ -n "$failed" ]; then
    printf 'net tests (%s) failed:%s\n' "$kind" "$failed"
    exit 1
fi
printf 'net tests (%s): %d passed\n' "$kind" "$passed"
