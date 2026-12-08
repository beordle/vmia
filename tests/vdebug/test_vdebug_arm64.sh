#!/bin/sh
set -eu

if [ "$#" -lt 2 ]; then
    echo "usage: sh tests/vdebug/test_vdebug_arm64.sh BUILD_DIR ALPINE_ROOTFS" >&2
    exit 2
fi

BUILD_DIR=$1
ROOTFS=$2
ELFRUN="$BUILD_DIR/elfrun"
PORT1=23461
PORT2=23462

TMP=$(mktemp -d /tmp/vdebug-arm64-test.XXXXXX)
trap 'rm -rf "$TMP"' EXIT

echo "=== Test 1: attach, exact single-step, software breakpoint, continue to exit 0 ==="
LOG1="$TMP/run1.log"
ELFRUN_GDB="$PORT1" "$ELFRUN" run --rootfs "$ROOTFS" /bin/echo vdebug-arm64-ok >"$LOG1" 2>&1 &
PID1=$!
for _ in $(seq 1 50); do
    grep -q "vdebug: listening" "$LOG1" 2>/dev/null && break
    sleep 0.1
done
OUT1="$TMP/lldb1.out"
lldb -b \
    -o "gdb-remote 127.0.0.1:$PORT1" \
    -o "register read pc" \
    -o "si" \
    -o "register read pc" \
    -o "si" \
    -o "register read pc" \
    -o "br set -a \`\$pc + 8\`" \
    -o "c" \
    -o "register read pc" \
    -o "c" \
    -o "quit" >"$OUT1" 2>&1
wait "$PID1"
grep -q "stop reason = instruction step into" "$OUT1"
grep -q "stop reason = breakpoint 1.1" "$OUT1"
grep -q "exited with status = 0" "$OUT1"
grep -q "vdebug-arm64-ok" "$LOG1"
python3 - "$OUT1" <<'PY'
import re, sys
txt = open(sys.argv[1]).read()
pcs = [int(m, 16) for m in re.findall(r'^\s*pc = (0x[0-9a-f]+)', txt, re.M)]
assert len(pcs) >= 4, f"expected >=4 pc reads, got {pcs}"
assert pcs[1] == pcs[0] + 4, f"si #1 not +4: {hex(pcs[0])} -> {hex(pcs[1])}"
assert pcs[2] == pcs[1] + 4, f"si #2 not +4: {hex(pcs[1])} -> {hex(pcs[2])}"
assert pcs[3] == pcs[2] + 8, f"bp not +8: {hex(pcs[2])} -> {hex(pcs[3])}"
print(f"TEST1_OK pcs={[hex(x) for x in pcs]}")
PY

echo "=== Test 2: live SIGSEGV crash capture in lldb ==="
CRASH_ELF="$TMP/crash_arm64"
python3 - "$CRASH_ELF" <<'PY'
import struct, sys
# Minimal static AArch64 ELF:
# 0x400078: mov x0, #0x42   (0xd2800840)
# 0x40007c: mov x1, #0x0    (0xd2800001)
# 0x400080: ldr x2, [x1]    (0xf9400022)  <-- triggers SIGSEGV!
# 0x400084: brk #0          (0xd4200000)
code = struct.pack('<4I', 0xd2800840, 0xd2800001, 0xf9400022, 0xd4200000)
base = 0x400000
ehdr_sz = 64
phdr_sz = 56
entry = base + ehdr_sz + phdr_sz
filesz = ehdr_sz + phdr_sz + len(code)
ehdr = struct.pack('<16sHHIQQQIHHHHHH',
    b'\x7fELF\x02\x01\x01' + b'\x00'*9,
    2, 183, 1, entry, ehdr_sz, 0, 0, ehdr_sz, phdr_sz, 1, 0, 0, 0)
phdr = struct.pack('<IIQQQQQQ',
    1, 5, 0, base, base, filesz, filesz, 0x1000)
with open(sys.argv[1], 'wb') as f:
    f.write(ehdr + phdr + code)
PY
chmod +x "$CRASH_ELF"

LOG2="$TMP/run2.log"
ELFRUN_GDB="$PORT2" "$ELFRUN" run --bind-ro "$TMP" /vdebug --rootfs "$ROOTFS" /vdebug/crash_arm64 >"$LOG2" 2>&1 &
PID2=$!
for _ in $(seq 1 50); do
    grep -q "vdebug: listening" "$LOG2" 2>/dev/null && break
    sleep 0.1
done
OUT2="$TMP/lldb2.out"
lldb -b \
    -o "gdb-remote 127.0.0.1:$PORT2" \
    -o "c" \
    -k "register read pc x0 x1" \
    -k "disassemble --pc --count 1" \
    -k "process kill" \
    -k "quit" </dev/null >"$OUT2" 2>&1
wait "$PID2" || true
grep -q "stop reason = signal SIGSEGV" "$OUT2"
grep -q "pc = 0x0000000000400080" "$OUT2"
grep -q "x0 = 0x0000000000000042" "$OUT2"
echo "TEST2_OK (caught SIGSEGV at 0x400080 with x0=0x42)"
echo "ALL_VDEBUG_ARM64_TESTS_PASSED"
