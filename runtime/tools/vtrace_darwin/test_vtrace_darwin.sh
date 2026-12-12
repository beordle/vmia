#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
TMPDIR_TEST="$(mktemp -d)"
trap 'rm -rf "$TMPDIR_TEST"' EXIT

BIN="$TMPDIR_TEST/vtrace_darwin"
bash "$ROOT/runtime/tools/vtrace_darwin/build.sh" "$BIN"

echo "[1/6] Trace SIP-protected /bin/echo..."
TRACE_LOG="$TMPDIR_TEST/echo.trace"
STDOUT_LOG="$TMPDIR_TEST/echo.out"
"$BIN" /bin/echo hello-vtrace >"$STDOUT_LOG" 2>"$TRACE_LOG"
grep -qx "hello-vtrace" "$STDOUT_LOG"
grep -q 'write_nocancel(1, "hello-vtrace\\n", 13) = 13' "$TRACE_LOG"
grep -q '+++ exited with 0 +++' "$TRACE_LOG"

echo "[2/6] Run SIP-protected /bin/ls and /usr/bin/uname..."
"$BIN" -q /bin/ls /tmp >/dev/null
UNAME_OUT="$("$BIN" -q /usr/bin/uname -s)"
test "$UNAME_OUT" = "Darwin"

echo "[3/6] Remote LLDB debug (--gdb) on SIP-protected /bin/echo..."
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

echo "[4/6] Attribute pthread and posix_spawn writes to two concurrent sessions..."
PROBE="$TMPDIR_TEST/write_probe"
"${CC:-clang}" -Wall -Wextra -Werror -x c - -o "$PROBE" <<'C'
#include <fcntl.h>
#include <pthread.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static void *write_file(void *opaque) {
    char **args = opaque;
    int dir = open(".", O_RDONLY | O_DIRECTORY);
    if (dir < 0) return NULL;
    int fd = openat(dir, args[1], O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) {
        close(dir);
        return NULL;
    }
    size_t size = strlen(args[4]);
    ssize_t written = write(fd, args[4], size);
    int close_error = close(fd);
    int rename_error = renameat(dir, args[1], dir, args[2]);
    if (close(dir) || close_error || written != (ssize_t)size || rename_error) return NULL;
    return args;
}

int main(int argc, char **argv) {
    if (argc != 5) return 2;
    close(3);
    pthread_t thread;
    void *result;
    if (pthread_create(&thread, NULL, write_file, argv) ||
        pthread_join(thread, &result) || result != argv) return 3;

    pid_t child;
    char *args[] = {"/bin/cp", argv[2], argv[3], NULL};
    if (posix_spawn(&child, args[0], NULL, NULL, args, environ)) return 4;
    int status;
    return waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status);
}
C
python3 - "$TMPDIR_TEST" <<'PYTEST'
import json
import subprocess
import sys
from pathlib import Path

root = Path(sys.argv[1]).resolve()
audit = root / "writes.jsonl"
sessions = {}
for label in ("a", "b"):
    stage = root / f'{label}-"staging"'
    parent = root / f"{label}-parent"
    child = root / f"{label}-child"
    contents = f"PRIVATE_WRITE_BUFFER_{label}"
    proc = subprocess.Popen([root / "vtrace_darwin", "--session", label, "--audit-log", audit,
                             root / "write_probe", stage.name, parent.name, child.name, contents], cwd=root)
    sessions[label] = proc, stage, parent, child, contents

try:
    for proc, *_ in sessions.values():
        assert proc.wait(timeout=10) == 0, "write probe failed"
finally:
    for proc, *_ in sessions.values():
        if proc.poll() is None:
            proc.kill()
            proc.wait()

raw = audit.read_text()
events = [json.loads(line) for line in raw.splitlines()]
assert {event["session"] for event in events} == set(sessions)
for label, (proc, stage, parent, child, contents) in sessions.items():
    assert child.read_text() == parent.read_text() == contents
    assert contents not in raw
    own = [event for event in events if event["session"] == label]
    assert all(event["path"] in map(str, (stage, parent, child)) for event in own)
    assert any(event["op"] == "open_create" and event["path"] == str(stage) for event in own)
    write = next(event for event in own if event["op"] == "write" and event["path"] == str(stage))
    rename = next(event for event in own if event["op"] == "rename" and event["path"] == str(stage))
    copy = next(event for event in own if event["op"] == "write" and event["path"] == str(child))
    assert write["pid"] == rename["pid"] == proc.pid
    assert rename["destination"] == str(parent)
    assert copy["ppid"] == proc.pid and copy["pid"] != proc.pid
    assert write["bytes"] == copy["bytes"] == len(contents)
PYTEST

