#!/bin/sh
# Self-contained regression suite for AArch64-on-Wasm (vmia-aarch64.wasm & vmia-aarch64-mt.wasm):
#   1. Dynamic Wasm AOT & interpreter (--debug aot=off): NEON, fork+COW, pipe, pthread+futex, fast syscall
#   2. Live snapshot (--snapshot-out / --snapshot-on-output) and restore (exact state continuation)
#   3. With --mt: 4-thread parallel M:N execution on vmia-aarch64-mt.wasm (nproc > 1), and threads
#      that map, protect and unmap memory beside others, and beside forks (tests/matrix/mm_churn.c;
#      refactor/34-wasm.md section 4.0.1), and a process with 1800 MiB written that forks beside a
#      second thread (tests/matrix/spawn_big.c)
#   Both: loops whose addresses are proved once (tests/linux/loop_memory.c), against the same program
#   built for this host, which prints the same.
#
# Usage:
#   sh tests/wasm/run_aarch64.sh [WASM_FILE] [--mt]

set -eu

repo=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
wasm=""
mt=0
for arg in "$@"; do
    case "$arg" in
    --mt) mt=1 ;;
    *) wasm="$arg" ;;
    esac
done

zig="${ZIG:-$(command -v zig 2>/dev/null || echo "$HOME/.local/bin/zig")}"
if ! [ -x "$zig" ]; then
    echo "tests/wasm/run_aarch64.sh: skipped (zig not found)" >&2
    exit 0
fi
if ! command -v node >/dev/null 2>&1; then
    echo "tests/wasm/run_aarch64.sh: skipped (node not found)" >&2
    exit 0
fi

tmp=$(mktemp -d "${TMPDIR:-/tmp}/vmia-a64-wasm-test.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

if [ -z "$wasm" ]; then
    if [ "$mt" -eq 1 ]; then
        VMIA_OBJECT_CACHE=off ZIG="$zig" sh "$repo/runtime/tools/build_wasm.sh" "$tmp/build" --mt --arch aarch64
        wasm="$tmp/build/vmia-aarch64-mt.wasm"
    else
        VMIA_OBJECT_CACHE=off ZIG="$zig" sh "$repo/runtime/tools/build_wasm.sh" "$tmp/build" --arch aarch64
        wasm="$tmp/build/vmia-aarch64.wasm"
    fi
fi

mkdir -p "$tmp/root/bin"

cat > "$tmp/smoke.c" << 'EOF'
#include <arm_neon.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static _Atomic int th_sum = 0;

static void *th_fn(void *arg) {
    int id = (int)(intptr_t)arg;
    int local = 0;
    for (int i = 0; i < 20000; ++i) local += 1;
    atomic_fetch_add(&th_sum, local + id);
    return NULL;
}

static int64_t neon_dot_check(void) {
    int16_t a[8] = {1, -2, 3, -4, 5, -6, 7, -8};
    int16_t b[8] = {8, 7, 6, 5, 4, 3, 2, 1};
    int16x8_t va = vld1q_s16(a);
    int16x8_t vb = vld1q_s16(b);
    int32x4_t acc = vdupq_n_s32(0);
    for (int i = 0; i < 1000; ++i) {
        acc = vmlal_s16(acc, vget_low_s16(va), vget_low_s16(vb));
        acc = vmlal_high_s16(acc, va, vb);
    }
    return vaddvq_s32(acc);
}

int main(void) {
    // 1. NEON widening multiply-accumulate (exercises IR_VEXTMUL + IR_VADD + IR_VSPLAT + ADDV)
    int64_t dot = neon_dot_check();
    // 1*8 - 2*7 + 3*6 - 4*5 + 5*4 - 6*3 + 7*2 - 8*1 = 8-14+18-20+20-18+14-8 = 0
    if (dot != 0) {
        fprintf(stderr, "NEON dot mismatch: %lld\n", (long long)dot);
        return 1;
    }

    // 2. Fast syscall (clock_gettime + getpid)
    struct timespec ts = {0};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0 || getpid() <= 0) return 2;

    // 3. fork + COW + pipe
    int pfd[2];
    if (pipe(pfd) != 0) return 3;
    volatile int cow_var = 42;
    pid_t pid = fork();
    if (pid < 0) return 4;
    if (pid == 0) {
        close(pfd[0]);
        cow_var = 99;
        int out = cow_var;
        if (write(pfd[1], &out, sizeof out) != (ssize_t)sizeof out) _exit(5);
        close(pfd[1]);
        _exit(0);
    }
    close(pfd[1]);
    int child_val = 0;
    if (read(pfd[0], &child_val, sizeof child_val) != (ssize_t)sizeof child_val) return 6;
    close(pfd[0]);
    int st = 0;
    if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) return 7;
    if (cow_var != 42 || child_val != 99) return 8;

    // 4. pthreads + futex
    pthread_t th[4];
    for (int i = 0; i < 4; ++i) pthread_create(&th[i], NULL, th_fn, (void *)(intptr_t)i);
    for (int i = 0; i < 4; ++i) pthread_join(th[i], NULL);
    if (atomic_load(&th_sum) != 80006) return 9;

    printf("AARCH64_WASM_SMOKE_OK dot=%lld cow=%d/%d th=%d\n",
           (long long)dot, cow_var, child_val, atomic_load(&th_sum));
    return 0;
}
EOF

