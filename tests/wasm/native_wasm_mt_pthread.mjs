// End-to-end test for true multithreaded wasm32-vmia-musl (pthread_create, pthread_mutex,
// pthread_cond, _Thread_local, std::thread, std::mutex, std::condition_variable) on vmia-mt.wasm.
//
// Usage: node tests/wasm/native_wasm_mt_pthread.mjs VMIA_MT_WASM VMIA_ST_WASM MUSL_SDK_DIR OUT_DIR
import fs from 'node:fs';
import path from 'node:path';
import { execFileSync } from 'node:child_process';
import { Vmia } from '../../runtime/embed/js/vmia.mjs';

const [, , vmiaMtPath, vmiaStPath, sdkDir, outDir] = process.argv;
if (!vmiaMtPath || !vmiaStPath || !sdkDir || !outDir) {
  console.error('usage: node tests/wasm/native_wasm_mt_pthread.mjs VMIA_MT_WASM VMIA_ST_WASM MUSL_SDK_DIR OUT_DIR');
  process.exit(2);
}

const repoRoot = path.resolve(path.dirname(new URL(import.meta.url).pathname), '..', '..');
const vmiaCc = path.join(sdkDir, 'bin', 'wasm32-vmia-musl-cc');
const vmiaCxx = path.join(sdkDir, 'bin', 'wasm32-vmia-musl-c++');
const srcDir = path.join(outDir, 'src');
const rootDir = path.join(outDir, 'root');
fs.rmSync(outDir, { recursive: true, force: true });
fs.mkdirSync(srcDir, { recursive: true });
fs.mkdirSync(path.join(rootDir, 'bin'), { recursive: true });

