#!/bin/sh
# An instance whose processes all sleep costs the host nothing: no thread of vmia wakes while no
# guest thread does (refactor/11-snapshot.md, "空闲的实例不醒"). It runs four guest processes that
# sleep, then counts the host's context switches of the instance's processes (the broker and every
# worker under it) over two seconds. Each process of the instance has a thread that serves
# snapshots; it used to wake every 10 ms for good, about 100 switches a second each.
#
# Usage: idle_quiet.sh VMIA DIR
set -eu
vmia=$1 dir=$2
up=$dir/idle-quiet.up
rm -f "$up"
"$vmia" run --root / /bin/sh -c "sleep 30 & sleep 30 & sleep 30 & echo up >$up; wait" &
run=$!
i=0
while [ ! -s "$up" ] && [ $i -lt 300 ]; do sleep 0.1; i=$((i + 1)); done
sleep 1
# The instance's host processes: the broker and its descendants.
tree() {
    list=$1 grew=1
    while [ $grew = 1 ]; do
        grew=0
        for stat in /proc/[0-9]*/stat; do
            pid=${stat#/proc/}; pid=${pid%/stat}
            parent=$(sed 's/.*) . \([0-9]*\).*/\1/' "$stat" 2>/dev/null) || continue
            case " $list " in *" $pid "*) continue ;; esac
            case " $list " in *" $parent "*) list="$list $pid" grew=1 ;; esac
        done
    done
    echo "$list"
}
switches() {
    total=0
    for pid in $1; do
        for status in /proc/"$pid"/task/*/status; do
            n=$(awk '/ctxt_switches/ { s += $2 } END { print s + 0 }' "$status" 2>/dev/null) || n=0
            total=$((total + n))
        done
    done
    echo $total
}
pids=$(tree $run)
before=$(switches "$pids")
sleep 2
after=$(switches "$pids")
kill $run 2>/dev/null || true
wait $run 2>/dev/null || true
count=$(echo $pids | wc -w)
echo "processes $count switches $((after - before))"
# The shell, its three sleeps and the broker at least.
[ "$count" -ge 5 ] || { echo "the instance has $count host processes, fewer than five" >&2; exit 1; }
# Before: about 600 here (nine host processes), after: none.
[ $((after - before)) -le 100 ]