cat > "$tmp/snap_test.c" << 'EOF'
#include <stdio.h>
int main(void) {
    volatile long sum = 0;
    for (int i = 1; i <= 5; ++i) {
        printf("tick %d sum=%ld\n", i, sum);
        fflush(stdout);
        for (int k = 0; k < 1500000; ++k) sum += (k ^ i) & 7;
    }
    printf("SNAP_DONE sum=%ld\n", sum);
    return 0;
}
EOF

cat > "$tmp/mt_test.c" << 'EOF'
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <unistd.h>

static _Atomic long total = 0;

static void *worker_fn(void *arg) {
    (void)arg;
    long local = 0;
    for (long i = 0; i < 100000; ++i) local += 1;
    atomic_fetch_add(&total, local);
    return NULL;
}

int main(void) {
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    pthread_t th[4];
    for (long i = 0; i < 4; ++i) pthread_create(&th[i], NULL, worker_fn, (void *)i);
    for (int i = 0; i < 4; ++i) pthread_join(th[i], NULL);
    printf("AARCH64_WASM_MT_OK ncpu=%ld sum=%ld threads=4\n", ncpu, atomic_load(&total));
    return (ncpu > 1 && atomic_load(&total) == 400000) ? 0 : 1;
}
EOF

"$zig" cc -target aarch64-linux-musl -static -O2 "$tmp/smoke.c" -o "$tmp/root/bin/smoke"
"$zig" cc -target aarch64-linux-musl -static -O2 "$tmp/snap_test.c" -o "$tmp/root/bin/snap_test"
"$zig" cc -target aarch64-linux-musl -static -O2 "$tmp/mt_test.c" -o "$tmp/root/bin/mt_test"
"$zig" cc -target aarch64-linux-musl -static -O2 -Wall -Wextra -Werror -pthread "$repo/tests/matrix/mm_churn.c" \
    -o "$tmp/root/bin/mm_churn"
"$zig" cc -target aarch64-linux-musl -static -O2 -Wall -Wextra -Werror -pthread "$repo/tests/matrix/spawn_big.c" \
    -o "$tmp/root/bin/spawn_big"
"$zig" cc -target aarch64-linux-musl -static -O2 -Wall -Wextra -Werror -pthread "$repo/tests/wasm/replaced_chunks.c" \
    -o "$tmp/root/bin/replaced_chunks"
"$zig" cc -target aarch64-linux-musl -static -O2 -Wall -Wextra -Werror -pthread "$repo/tests/wasm/killed_threads.c" \
    -o "$tmp/root/bin/killed_threads"
"$zig" cc -target aarch64-linux-musl -static -O2 -Wall -Wextra -Werror "$repo/tests/linux/loop_memory.c" \
    -o "$tmp/root/bin/loop_memory"
"$zig" cc -O2 -Wall -Wextra -Werror "$repo/tests/linux/loop_memory.c" -o "$tmp/loop_memory"

python3 -c "import sys; from pathlib import Path; sys.path.insert(0, '$repo/runtime/tools'); import pack_rootfs; pack_rootfs.pack_rootfs(Path('$tmp/root'), Path('$tmp/test.pack'), ['bin'])"

echo "=== AArch64-on-Wasm: loops over memory ==="
if "$tmp/loop_memory" >"$tmp/want-loops"; then
    for debug in aot=stats aot=check-loops; do
        node "$repo/runtime/embed/js/node.mjs" --wasm "$wasm" --image test="$tmp/test.pack" \
            run --root test --debug $debug /bin/loop_memory >"$tmp/got-loops" 2>/dev/null
        diff "$tmp/want-loops" "$tmp/got-loops"
    done
    echo "loops over memory ok"
else
    echo "loops over memory: skipped (the program does not run natively here)"
fi