// 1. C pthreads: 4 threads atomic + mutex + _Thread_local + producer/consumer pthread_cond
fs.writeFileSync(path.join(srcDir, 'test_pthread.c'), `
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdatomic.h>
#include <pthread.h>
#include <unistd.h>
#include <errno.h>
#include <sched.h>
#include <linux/futex.h>
#include <sys/syscall.h>

static _Atomic int g_atomic_sum = 0;
static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;
static int g_mutex_sum = 0;
static _Thread_local int g_tls_id = -1;

static void *worker_fn(void *arg) {
    int id = (int)(intptr_t)arg;
    g_tls_id = id * 100 + 7;
    for (int i = 0; i < 50000; ++i) {
        atomic_fetch_add_explicit(&g_atomic_sum, 1, memory_order_relaxed);
    }
    for (int i = 0; i < 10000; ++i) {
        pthread_mutex_lock(&g_mtx);
        g_mutex_sum += 1;
        pthread_mutex_unlock(&g_mtx);
    }
    if (g_tls_id != id * 100 + 7) return (void *)(intptr_t)-1;
    return (void *)(intptr_t)(id * 10 + 1);
}

// Producer-consumer with pthread_cond_t
static pthread_mutex_t g_pc_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_pc_not_empty = PTHREAD_COND_INITIALIZER;
static pthread_cond_t g_pc_not_full = PTHREAD_COND_INITIALIZER;
static int g_ring[16];
static int g_head = 0, g_tail = 0, g_cnt = 0;

static void *producer_fn(void *arg) {
    int n = (int)(intptr_t)arg;
    for (int i = 1; i <= n; ++i) {
        pthread_mutex_lock(&g_pc_mtx);
        while (g_cnt == 16) pthread_cond_wait(&g_pc_not_full, &g_pc_mtx);
        g_ring[g_tail] = i;
        g_tail = (g_tail + 1) & 15;
        g_cnt++;
        pthread_cond_signal(&g_pc_not_empty);
        pthread_mutex_unlock(&g_pc_mtx);
    }
    return NULL;
}

// pthread_cond_broadcast to several waiters: musl wakes the first and each woken waiter hands the
// next one to the mutex with FUTEX_REQUEUE, so a requeue the futex does not honour leaves a waiter
// asleep for good.
#define BCAST_WAITERS 3
#define BCAST_ROUNDS 300
static pthread_mutex_t g_bc_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_bc_cond = PTHREAD_COND_INITIALIZER;
static int g_bc_round = 0, g_bc_waiting = 0, g_bc_woken = 0;

static void *bcast_fn(void *arg) {
    (void)arg;
    pthread_mutex_lock(&g_bc_mtx);
    for (int r = 1; r <= BCAST_ROUNDS; ++r) {
        ++g_bc_waiting;
        while (g_bc_round < r) pthread_cond_wait(&g_bc_cond, &g_bc_mtx);
        ++g_bc_woken;
    }
    pthread_mutex_unlock(&g_bc_mtx);
    return NULL;
}

static long raw_futex(volatile int *uaddr, int op, int val, long val2, volatile int *uaddr2, int val3) {
    return syscall(SYS_futex, uaddr, op, val, val2, uaddr2, val3);
}

// The requeueing and waking operations on words nobody waits on: their results and their effect on
// the second word, as Linux gives them.
static void *raw_ops_fn(void *arg) {
    int *res = arg;
    static volatile int w1 = 7, w2 = 3;
    res[0] = raw_futex(&w1, FUTEX_CMP_REQUEUE | FUTEX_PRIVATE_FLAG, 1, 1, &w2, 6) == -1 ? errno : 0;
    res[1] = (int)raw_futex(&w1, FUTEX_CMP_REQUEUE | FUTEX_PRIVATE_FLAG, 1, 1, &w2, 7);
    res[2] = (int)raw_futex(&w1, FUTEX_REQUEUE | FUTEX_PRIVATE_FLAG, 1, 1, &w2, 0);
    res[3] = (int)raw_futex(&w1, FUTEX_WAKE_OP | FUTEX_PRIVATE_FLAG, 1, 1, &w2,
                            FUTEX_OP(FUTEX_OP_ADD, 5, FUTEX_OP_CMP_EQ, 3));
    res[4] = w2;
    res[5] = (int)raw_futex(&w1, FUTEX_WAKE_OP | FUTEX_PRIVATE_FLAG, 1, 1, &w2,
                            FUTEX_OP(FUTEX_OP_OR | FUTEX_OP_OPARG_SHIFT, 4, FUTEX_OP_CMP_GT, 100));
    res[6] = w2;
    return NULL;
}

static int run_bcast(void) {
    pthread_t th[BCAST_WAITERS];
    for (int i = 0; i < BCAST_WAITERS; ++i)
        if (pthread_create(&th[i], NULL, bcast_fn, NULL) != 0) return 10;
    for (int r = 1; r <= BCAST_ROUNDS; ++r) {
        pthread_mutex_lock(&g_bc_mtx);
        // Every waiter of this round is on the condition variable once it gave the mutex up.
        while (g_bc_waiting < r * BCAST_WAITERS) {
            pthread_mutex_unlock(&g_bc_mtx);
            sched_yield();
            pthread_mutex_lock(&g_bc_mtx);
        }
        g_bc_round = r;
        pthread_cond_broadcast(&g_bc_cond);
        pthread_mutex_unlock(&g_bc_mtx);
    }
    for (int i = 0; i < BCAST_WAITERS; ++i) pthread_join(th[i], NULL);
    if (g_bc_woken != BCAST_WAITERS * BCAST_ROUNDS) { printf("BAD_BCAST:%d\\n", g_bc_woken); return 11; }

    int res[7] = {0};
    pthread_t raw;
    if (pthread_create(&raw, NULL, raw_ops_fn, res) != 0) return 12;
    pthread_join(raw, NULL);
    printf("COND_BCAST_OK:%d;%d,%d,%d,%d,%d,%d,%d\\n", g_bc_woken, res[0] == EAGAIN, res[1], res[2], res[3],
           res[4], res[5], res[6]);
    return 0;
}

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "all";
    if (strcmp(mode, "bcast") == 0) return run_bcast();
    if (strcmp(mode, "fallback") == 0) {
        pthread_t th;
        int rc = pthread_create(&th, NULL, worker_fn, (void *)1);
        if (rc == 0) {
            void *rv = NULL;
            if (pthread_join(th, &rv) != 0 || (int)(intptr_t)rv != 11) return 1;
            printf("ST_FALLBACK:1\\n");
            return 0;
        }
        printf("ST_FALLBACK:1\\n");
        return 0;
    }

    // 4-thread atomic + mutex + TLS + join return value
    pthread_t th[4];
    for (int i = 0; i < 4; ++i) {
        int rc = pthread_create(&th[i], NULL, worker_fn, (void *)(intptr_t)(i + 1));
        if (rc != 0) { printf("CREATE_FAIL:%d\\n", rc); return 2; }
    }
    int ret_sum = 0;
    for (int i = 0; i < 4; ++i) {
        void *rv = NULL;
        int rc = pthread_join(th[i], &rv);
        if (rc != 0) return 3;
        ret_sum += (int)(intptr_t)rv;
    }
    // 11 + 21 + 31 + 41 = 104
    if (g_atomic_sum != 200000 || g_mutex_sum != 40000 || ret_sum != 104) {
        printf("BAD_SUM:%d,%d,%d\\n", (int)g_atomic_sum, g_mutex_sum, ret_sum);
        return 4;
    }

    // Producer-consumer condvar test: sum(1..500) = 125250
    pthread_t prod;
    if (pthread_create(&prod, NULL, producer_fn, (void *)(intptr_t)500) != 0) return 5;
    long pc_sum = 0;
    for (int i = 0; i < 500; ++i) {
        pthread_mutex_lock(&g_pc_mtx);
        while (g_cnt == 0) pthread_cond_wait(&g_pc_not_empty, &g_pc_mtx);
        pc_sum += g_ring[g_head];
        g_head = (g_head + 1) & 15;
        g_cnt--;
        pthread_cond_signal(&g_pc_not_full);
        pthread_mutex_unlock(&g_pc_mtx);
    }
    pthread_join(prod, NULL);
    if (pc_sum != 125250) { printf("BAD_PC:%ld\\n", pc_sum); return 6; }

    printf("PTHREAD_MT_OK:%d,%d,%d,%ld\\n", (int)g_atomic_sum, g_mutex_sum, ret_sum, pc_sum);
    return 0;
}
`);

