#!/bin/sh
# The GDB/LLDB server of the Linux x86-64 worker (--debug gdb=PORT, engine/shadow/gdb_rsp.h;
# refactor/40-vdebug.md), driven by gdb and lldb as a user drives them. Part of check L.
#
#   sh tests/vdebug/run.sh WORKER ROOTFS OUT_DIR
#
#   WORKER  this build's Linux vmia
#   ROOTFS  an x86-64 Alpine root file system (VMIA_TEST_ROOTFS)
#
# With gdb (GDB, else gdb on PATH):
#   step              attach before the first instruction, step twice (rip moves on each time),
#                     continue: the guest's output is the native one, and gdb sees it exit (W)
#   breakpoint-fault  a breakpoint stops a static program with the registers it has there; the
#                     fault after it stops it with SIGSEGV at the faulting instruction
#   registers         at a breakpoint, xmm0 and st0 hold what the program put there (the SSE and
#                     x87 state, from the XSAVE area), fctrl is FNINIT's; rdi set by gdb is the
#                     exit code the program then exits with
#   threads           a program of two threads (one counts in memory, the other waits for it, then
#                     spins until a flag is set): at a breakpoint in the second, gdb lists both,
#                     the counting one stands still (all-stop), its registers are its own, a step of
#                     it is its step (the stop is reported for it, at the next instruction), and
#                     the flag set by gdb lets the program exit
#   fork              a shell forks and runs a program that exits 1: the child does not take the
#                     session (gdb sees the shell's exit 0, not the child's), the output is native
#   window-fork       in a guest window (--debug window=chunked) a fork makes the child in the same
#                     host process: a program forks and both run through a breakpoint; only the
#                     parent stops (fork's result in rbx is the child's pid, never 0), and gdb sees
#                     the parent, which waits for the child, exit
#   follow-fork       with --debug gdb-follow-fork a real fork's child serves its own session on a
#                     fresh port it prints; a second gdb attaches there and sees the child (fork's
#                     result 0, exit 3), while the parent (result the child's pid, exit 0) waits
# With lldb (LLDB, else lldb on PATH): step, as lldb does it.
#
# Exits 77 when neither is there. Prints a line per case; exits 0 when all pass.
set -eu

if [ "$#" -ne 3 ]; then
    echo "usage: sh tests/vdebug/run.sh WORKER ROOTFS OUT_DIR" >&2
    exit 2
fi
worker=$1 rootfs=$2
mkdir -p "$3"
out=$(CDPATH= cd -- "$3" && pwd)
gdb=$(command -v "${GDB:-gdb}" || true)
lldb=$(command -v "${LLDB:-lldb}" || true)
if [ -z "$gdb" ] && [ -z "$lldb" ]; then
    echo "vdebug: skipped (neither gdb nor lldb; set GDB or LLDB)"
    exit 77
fi
[ -n "$gdb" ] || echo "vdebug: the gdb cases skipped (no gdb; set GDB)"
[ -n "$lldb" ] || echo "vdebug: the lldb case skipped (no lldb; set LLDB)"
export VMIA_HOME="$out/home"
failed=0

free_port() {
    python3 -c 'import socket; s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])'
}

# Starts the guest of case NAME under the server and waits until it listens. Sets port and pid.
start() { # name vmia-arguments...
    name=$1
    shift
    port=$(free_port)
    "$worker" run --debug "gdb=$port" "$@" >"$out/$name.out" 2>"$out/$name.err" </dev/null &
    pid=$!
    i=0
    while ! grep -q 'vdebug: listening' "$out/$name.err" 2>/dev/null; do
        i=$((i + 1))
        if [ "$i" -gt 100 ] || ! kill -0 "$pid" 2>/dev/null; then
            echo "$name: FAILED (the server did not listen)"
            sed 's/^/    /' "$out/$name.err"
            failed=1
            return 1
        fi
        sleep 0.1
    done
}

# The guest, once its debugger is done: it has 10 s to end, then it is killed (a failed case can
# leave it running or stopped).
finish() {
    i=0
    while kill -0 "$pid" 2>/dev/null && [ "$i" -lt 100 ]; do
        sleep 0.1
        i=$((i + 1))
    done
    kill -9 "$pid" 2>/dev/null || :
    wait "$pid" || :
}

