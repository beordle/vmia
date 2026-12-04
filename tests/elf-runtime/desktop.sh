#!/bin/sh
set -eu

vmia=${1:-./dist/vmia}
VMIA_HOME=$(mktemp -d "${TMPDIR:-/tmp}/vmia-desktop-test.XXXXXX")
export VMIA_HOME
trap 'rm -rf "$VMIA_HOME"' EXIT

"$vmia" <<'GUEST'
set -eu
test "$HOME" = /root
test "$(pwd)" = "$HOME"
printf '%s\n' persistent > "$HOME/desktop-marker"
apk add --no-progress tree
tree --version
GUEST

"$vmia" shell -- /bin/sh -e -s -- "$$" <<'GUEST'
    test "$(pwd)" = "$HOME"
    test "$(cat "$HOME/desktop-marker")" = persistent
    apk info -e tree
    tree --version

    cd /proc
    test "$(pwd -P)" = /proc
    grep -q ^MemTotal: meminfo
    cd self
    test "$(pwd -P)" = "/proc/$$"
    cd ../../root
    test "$(pwd -P)" = "$HOME"
    top -b -n 1 > /tmp/top-output
    grep -q "PID.*COMMAND" /tmp/top-output
    grep -Eq "[[:digit:]].*top -b -n 1" /tmp/top-output
    test ! -e "/proc/$1/stat"
    sleep 60 & sleeper=$!
    awk 'BEGIN {
        for (i = 0; i < 100000; ++i) values[i] = sprintf("%0256d", i)
        print "ready"; fflush()
        while (1) ++i
    }' > /tmp/proc-ready & probe=$!
    trap 'kill -KILL "$probe" "$sleeper" 2>/dev/null || :' EXIT
    for i in $(seq 15); do
        test -s /tmp/proc-ready && break
        sleep 1
    done
    grep -qx ready /tmp/proc-ready
    ls /proc | grep -qx "$probe"
    ls /proc | grep -qx "$sleeper"
    rss=$(awk '/^VmRSS:/ { print $2 }' "/proc/$probe/status")
    test "$rss" -gt 24576
    vsize=$(awk '/^VmSize:/ { print $2 }' "/proc/$probe/status")
    test "$vsize" -gt 24576
    test "$vsize" -lt 1048576
    used=$(awk '/^MemTotal:/ { total = $2 } /^MemFree:/ { print total - $2 }' /proc/meminfo)
    test "$used" -ge "$rss"
    before=$(awk '{ print $14 + $15 }' "/proc/$probe/stat")
    total_before=$(awk '/^cpu / { print $2 + $4 }' /proc/stat)
    sleep 1
    after=$(awk '{ print $14 + $15 }' "/proc/$probe/stat")
    total_after=$(awk '/^cpu / { print $2 + $4 }' /proc/stat)
    test "$((after - before))" -ge 5
    test "$((total_after - total_before))" -ge 5
    top -b -d 1 -n 2 > /tmp/top-output
    grep -Eq "^ *$probe .*awk" /tmp/top-output
    grep -Eq "^ *$sleeper .*sleep" /tmp/top-output
    kill -KILL "$probe"
    wait "$probe" 2>/dev/null || :
    test ! -e "/proc/$probe/stat"
    echo "VMIA /proc: guest process scope, CPU time, and resident memory passed"
GUEST

python3 "$(dirname "$0")/desktop_pty.py" "$vmia"