if [ "$mt" -eq 1 ]; then
    echo "=== [1/3] AArch64-on-Wasm-MT smoke ==="
    out=$(node "$repo/runtime/embed/js/node.mjs" --wasm "$wasm" --image test="$tmp/test.pack" run --root test /bin/smoke)
    echo "$out"
    printf '%s\n' "$out" | grep -q '^AARCH64_WASM_SMOKE_OK dot=0 cow=42/99 th=80006$'

    echo "=== [2/3] AArch64-on-Wasm-MT 4-thread parallel M:N ==="
    out_mt=$(node "$repo/runtime/embed/js/node.mjs" --wasm "$wasm" --image test="$tmp/test.pack" run --root test /bin/mt_test)
    echo "$out_mt"
    printf '%s\n' "$out_mt" | grep -q '^AARCH64_WASM_MT_OK ncpu=[2-9].* sum=400000 threads=4$'

    echo "=== [3/3] AArch64-on-Wasm-MT: threads that map, protect and unmap memory ==="
    for args in "3 1" "4 0" "3 2" "3 3" "1 4" "3 4" "1 5" "3 5" "2 6"; do
        set -- $args
        out_churn=$(node "$repo/runtime/embed/js/node.mjs" --wasm "$wasm" --image test="$tmp/test.pack" run --root test /bin/mm_churn "$1" "$2")
        echo "$out_churn"
        test "$out_churn" = "MM_CHURN_OK $1"
    done
    # Three at once, for more threads than processors: what a thread reads through an address it has
    # looked up is safe also when it is stopped in between.
    for n in 1 2 3; do
        node "$repo/runtime/embed/js/node.mjs" --wasm "$wasm" --image test="$tmp/test.pack" run --root test /bin/mm_churn 4 7 \
            >"$tmp/beside_child.$n" 2>&1 &
    done
    wait
    cat "$tmp"/beside_child.?
    test "$(cat "$tmp"/beside_child.? | grep -c '^MM_CHURN_OK 4$')" = 3
    # Processes that end while other workers are busy with them, four instances at once and each three times: what a use of a
    # freed process does shows in about half the runs.
    for n in 1 2 3 4; do
        for again in 1 2 3; do
            timeout 60 node "$repo/runtime/embed/js/node.mjs" --wasm "$wasm" --image test="$tmp/test.pack" \
                run --root test /bin/killed_threads 60 4 || echo "status $?"
        done >"$tmp/killed_threads.$n" 2>&1 &
    done
    wait
    cat "$tmp"/killed_threads.?
    test "$(cat "$tmp"/killed_threads.? | grep -c '^KILLED_THREADS_OK 60$')" = 12
    # 1800 MiB written and a second thread, then forks: shared, not copied (tests/matrix/spawn_big.c).
    out_big=$(node "$repo/runtime/embed/js/node.mjs" --wasm "$wasm" --image test="$tmp/test.pack" run --root test /bin/spawn_big 1800 3 fork)
    echo "$out_big"
    test "$out_big" = "SPAWN_BIG_OK 1800 3"
    # Read-only chunks replaced by equal ones while others read them: used again (34-wasm.md 4.0.2).
    node "$repo/tests/wasm/replaced_chunks.mjs" "$wasm" "$tmp/test.pack" /bin/replaced_chunks
    echo "PASS: tests/wasm/run_aarch64.sh --mt"
    exit 0
fi

echo "=== [1/3] AArch64-on-Wasm AOT smoke ==="
out_aot=$(node "$repo/runtime/embed/js/node.mjs" --wasm "$wasm" --image test="$tmp/test.pack" run --root test --debug aot=stats /bin/smoke 2>&1)
echo "$out_aot"
printf '%s\n' "$out_aot" | grep -q '^AARCH64_WASM_SMOKE_OK dot=0 cow=42/99 th=80006$'

echo "=== [2/3] AArch64-on-Wasm interpreter (--debug aot=off) smoke ==="
out_int=$(node "$repo/runtime/embed/js/node.mjs" --wasm "$wasm" --image test="$tmp/test.pack" run --root test --debug aot=off /bin/smoke)
echo "$out_int"
printf '%s\n' "$out_int" | grep -q '^AARCH64_WASM_SMOKE_OK dot=0 cow=42/99 th=80006$'

echo "=== [3/3] AArch64-on-Wasm live snapshot + restore ==="
node "$repo/runtime/embed/js/node.mjs" --wasm "$wasm" --image test="$tmp/test.pack" \
    --snapshot-out "$tmp/a64.snap" --snapshot-on-output "tick 2" \
    run --root test /bin/snap_test
test -s "$tmp/a64.snap"
out_res=$(node "$repo/runtime/embed/js/node.mjs" --wasm "$wasm" --image test="$tmp/test.pack" \
    --snapshot "$tmp/a64.snap" restore --root test "$tmp/a64.snap")
echo "$out_res"
printf '%s\n' "$out_res" | grep -q '^SNAP_DONE sum=26250000$'

echo "PASS: tests/wasm/run_aarch64.sh"
