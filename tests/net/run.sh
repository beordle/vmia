#!/bin/sh
# Guest sockets through the instance's egress handler (runtime/core/net/egress.h), end to end: a
# SOCKS5 server and an HTTP CONNECT proxy with their fixtures (socks5_server.py) serve test
# addresses that no host route reaches, and the guest program tests/linux/net.c checks what a worker makes of them.
#
#   sh tests/net/run.sh linux WORKER OUT_DIR       the Linux vmia, by --egress
#   sh tests/net/run.sh wine WORKER_EXE OUT_DIR    the Windows x64 worker under wine, by --egress
#
# For wine, WORKER_EXE is the engine-test build (tools/build_windows.sh --engine-test),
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
read -r socks_port http_port echo_port dns_port http_proxy_port slow_port <"$out/socks.ready"
: "$echo_port"
proxy="socks5://guest%20user:p%40ss%3Aword@127.0.0.1:$socks_port"
http_proxy="http://guest%20user:p%40ss%3Aword@127.0.0.1:$http_proxy_port"

# guest NAME SETTING PROGRAM ARG...: runs PROGRAM with egress SETTING, and the DNS rules in $dns
# (--dns; none when empty, the setting's default when "default") and the options in $options; its
# output goes to OUT_DIR/NAME.out, and its exit status to $status.
dns=
options=
windows_path() { printf 'Z:%s' "$1" | tr / '\\'; }
guest() {
    name=$1 setting=$2
    shift 2
    status=0
    if [ "$kind" = linux ]; then
        set -- --root / "$@"
        [ "$dns" = default ] || set -- --dns "$dns" "$@"
        # shellcheck disable=SC2086 # NET_RUN_OPTIONS and $options: options without spaces (--debug window=1)
        timeout 60 "$worker" run ${NET_RUN_OPTIONS:-} $options --egress "$setting" "$@" >"$out/$name.out" 2>&1 </dev/null || status=$?
    else
        # As tools/wine_smoke.sh runs the worker: on a terminal, with only what the run needs.
        command="env -i HOME='$HOME' PATH=/usr/bin:/bin WINEPREFIX='${WINEPREFIX:-$out/wineprefix}' WINEDEBUG=-all"
        command="$command '${WINE:-wine}' '$(windows_path "$worker")' run $options --egress '$setting'"
        if [ "$dns" != default ]; then command="$command --dns '$dns'"; fi
        # The program is a path of the guest: its directory is the guest's /t, over an empty root.
        program=$1
        shift
        command="$command -v '$(windows_path "$(dirname "$program")"):/t' scratch /t/$(basename "$program") $*"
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

association_count() { awk '/^ASSOCIATE$/ { ++count } END { print count + 0 }' "$out/socks.log"; }
one_association() {
    before=$(association_count)
    net "$1" "$proxy" "$1"
    if [ "$(association_count)" -ne "$((before + 1))" ]; then
        printf 'net-%s: FAILED (expected one SOCKS5 association across both processes)\n' "$1"
        failed="$failed $1-association"
    fi
}

for test in tcp tcp-fork nonblock refused udp environment options; do net "$test" "$proxy" "$test"; done
one_association udp-fork
one_association udp-fork-late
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
# With no network, the guest's sockets are still there (refactor/10-network.md, "No network on the
# host"): its loopback across fork, and the socket options on it, as with one.
check loopback-deny 'tcp6 done' 0 deny "$out/loopback" all
net options-deny deny options
# A published port (-p, refactor/10-network.md): a host process reaches the guest's listener at the
# host port, and the guest sees it come from the gateway. Each worker has the instance's loopback
# table publish it; tests/linux/run.sh also checks that an unpublished port is refused.
"${CC:-cc}" -O1 "$here/../linux/loopback.c" -o "$out/loopback_host"
host_port=$("$out/loopback_host" free-port)
options="-p $host_port:8082"
rm -f "$out/published.out"
guest published "$proxy" "$out/loopback" serve 8082 &
serving=$!
options=
tries=0
until grep -q listening "$out/published.out" 2>/dev/null || [ "$tries" -ge 300 ]; do
    sleep 0.1
    tries=$((tries + 1))
done
connected=$("$out/loopback_host" connect "$host_port" 2>&1 || true)
wait "$serving" || true
if [ "$connected" = 'connect: served' ] && grep -q '^served 10\.0\.2\.2:[0-9]*$' "$out/published.out"; then
    passed=$((passed + 1))
    printf 'net-published: ok\n'
else
    printf 'net-published: FAILED (the host saw "%s")\n' "$connected"
    sed 's/^/    /' "$out/published.out" | tail -n 20
    failed="$failed published"
fi

# DNS strategies (core/net/dns.h). logged NAME LINE: the server must have logged LINE.
logged() {
    if ! grep -qx -- "$2" "$out/socks.log"; then
        printf 'net-%s: FAILED (the server did not log "%s")\n' "$1" "$2"
        failed="$failed $1-log"
    fi
}
# fake-ip: the proxy is asked for the name; a blocked name does not exist, over UDP and TCP.
dns='blocked.test nxdomain; .test fake-ip'
net fake-ip "$proxy" fake-ip
net dns-fork "$proxy" dns-fork
one_association udp-exec
if [ "$kind" = wine ]; then one_association udp-scm; fi
logged fake-ip 'CONNECT example.test:80'
# remote: the queries go through the proxy to the name server named, by UDP ASSOCIATE or by a
# TCP connection; the proxy maps 192.0.2.53:53 to the fixture name server.
dns='remote:192.0.2.53'
net remote "$proxy" resolved
logged remote 'UDP 192.0.2.53:53'
dns='remote:192.0.2.53/tcp'
net remote-tcp "$proxy" resolved
logged remote-tcp 'CONNECT 192.0.2.53:53'
# The instance's answer cache (core/net/dns_cache.h): example.test resolved 12 times, by a process,
# its child and the process again, reaches the name server once for its A record and once for its
# AAAA (no data, with an SOA: negative caching), however many name servers resolv.conf lists (musl
# asks each); without the cache, at least once a lookup. queries TYPE: the queries for
# example.test of TYPE the name server answered since the log was emptied.
queries() { grep -cx "QUERY example.test $1" "$out/socks.log" || :; }
for cache in on off; do
    dns='remote:192.0.2.53/tcp'
    if [ "$cache" = off ]; then dns="cache:off; $dns"; fi
    : >"$out/socks.log"
    net "cache-$cache" "$proxy" resolved-again 10
    for type in 1 28; do
        count=$(queries "$type")
        if { [ "$cache" = on ] && [ "$count" -ne 1 ]; } || { [ "$cache" = off ] && [ "$count" -lt 12 ]; }; then
            printf 'net-cache-%s: FAILED (%s queries of type %s for example.test reached the name server)\n' \
                "$cache" "$count" "$type"
            failed="$failed cache-$cache-queries-$type"
        fi
    done
done
# direct: from the host to the fixture name server, never through the proxy.
dns="direct:127.0.0.1:$dns_port"
: >"$out/socks.log"
net direct "$proxy" resolved
if grep -q ':53$' "$out/socks.log"; then
    printf 'net-direct: FAILED (a query went through the server)\n'
    failed="$failed direct-log"
fi
dns=
# A connection still in progress goes to another process (SCM_RIGHTS), as Linux lets any open
# socket go: directly (the slow listener holds it back until the guest asks), and through each
# kind of proxy while the proxy holds its answer back (the broker makes those connections).
net tcp-scm-direct direct tcp-scm 10.0.2.2 "$slow_port" "$http_port"
net many-epoll "$proxy" many-epoll
net http-many-epoll "$http_proxy" many-epoll
net tcp-scm "$proxy" tcp-scm 192.0.2.11 80
net http-tcp-scm "$http_proxy" tcp-scm 192.0.2.11 80
# Through an HTTP proxy's CONNECT: connections as through SOCKS5, with the same credentials, and
# no datagrams.
for test in tcp tcp-fork nonblock refused; do net "http-$test" "$http_proxy" "$test"; done
net http-udp "$http_proxy" udp-unreachable
net http-auth-denied "http://guest%20user:wrong@127.0.0.1:$http_proxy_port" auth-denied
# Without DNS rules, a proxy resolves the guest's names (fake-ip), either kind of proxy.
dns=default
: >"$out/socks.log"
net http-default-names "$http_proxy" default-names
logged http-default-names 'CONNECT example.test:80'
net socks-default-names "$proxy" default-names
dns=
if [ "$kind" = linux ]; then
    # Rules the egress setting cannot serve stop the worker before the guest starts.
    dns=fake-ip
    check bad-dns 'vmia: --dns: fake-ip needs .*' 125 direct "$out/net" tcp
    dns='example.test bogus'
    check bad-dns-line 'vmia: --dns, line 1: the action is one of .*' 125 "$proxy" "$out/net" tcp
    dns=
fi
if [ "$kind" = linux ]; then
    # A setting the worker cannot use stops it before the guest starts.
    check bad-setting 'vmia: .*' 125 socks5://proxy.example:1080 "$out/net" tcp
    # A program of the host's, through its dynamic linker: curl's own connect and poll loop.
    if [ -x /usr/bin/curl ]; then check curl proxied 0 "$proxy" /usr/bin/curl -sS -m 20 http://192.0.2.10/; fi
fi

if [ -n "$failed" ]; then
    printf 'net tests (%s) failed:%s\n' "$kind" "$failed"
    exit 1
fi
printf 'net tests (%s): %d passed\n' "$kind" "$passed"