# gdb's commands against the server; its transcript is OUT/NAME.log.
with_gdb() { # gdb -ex arguments...
    timeout 120 "$gdb" -batch -nx -ex "target remote 127.0.0.1:$port" "$@" </dev/null >"$out/$name.log" 2>&1 || true
    finish
}

with_lldb() { # lldb -o/-k arguments...
    timeout 120 "$lldb" -b -o "gdb-remote 127.0.0.1:$port" "$@" </dev/null >"$out/$name.log" 2>&1 || true
    finish
}

# Each LINE must be in OUT/NAME.log.
expect() { # name detail line...
    case_name=$1 detail=$2
    shift 2
    for line in "$@"; do
        if ! grep -qF -- "$line" "$out/$case_name.log"; then
            echo "$case_name: FAILED ($detail: no \"$line\")"
            sed 's/^/    /' "$out/$case_name.log" | tail -n 30
            failed=1
            return 1
        fi
    done
    echo "$case_name: ok"
}

# rip read three times, each different. $1: the log.
rips_move() {
    python3 - "$1" <<'EOF'
import re, sys
text = open(sys.argv[1]).read()
rips = [int(v, 16) for v in re.findall(r'(?:^\$\d+ = |^\s*rip = )(0x[0-9a-f]+)', text, re.M)]
sys.exit(0 if len(rips) == 3 and rips[0] != rips[1] != rips[2] else 1)
EOF
}

# A static program at 0x400000000 (entry 0x400000078) made of CODE's bytes. $1: the file, $2: hex.
program() {
    python3 - "$1" "$2" <<'EOF'
import struct, sys
code = bytes.fromhex(sys.argv[2])
base, ehdr, phdr = 0x400000000, 64, 56
size = ehdr + phdr + len(code)
header = struct.pack('<16sHHIQQQIHHHHHH', b'\x7fELF\x02\x01\x01' + b'\x00' * 9,
                     2, 62, 1, base + ehdr + phdr, ehdr, 0, 0, ehdr, phdr, 1, 0, 0, 0)
segment = struct.pack('<IIQQQQQQ', 1, 5, 0, base, base, size, size, 0x1000)
with open(sys.argv[1], 'wb') as f:
    f.write(header + segment + code)
EOF
    chmod +x "$1"
}

# The registers and threads cases read gdb's transcript: values printed as "$N = V", one a line.
values() { # log
    sed -n 's/^\$[0-9]* = //p' "$1"
}

mkdir -p "$out/bin"
# mov eax, 0x42; xor ebx, ebx; mov rcx, [rbx] (faults at 0x40000007f); ud2
program "$out/bin/crash" b84200000031db488b0b0f0b
# movabs rax, 0x1122334455667788; movq xmm0, rax; fld1; xor edi, edi;
# mov eax, 60 (at 0x40000008b); syscall: exit(rdi)
program "$out/bin/registers" 48b8887766554433221166480f6ec0d9e831ffb83c0000000f05
# r15 = mmap(64 KiB); clone(CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD |
# CLONE_SYSVSEM, r15 + 64 KiB). The new thread: inc qword [r15] (at 0x4000000d8); jmp back. The
# first: wait until [r15] >= 1000; nop (at 0x4000000c7); spin while [r15 + 8] == 0; exit_group(0).
program "$out/bin/threads" \
    31ffbe00000100ba0300000041ba2200000049c7c0ffffffff4531c9b8090000000f054989c7488db000000100bf000f050031d24531d24531c0b8380000000f054885c0741a49813fe803000072f79049837f080074f931ffb8e70000000f0549ff07ebfb
# rbx = fork(); nop (at 0x400000082); the child: exit(3); the parent: wait4(-1), exit_group(0).
program "$out/bin/forks" \
    b8390000000f054889c3904885db750cbf03000000b83c0000000f05bfffffffff31f631d24531d2b83d0000000f0531ffb8e70000000f05

