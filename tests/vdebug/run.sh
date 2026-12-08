#!/bin/sh
# The GDB/LLDB server of the Linux x86-64 worker (--debug gdb=PORT, engine/shadow/gdb_rsp.h;
# refactor/40-vdebug.md), driven by lldb as a user drives it. Part of check L.
#
#   sh tests/vdebug/run.sh WORKER ROOTFS OUT_DIR
#
#   WORKER  this build's Linux vmia
#   ROOTFS  an x86-64 Alpine root file system (VMIA_TEST_ROOTFS)
#
# 1. attach before the first instruction, step twice (rip moves on each time), continue: the
#    guest's output is the native one;
# 2. a breakpoint in a static program stops it with the registers it has there, and the fault
#    after it stops it with SIGSEGV at the faulting instruction.
#
# Needs lldb (LLDB, else lldb on PATH): exits 77 without it. GDB itself does not attach yet: the
# x86-64 target description lacks the x87 and SSE registers GDB requires (refactor/40-vdebug.md).
# Prints a line per case; exits 0 when all pass.
set -eu

if [ "$#" -ne 3 ]; then
    echo "usage: sh tests/vdebug/run.sh WORKER ROOTFS OUT_DIR" >&2
    exit 2
fi
worker=$1 rootfs=$2
mkdir -p "$3"
out=$(CDPATH= cd -- "$3" && pwd)
lldb=$(command -v "${LLDB:-lldb}" || true)
if [ -z "$lldb" ]; then
    echo "vdebug: skipped (no lldb; set LLDB)"
    exit 77
fi
export VMIA_HOME="$out/home"
failed=0

# A free port on 127.0.0.1.
free_port() {
    python3 -c 'import socket; s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])'
}

# Starts the guest NAME under the server and waits until it listens. Sets port and pid.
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
            return 1
        fi
        sleep 0.1
    done
}

# Runs lldb's commands against the server; its transcript is OUT/NAME.lldb.
attach() { # lldb-arguments...
    timeout 120 "$lldb" -b -o "gdb-remote 127.0.0.1:$port" "$@" </dev/null >"$out/$name.lldb" 2>&1 || true
    wait "$pid" || true
}

verdict() { # name condition-status detail
    if [ "$2" -eq 0 ]; then
        echo "$1: ok"
    else
        echo "$1: FAILED ($3)"
        sed 's/^/    /' "$out/$1.lldb" | tail -n 30
        failed=1
    fi
}

# 1. Steps from the first instruction.
if start step --root "$rootfs" /bin/busybox echo vdebug-ok; then
    attach -o "register read rip" -o "si" -o "register read rip" -o "si" -o "register read rip" -o "c"
    status=0
    python3 - "$out/step.lldb" <<'EOF' || status=1
import re, sys
rips = [int(v, 16) for v in re.findall(r'^\s*rip = (0x[0-9a-f]+)', open(sys.argv[1]).read(), re.M)]
sys.exit(0 if len(rips) == 3 and rips[0] != rips[1] != rips[2] else 1)
EOF
    grep -q 'stop reason = instruction step into' "$out/step.lldb" || status=1
    [ "$(cat "$out/step.out")" = vdebug-ok ] || status=1
    verdict step "$status" "rip did not move on each step, or the output is not the native one"
else
    failed=1
fi

# 2. A breakpoint, then a fault. The program (at 0x400000000, entry 0x400000078):
#   mov eax, 0x42; xor ebx, ebx; mov rcx, [rbx] (faults at 0x40000007f); ud2
python3 - "$out/crash" <<'EOF'
import struct, sys
code = bytes([0xb8, 0x42, 0x00, 0x00, 0x00, 0x31, 0xdb, 0x48, 0x8b, 0x0b, 0x0f, 0x0b])
base, ehdr, phdr = 0x400000000, 64, 56
size = ehdr + phdr + len(code)
header = struct.pack('<16sHHIQQQIHHHHHH', b'\x7fELF\x02\x01\x01' + b'\x00' * 9,
                     2, 62, 1, base + ehdr + phdr, ehdr, 0, 0, ehdr, phdr, 1, 0, 0, 0)
segment = struct.pack('<IIQQQQQQ', 1, 5, 0, base, base, size, size, 0x1000)
with open(sys.argv[1], 'wb') as f:
    f.write(header + segment + code)
EOF
chmod +x "$out/crash"
if start breakpoint-fault --root "$rootfs" -v "$out:/vdebug:ro" /vdebug/crash; then
    attach -o "br set -a 0x40000007d" -o "c" -o "register read rip rax" -o "c" \
        -k "register read rip" -k "process kill"
    status=0
    for line in 'stop reason = breakpoint 1.1' 'rip = 0x000000040000007d' 'rax = 0x0000000000000042' \
            'stop reason = signal SIGSEGV' 'rip = 0x000000040000007f'; do
        grep -q "$line" "$out/breakpoint-fault.lldb" || status=1
    done
    verdict breakpoint-fault "$status" "no stop at the breakpoint with rax 0x42, or none at the fault"
else
    failed=1
fi

exit "$failed"
