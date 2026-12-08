#!/bin/sh
set -eu

if [ "$#" -lt 2 ]; then
    echo "usage: sh tests/vdebug/test_vdebug_x86_64.sh ROSETTA_ELFRUN ALPINE_X64_ROOTFS" >&2
    exit 2
fi

ELFRUN=$1
ROOTFS=$2
PORT1=23471
PORT2=23472

TMP=$(mktemp -d /tmp/vdebug-x64-test.XXXXXX)
trap 'rm -rf "$TMP"' EXIT

echo "=== x86_64 Test 1: attach, disassemble, single-step, software breakpoint, continue ==="
LOG1="$TMP/run1.log"
ELFRUN_GDB="$PORT1" "$ELFRUN" run --rootfs "$ROOTFS" /bin/echo vdebug-x64-ok >"$LOG1" 2>&1 &
PID1=$!
for _ in $(seq 1 60); do
    grep -q "vdebug: listening" "$LOG1" 2>/dev/null && break
    sleep 0.1
done
OUT1="$TMP/lldb1.out"
lldb -b \
    -o "gdb-remote 127.0.0.1:$PORT1" \
    -o "disassemble --pc --count 5" \
    -o "register read rip rsp" \
    -o "si" \
    -o "register read rip" \
    -o "si" \
    -o "register read rip" \
    -o "c" \
    -o "quit" </dev/null >"$OUT1" 2>&1
wait "$PID1" || true
cat "$OUT1"
grep -q "stop reason = instruction step into" "$OUT1"
grep -q "vdebug-x64-ok" "$LOG1"
python3 - "$OUT1" <<'PY'
import re, sys
txt = open(sys.argv[1]).read()
rips = [int(m, 16) for m in re.findall(r'^\s*rip = (0x[0-9a-f]+)', txt, re.M)]
assert len(rips) >= 3, f"expected >=3 rip reads, got {rips}"
assert rips[1] != rips[0] and rips[2] != rips[1], f"rip did not advance: {rips}"
print(f"X64_TEST1_OK rips={[hex(x) for x in rips]}")
PY

echo "=== x86_64 Test 2: breakpoint + live SIGSEGV crash capture ==="
CRASH_ELF="$TMP/crash_x64"
python3 - "$CRASH_ELF" <<'PY'
import struct, sys
# Minimal static x86_64 ELF at 0x400000000:
# 0x400000078: mov eax, 0x42        (b8 42 00 00 00)  [5 bytes]
# 0x40000007d: xor ebx, ebx         (31 db)           [2 bytes]
# 0x40000007f: mov rcx, [rbx]       (48 8b 0b)        [3 bytes] <-- SIGSEGV!
# 0x400000082: ud2                  (0f 0b)           [2 bytes]
code = bytes([0xb8, 0x42, 0x00, 0x00, 0x00, 0x31, 0xdb, 0x48, 0x8b, 0x0b, 0x0f, 0x0b])
base = 0x400000000
ehdr_sz = 64
phdr_sz = 56
entry = base + ehdr_sz + phdr_sz
filesz = ehdr_sz + phdr_sz + len(code)
ehdr = struct.pack('<16sHHIQQQIHHHHHH',
    b'\x7fELF\x02\x01\x01' + b'\x00'*9,
    2, 62, 1, entry, ehdr_sz, 0, 0, ehdr_sz, phdr_sz, 1, 0, 0, 0)
phdr = struct.pack('<IIQQQQQQ',
    1, 5, 0, base, base, filesz, filesz, 0x1000)
with open(sys.argv[1], 'wb') as f:
    f.write(ehdr + phdr + code)
PY
chmod +x "$CRASH_ELF"

LOG2="$TMP/run2.log"
ELFRUN_GDB="$PORT2" "$ELFRUN" run --bind-ro "$TMP" /vdebug --rootfs "$ROOTFS" /vdebug/crash_x64 >"$LOG2" 2>&1 &
PID2=$!
for _ in $(seq 1 60); do
    grep -q "vdebug: listening" "$LOG2" 2>/dev/null && break
    sleep 0.1
done
OUT2="$TMP/lldb2.out"
lldb -b \
    -o "gdb-remote 127.0.0.1:$PORT2" \
    -o "br set -a 0x40000007d" \
    -o "c" \
    -o "register read rip rax" \
    -o "c" \
    -k "register read rip rax rbx" \
    -k "disassemble --pc --count 1" \
    -k "process kill" \
    -k "quit" </dev/null >"$OUT2" 2>&1
wait "$PID2" || true
cat "$OUT2"
grep -q "stop reason = breakpoint 1.1" "$OUT2"
grep -q "rip = 0x000000040000007d" "$OUT2"
grep -q "rax = 0x0000000000000042" "$OUT2"
grep -q "stop reason = signal SIGSEGV" "$OUT2"
grep -q "rip = 0x000000040000007f" "$OUT2"
echo "X64_TEST2_OK (breakpoint at 0x40000007d + SIGSEGV at 0x40000007f with rax=0x42)"
echo "ALL_VDEBUG_X86_64_TESTS_PASSED"
