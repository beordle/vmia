#!/bin/sh
# Wisp (refactor/40-wisp.md, section 9): the relay, its policy and the client in Node (unit.mjs),
# then guests of vmia.wasm whose network goes through the Node relay (`--egress ws://...`) to
# servers on 127.0.0.1 (fixture.mjs): the default DNS (remote:8.8.8.8/tcp, which the relay sends
# to the fixture's name server); with fake-ip (--dns) an HTTP fetch by a name only the relay
# knows, the fake-ip answer that name got, and an echo through nc; a destination the policy
# refuses; a name server the guest names (`--dns remote:SERVER/tcp`); and repeated lookups that
# the instance's answer cache answers (one query reaches the name server). Nothing reaches
# beyond this machine. What a guest gets is what Linux gives for the same connections: with no
# relay there is no native run to compare with, so the answers are written here.
#
#   sh tests/wisp/run.sh BUILD_DIR
#
# BUILD_DIR holds vmia.wasm and rootfs.pack (an Alpine minirootfs), as tests/wasm/run.sh leaves
# them; without them only unit.mjs runs. Needs Node 22 (NODE). Exits 1 when a check fails.
set -eu

if [ "$#" -ne 1 ]; then
    printf '%s\n' 'usage: sh tests/wisp/run.sh BUILD_DIR' >&2
    exit 2
fi
out=$(CDPATH= cd -- "$1" && pwd)
repo=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
node=${NODE:-node}
failures=0

"$node" "$repo/tests/wisp/unit.mjs" || failures=$((failures + 1))

if [ ! -f "$out/vmia.wasm" ] || [ ! -f "$out/rootfs.pack" ]; then
    printf '%s\n' 'wisp: no vmia.wasm and rootfs.pack: no guest ran'
    [ "$failures" -eq 0 ]
    exit
fi

rm -f "$out/wisp.ports"
"$node" "$repo/tests/wisp/fixture.mjs" "$out/wisp.ports" &
fixture=$!
trap 'kill "$fixture" 2>/dev/null || :' EXIT
tries=0
while [ ! -s "$out/wisp.ports" ] && [ "$tries" -lt 100 ]; do
    sleep 0.1
    tries=$((tries + 1))
done
read -r relay http echo dns <"$out/wisp.ports"

# guest NAME EXPECTED_STATUS EXPECTED_OUTPUT -- VMIA_RUN_ARGS...
guest() {
    name=$1 want_status=$2
    printf '%s' "$3" >"$out/wisp.want"
    shift 4
    status=0
    timeout 120 "$node" "$repo/runtime/embed/js/node.mjs" --wasm "$out/vmia.wasm" --image alpine="$out/rootfs.pack" \
        run "$@" </dev/null >"$out/wisp.got" 2>&1 || status=$?
    if [ "$status" -ne "$want_status" ] || ! cmp -s "$out/wisp.got" "$out/wisp.want"; then
        printf 'wisp: %s: status %s (want %s)\n' "$name" "$status" "$want_status"
        diff "$out/wisp.want" "$out/wisp.got" | sed 's/^/    /' | head -n 20
        failures=$((failures + 1))
    else
        printf 'wisp: %s ok\n' "$name"
    fi
}

fakeip='localhost answer:127.0.0.1,::1; fake-ip'
guest 'the default: real answers through the relay' 0 "Address: 192.0.2.7
" -- --egress "$relay" alpine /bin/busybox sh -c 'nslookup -type=a example.org | grep "^Address: 192"'
guest 'wget through the relay' 0 "hello from /path
" -- --egress "$relay" --dns "$fakeip" alpine /bin/busybox wget -q -O- "http://web.test:$http/path"
guest 'a fake-ip answer' 0 "fake-ip
" -- --egress "$relay" --dns "$fakeip" alpine /bin/busybox sh -c \
    'nslookup web.test | grep -q "^Address: 198\.18\." && echo fake-ip'
guest 'a destination the relay refuses' 1 "wget: can't connect to remote host (10.1.1.1): Permission denied
" -- --egress "$relay" alpine /bin/busybox wget -q -O- http://10.1.1.1/
guest 'nc through the relay' 0 "hi
" -- --egress "$relay" --dns "$fakeip" alpine /bin/busybox sh -c "echo hi | nc -w 2 web.test $echo"
guest 'remote:SERVER/tcp through the relay' 0 "Address: 192.0.2.7
" -- --egress "$relay" --dns "remote:127.0.0.1:$dns/tcp" alpine /bin/busybox sh -c \
    'nslookup -type=a example.org | grep "^Address: 192"'
# The instance's answer cache (core/net/dns_cache.h): five lookups of one name, in five processes,
# with the default remote:8.8.8.8/tcp, reach the name server once.
: >"$out/wisp.ports.queries"
guest 'repeated lookups answered by the cache' 0 "Address: 192.0.2.7
Address: 192.0.2.7
Address: 192.0.2.7
Address: 192.0.2.7
Address: 192.0.2.7
" -- --egress "$relay" alpine /bin/busybox sh -c \
    'for i in 1 2 3 4 5; do nslookup -type=a cached.example.org | grep "^Address: 192"; done'
queries=$(grep -cx 'QUERY cached.example.org 1' "$out/wisp.ports.queries" || :)
if [ "$queries" -ne 1 ]; then
    printf 'wisp: the cache: %s queries reached the name server (want 1)\n' "$queries"
    failures=$((failures + 1))
fi
guest 'remote over UDP through the relay' 125 "vmia: --egress or --dns: remote through a Wisp relay needs /tcp (remote:SERVER/tcp)
" -- --egress "$relay" --dns "remote:127.0.0.1:$dns" alpine /bin/true

[ "$failures" -eq 0 ]
