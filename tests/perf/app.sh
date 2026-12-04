#!/bin/sh
# The shell-driven real workloads of tests/perf/bench.py (app.compile, app.compile-j4, app.git),
# run inside the benchmark rootfs (rootfs.py) by the guest's own shell: everything below is guest
# programs. The other app.* cases run their one program directly (workloads.py).
#
#   sh /bench/app.sh compile|compile-j4|git WORK_DIR
#
# WORK_DIR is a fresh directory of the run's; the case leaves its files there.
set -eu
case=$1
work=$2
cd "$work"
case $case in
    compile|compile-j4)
        # Lua 5.4: about 35 C files, each a gcc driver, cc1, as; then ar and two links.
        cp -r /bench/src/lua-5.4.7 lua
        jobs=1
        [ "$case" = compile-j4 ] && jobs=4
        make -s -C lua/src -j"$jobs" CC=gcc MYCFLAGS= linux-noreadline >/dev/null
        ./lua/src/lua -e 'print(("ok"):upper())'
        ;;
    git)
        # The Lua tree as a repository: init, add, commit, status, a local clone, history.
        cp -r /bench/src/lua-5.4.7 repo
        cd repo
        git init -q
        git -c user.name=bench -c user.email=bench@localhost add .
        git -c user.name=bench -c user.email=bench@localhost commit -qm import
        echo '-- edit' >>src/lua.c
        git status --short
        git -c user.name=bench -c user.email=bench@localhost commit -qam edit
        cd ..
        git clone -q --no-hardlinks repo clone
        git -C clone log -p | wc -l
        ;;
    *)
        echo "app.sh: unknown case $case" >&2
        exit 2
        ;;
esac