if [ -n "$gdb" ]; then
    if start step --root "$rootfs" /bin/busybox echo vdebug-ok; then
        with_gdb -ex 'p/x $rip' -ex 'si' -ex 'p/x $rip' -ex 'si' -ex 'p/x $rip' -ex 'c'
        if ! rips_move "$out/step.log"; then
            echo "step: FAILED (rip did not move on each step)"
            failed=1
        elif [ "$(cat "$out/step.out")" != vdebug-ok ]; then
            echo "step: FAILED (the output is not the native one)"
            failed=1
        else
            expect step "the exit" '[Inferior 1 (Remote target) exited normally]' || :
        fi
    fi

    if start breakpoint-fault --root "$rootfs" -v "$out/bin:/vdebug:ro" /vdebug/crash; then
        with_gdb -ex 'break *0x40000007d' -ex 'c' -ex 'p/x $rip' -ex 'p/x $rax' -ex 'c' -ex 'p/x $rip' -ex 'kill'
        expect breakpoint-fault "a stop" 'Breakpoint 1, 0x000000040000007d' '= 0x42' \
            'Program received signal SIGSEGV' '= 0x40000007f' || :
    fi

    if start registers --root "$rootfs" -v "$out/bin:/vdebug:ro" /vdebug/registers; then
        with_gdb -ex 'break *0x40000008b' -ex 'c' -ex 'p/x $xmm0.v2_int64[0]' -ex 'p $st0' -ex 'p/x $fctrl' \
            -ex 'set $rdi = 7' -ex 'c'
        expect registers "the registers" '= 0x1122334455667788' '= 1' '= 0x37f' \
            '[Inferior 1 (Remote target) exited with code 07]' || :
    fi

    if start threads --root "$rootfs" -v "$out/bin:/vdebug:ro" /vdebug/threads; then
        with_gdb -ex 'break *0x4000000c7' -ex 'c' -ex 'info threads' \
            -ex 'p *(long *)$r15' -ex 'shell sleep 0.3' -ex 'p *(long *)$r15' \
            -ex 'delete' -ex 'thread 2' -ex 'p/x $rip' -ex 'si' -ex 'p $_thread' -ex 'p/x $rip' \
            -ex 'thread 1' -ex 'set var *(long *)($r15 + 8) = 1' -ex 'c'
        # The values: the counter twice, the counting thread's rip, the thread that stepped, its rip.
        if ! values "$out/threads.log" | python3 -c '