echo "[5/6] Run macOS /bin/echo on the Apple Hypervisor..."
HV_SUPPORT="$(sysctl -n kern.hv_support)"
if [[ "$HV_SUPPORT" == 1 ]]; then
    "$BIN" --engine hv --record "$TMPDIR_TEST/echo.vmtrace" /bin/echo hello-hv >"$TMPDIR_TEST/hv.out" 2>"$TMPDIR_TEST/hv.trace"
    grep -qx "hello-hv" "$TMPDIR_TEST/hv.out"
    test "$(head -c 8 "$TMPDIR_TEST/echo.vmtrace")" = VMTRACE1
    grep -q '+++ exited with 0 +++' "$TMPDIR_TEST/hv.trace"

    # getpid ignores x0, so we can exercise a register value that resembles an SMCCC function ID.
    HVC_PROBE="$TMPDIR_TEST/hvc_probe"
    "${CC:-clang}" -Wall -Wextra -Werror -x c - -o "$HVC_PROBE" <<'C'
#include <stdint.h>
#include <sys/syscall.h>

static uint64_t get_pid_with_x0(uint64_t initial) {
    register uint64_t value __asm__("x0") = initial;
    register uint64_t number __asm__("x16") = SYS_getpid;
    __asm__ volatile("svc #0x80" : "+r"(value) : "r"(number) : "cc", "memory");
    return value;
}

int main(void) {
    return get_pid_with_x0(0x70c1d30000ULL) != get_pid_with_x0(0);
}
C
    "$BIN" --engine hv "$HVC_PROBE" >"$TMPDIR_TEST/hv-hvc.out" 2>"$TMPDIR_TEST/hv-hvc.trace"
    grep -q '+++ exited with 0 +++' "$TMPDIR_TEST/hv-hvc.trace"
else
    echo "macOS echo on HV: skipped (Hypervisor unavailable)"
fi

echo "[6/6] Exercise concurrent pthread creation, TLS, exit and join..."
PTHREAD_PROBE="$TMPDIR_TEST/pthread_probe"
"${CC:-clang}" -std=c11 -O2 -Wall -Wextra -Werror -x c - -o "$PTHREAD_PROBE" <<'C'
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>

enum { THREADS = 4, ROUNDS = 8 };

typedef struct {
    unsigned id;
    uint64_t expected;
} Work;

static _Atomic unsigned ready;
static _Atomic unsigned release;
static _Thread_local uint64_t local;

static void *run(void *argument) {
    Work *work = argument;
    assert(local == 0);
    local = work->expected;
    atomic_fetch_add_explicit(&ready, 1, memory_order_release);
    while (!atomic_load_explicit(&release, memory_order_acquire)) {}
    assert(local == work->expected);
    if (work->id & 1) pthread_exit(argument);
    return argument;
}

int main(void) {
    local = 0x1234;
    for (unsigned round = 0; round < ROUNDS; ++round) {
        pthread_t threads[THREADS];
        Work work[THREADS];
        atomic_store(&ready, 0);
        atomic_store(&release, 0);
        for (unsigned i = 0; i < THREADS; ++i) {
            work[i] = (Work){i, round * THREADS + i + 1};
            assert(pthread_create(&threads[i], NULL, run, &work[i]) == 0);
        }
        while (atomic_load_explicit(&ready, memory_order_acquire) != THREADS) {}
        atomic_store_explicit(&release, 1, memory_order_release);
        for (unsigned i = 0; i < THREADS; ++i) {
            void *result = NULL;
            assert(pthread_join(threads[i], &result) == 0);
            assert(result == &work[i]);
        }
    }
    assert(local == 0x1234);
    puts("pthread create, TLS, exit and join passed");
    return 0;
}
C
python3 - "$BIN" "$PTHREAD_PROBE" "$HV_SUPPORT" <<'PYTEST'
import subprocess
import sys

tracer, probe, hv_support = sys.argv[1:]
commands = {"native": [probe], "shadow": [tracer, "--engine", "shadow", probe]}
if hv_support == "1":
    commands["hv"] = [tracer, "--engine", "hv", probe]
else:
    print("pthreads on HV: skipped (Hypervisor unavailable)")

for engine, command in commands.items():
    try:
        result = subprocess.run(command, capture_output=True, text=True, timeout=20)
    except subprocess.TimeoutExpired as error:
        sys.stderr.buffer.write((error.stderr or b"")[-4096:])
        raise SystemExit(f"pthreads on {engine}: timed out") from error
    if result.returncode or result.stdout != "pthread create, TLS, exit and join passed\n":
        sys.stderr.write(result.stderr[-4096:])
        raise SystemExit(f"pthreads on {engine}: unexpected result {result.returncode}: {result.stdout!r}")
    print(f"pthreads on {engine}: passed")
PYTEST

if [[ $# -eq 1 ]]; then
    CODEX="$(command -v "$1")"
    mkdir -p "$TMPDIR_TEST/codex-home"
    CODEX_ENV=(env -i "PATH=/usr/bin:/bin" "CODEX_HOME=$TMPDIR_TEST/codex-home")
    EXPECTED="$("${CODEX_ENV[@]}" "$CODEX" --version)"
    ACTUAL="$("${CODEX_ENV[@]}" "$BIN" -q "$CODEX" --version)"
    test -n "$EXPECTED"
    test "$ACTUAL" = "$EXPECTED"
    echo "Codex version: $ACTUAL"
else
    echo "Codex version: skipped (pass the Codex CLI path to enable)"
fi

echo "ALL_VTRACE_DARWIN_TESTS_PASSED"
