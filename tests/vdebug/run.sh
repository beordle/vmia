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
#   fork              a shell forks and runs a program that exits 1: the child does not take the
#                     session (gdb sees the shell's exit 0, not the child's), the output is native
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

# gdb's commands against the server; its transcript is OUT/NAME.log.
with_gdb() { # gdb -ex arguments...
    timeout 120 "$gdb" -batch -nx -ex "target remote 127.0.0.1:$port" "$@" </dev/null >"$out/$name.log" 2>&1 || true
    wait "$pid" || true
}

with_lldb() { # lldb -o/-k arguments...
    timeout 120 "$lldb" -b -o "gdb-remote 127.0.0.1:$port" "$@" </dev/null >"$out/$name.log" 2>&1 || true
    wait "$pid" || true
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

mkdir -p "$out/bin"
# mov eax, 0x42; xor ebx, ebx; mov rcx, [rbx] (faults at 0x40000007f); ud2
program "$out/bin/crash" b84200000031db488b0b0f0b
# movabs rax, 0x1122334455667788; movq xmm0, rax; fld1; xor edi, edi;
# mov eax, 60 (at 0x40000008b); syscall: exit(rdi)
program "$out/bin/registers" 48b8887766554433221166480f6ec0d9e831ffb83c0000000f05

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