import sys
v = sys.stdin.read().split()
if len(v) != 5: sys.exit("%d values, not 5" % len(v))
loop = (0x4000000d8, 0x4000000db)
if int(v[0]) < 1000 or v[0] != v[1]: sys.exit("the counting thread ran on while stopped: %s, %s" % (v[0], v[1]))
if int(v[2], 16) not in loop: sys.exit("thread 2 is not in its loop: %s" % v[2])
if v[3] != "2": sys.exit("the step was reported for thread %s" % v[3])
if int(v[4], 16) not in loop or v[4] == v[2]: sys.exit("thread 2 did not step: %s, then %s" % (v[2], v[4]))
' 2>"$out/threads.why"; then
            echo "threads: FAILED ($(cat "$out/threads.why"))"
            sed 's/^/    /' "$out/threads.log" | tail -n 30
            failed=1
        elif [ "$(grep -cE '^[* ] +[0-9]+ +Thread ' "$out/threads.log")" -ne 2 ]; then
            echo "threads: FAILED (info threads does not list two threads)"
            sed 's/^/    /' "$out/threads.log" | tail -n 30
            failed=1
        else
            expect threads "the exit" 'Breakpoint 1, 0x00000004000000c7' \
                '[Inferior 1 (Remote target) exited normally]' || :
        fi
    fi

    if start fork --root "$rootfs" /bin/busybox sh -c '/bin/busybox false; echo forked-ok'; then
        with_gdb -ex 'c'
        if [ "$(cat "$out/fork.out")" != forked-ok ]; then
            echo "fork: FAILED (the output is not the native one)"
            sed 's/^/    /' "$out/fork.err" | tail -n 10
            failed=1
        else
            expect fork "the exit" '[Inferior 1 (Remote target) exited normally]' || :
        fi
    fi

    if start window-fork --debug window=chunked --root "$rootfs" -v "$out/bin:/vdebug:ro" /vdebug/forks; then
        with_gdb -ex 'break *0x400000082' -ex 'c' -ex 'p $rbx' -ex 'c' -ex 'p $rbx' -ex 'c'
        if values "$out/window-fork.log" | grep -qx 0; then
            echo "window-fork: FAILED (the child, in the same host process, stopped)"
            sed 's/^/    /' "$out/window-fork.log" | tail -n 30
            failed=1
        else
            expect window-fork "the parent's stop and exit" 'Breakpoint 1, 0x0000000400000082' \
                '[Inferior 1 (Remote target) exited normally]' || :
        fi
    fi

    # --debug gdb-follow-fork: a real host fork's child serves a session of its own on a fresh port
    # it prints. A second gdb attaches there and sees the child (fork's result 0, which exits 3);
    # the parent (result the child's pid, never 0) waits for it and exits 0.
    name=follow-fork
    pport=$(free_port)
    "$worker" run --debug "gdb=$pport" --debug gdb-follow-fork --root "$rootfs" \
        -v "$out/bin:/vdebug:ro" /vdebug/forks >"$out/$name.out" 2>"$out/$name.err" </dev/null &
    pid=$!
    i=0
    while [ "$(grep -c 'vdebug: listening' "$out/$name.err" 2>/dev/null || true)" -lt 1 ]; do
        i=$((i + 1))
        if [ "$i" -gt 100 ] || ! kill -0 "$pid" 2>/dev/null; then break; fi
        sleep 0.1
    done
    # the parent, in the background: its last continue waits (wait4) until the child is reaped
    ( timeout 120 "$gdb" -batch -nx -ex "target remote 127.0.0.1:$pport" \
        -ex 'break *0x400000082' -ex 'c' -ex 'p $rbx' -ex 'c' </dev/null \
        >"$out/$name-parent.log" 2>&1 || : ) &
    gparent=$!
    i=0
    while [ "$(grep -c 'vdebug: listening' "$out/$name.err" 2>/dev/null || true)" -lt 2 ]; do
        i=$((i + 1))
        if [ "$i" -gt 100 ] || ! kill -0 "$pid" 2>/dev/null; then break; fi
        sleep 0.1
    done
    cport=$(grep -o '127.0.0.1:[0-9]*' "$out/$name.err" | sed 's/.*://' | grep -vx "$pport" | head -1)
    if [ -z "$cport" ]; then
        echo "follow-fork: FAILED (the child did not serve a session of its own)"
        sed 's/^/    /' "$out/$name.err" | tail -n 10
        kill -9 "$pid" 2>/dev/null || :
        wait "$gparent" 2>/dev/null || :
        failed=1
    else
        timeout 120 "$gdb" -batch -nx -ex "target remote 127.0.0.1:$cport" \
            -ex 'break *0x400000082' -ex 'c' -ex 'p $rbx' -ex 'c' </dev/null \
            >"$out/$name-child.log" 2>&1 || :
        wait "$gparent" 2>/dev/null || :
        finish
        if values "$out/$name-parent.log" | grep -qx 0; then
            echo "follow-fork: FAILED (the parent's fork result was 0)"
            sed 's/^/    /' "$out/$name-parent.log" | tail -n 20
            failed=1
        elif ! values "$out/$name-child.log" | grep -qx 0; then
            echo "follow-fork: FAILED (the child's fork result was not 0)"
            sed 's/^/    /' "$out/$name-child.log" | tail -n 20
            failed=1
        else
            ok=1
            grep -qF '[Inferior 1 (Remote target) exited normally]' "$out/$name-parent.log" || ok=0
            grep -qF '[Inferior 1 (Remote target) exited with code 03]' "$out/$name-child.log" || ok=0
            if [ "$ok" = 1 ]; then
                echo "follow-fork: ok"
            else
                echo "follow-fork: FAILED (parent exit normal / child exit 03 not both seen)"
                sed 's/^/  parent /' "$out/$name-parent.log" | tail -n 20
                sed 's/^/  child  /' "$out/$name-child.log" | tail -n 20
                failed=1
            fi
        fi
    fi
fi

if [ -n "$lldb" ] && start lldb-step --root "$rootfs" /bin/busybox echo vdebug-ok; then
    with_lldb -o "register read rip" -o "si" -o "register read rip" -o "si" -o "register read rip" -o "c"
    if ! rips_move "$out/lldb-step.log" || [ "$(cat "$out/lldb-step.out")" != vdebug-ok ]; then
        echo "lldb-step: FAILED (rip did not move on each step, or the output is not the native one)"
        sed 's/^/    /' "$out/lldb-step.log" | tail -n 30
        failed=1
    else
        expect lldb-step "the exit" 'exited with status = 0' || :
    fi
fi

exit "$failed"