// 2. C++17 std::thread + std::mutex + std::condition_variable + std::atomic + EH inside threads
fs.writeFileSync(path.join(srcDir, 'test_cpp_mt.cpp'), `
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

static thread_local int t_val = 0;

int main() {
    std::atomic<int> total{0};
    std::mutex mtx;
    int guarded = 0;
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i) {
        threads.emplace_back([&, i]() {
            t_val = i + 10;
            for (int k = 0; k < 10000; ++k) total.fetch_add(1, std::memory_order_relaxed);
            int caught = 0;
            try {
                throw std::runtime_error("thr_err");
            } catch (const std::runtime_error &) {
                caught = 1;
            }
            std::lock_guard<std::mutex> lk(mtx);
            guarded += t_val + caught;
        });
    }
    for (auto &t : threads) t.join();
    // guarded = (10+1) + (11+1) + (12+1) + (13+1) = 50
    std::printf("CPP_MT_OK:%d,%d\\n", total.load(), guarded);
    return (total.load() == 40000 && guarded == 50) ? 0 : 1;
}
`);

const binC = path.join(rootDir, 'bin', 'test_pthread');
const binCpp = path.join(rootDir, 'bin', 'test_cpp_mt');
execFileSync(vmiaCc, ['-O2', '-pthread', path.join(srcDir, 'test_pthread.c'), '-o', binC], { stdio: 'inherit' });
execFileSync(vmiaCxx, ['-O2', '-std=c++17', '-pthread', path.join(srcDir, 'test_cpp_mt.cpp'), '-o', binCpp], { stdio: 'inherit' });

const packPath = path.join(outDir, 'root.pack');
execFileSync('python3', [path.join(repoRoot, 'runtime', 'tools', 'pack_rootfs.py'), rootDir, packPath], { stdio: 'inherit' });

const mtWasm = fs.readFileSync(vmiaMtPath);
const stWasm = fs.readFileSync(vmiaStPath);
const packBytes = fs.readFileSync(packPath);
const dec = new TextDecoder();

async function runCase(label, wasmBytes, prog, args, expected) {
  let out = '', err = '', memory = null;
  const vm = await Vmia.load(wasmBytes, {
    stdout: b => { out += dec.decode(b, { stream: true }); memory = vm.programMemory; },
    stderr: b => { err += dec.decode(b, { stream: true }); },
  });
  vm.image('root', packBytes);
  const st = await vm.run(['run', '--root', 'root', prog, ...args]);
  if (st !== 0 || !out.includes(expected)) {
    console.error(`FAIL ${label} status=${st} stdout=${JSON.stringify(out)} stderr=${JSON.stringify(err)}`);
    process.exit(1);
  }
  return memory;
}

const linked = await runCase('c_pthread_mt', mtWasm, '/bin/test_pthread', [], 'PTHREAD_MT_OK:200000,40000,104,125250');
if (!(linked.bytes > 0 && linked.bytes <= linked.limit && linked.limit === 268435456)) { // the SDK links with --max-memory=268435456
  console.error(`FAIL c_pthread_mt programMemory=${JSON.stringify(linked)}`);
  process.exit(1);
}
await runCase('c_cond_broadcast_mt', mtWasm, '/bin/test_pthread', ['bcast'], 'COND_BCAST_OK:900;1,0,0,0,8,0,24');
await runCase('cpp_std_thread_mt', mtWasm, '/bin/test_cpp_mt', [], 'CPP_MT_OK:40000,50');
await runCase('st_vmia_fallback', stWasm, '/bin/test_pthread', ['fallback'], 'ST_FALLBACK:1');

console.log('wasm: native wasm32 multithreaded pthread + std::thread on vmia-mt.wasm (4 cases locked) ok');
