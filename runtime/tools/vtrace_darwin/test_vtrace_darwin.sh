#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
TMPDIR_TEST="$(mktemp -d)"
trap 'rm -rf "$TMPDIR_TEST"' EXIT

BIN="$TMPDIR_TEST/vtrace_darwin"
bash "$ROOT/runtime/tools/vtrace_darwin/build.sh" "$BIN"

echo "[1/3] Trace SIP-protected /bin/echo..."
TRACE_LOG="$TMPDIR_TEST/echo.trace"
STDOUT_LOG="$TMPDIR_TEST/echo.out"
"$BIN" /bin/echo hello-vtrace >"$STDOUT_LOG" 2>"$TRACE_LOG"
grep -qx "hello-vtrace" "$STDOUT_LOG"
grep -q 'write_nocancel(1, "hello-vtrace\\n", 13) = 13' "$TRACE_LOG"
grep -q '+++ exited with 0 +++' "$TRACE_LOG"

echo "[2/3] Run SIP-protected /bin/ls and /usr/bin/uname..."
"$BIN" -q /bin/ls /tmp >/dev/null
UNAME_OUT="$("$BIN" -q /usr/bin/uname -s)"
test "$UNAME_OUT" = "Darwin"

echo "[3/3] Remote LLDB debug (--gdb) on SIP-protected /bin/echo..."
PORT=23491
GDB_OUT="$TMPDIR_TEST/gdb.out"
LLDB_OUT="$TMPDIR_TEST/lldb.out"
"$BIN" -q --gdb "$PORT" /bin/echo hello-lldb >"$GDB_OUT" 2>&1 &
PID=$!
sleep 0.5
lldb -b \
  -o "gdb-remote 127.0.0.1:$PORT" \
  -o "register read pc sp" \
  -o "si" \
  -o "b -a \`\$pc + 8\`" \
  -o "c" \
  -o "c" \
  -o "quit" </dev/null >"$LLDB_OUT" 2>&1
wait "$PID"
grep -q "stop reason = instruction step into" "$LLDB_OUT"
grep -q "stop reason = breakpoint 1.1" "$LLDB_OUT"
grep -q "exited with status = 0" "$LLDB_OUT"
grep -qx "hello-lldb" "$GDB_OUT"

echo "ALL_VTRACE_DARWIN_TESTS_PASSED"
