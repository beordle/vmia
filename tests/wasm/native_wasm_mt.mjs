#!/usr/bin/env node
// Verifies true multi-core M:N shared-memory pthreads for native wasm32 guests on vmia-mt.wasm.
// Spawns 3 worker threads (4 concurrent threads total) that synchronize on a pure atomic spin
// barrier (no loopFuel, no sched_yield) — impossible unless all 4 threads run in parallel on
// separate OS worker threads — and verifies bit-exact 64-bit parallel reduction.
//
// Usage: node tests/wasm/native_wasm_mt.mjs <path/to/vmia-mt.wasm>

import assert from 'node:assert/strict';
import {execFileSync} from 'node:child_process';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import {Vmia} from '../../runtime/embed/js/vmia.mjs';

const wasmPath = process.argv[2];
if (!wasmPath || !fs.existsSync(wasmPath)) {
  console.error('usage: node tests/wasm/native_wasm_mt.mjs <vmia-mt.wasm>');
  process.exit(2);
}

const zig = process.env.ZIG || 'zig';
const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'vmia-native-mt-'));
const rootDir = path.join(tmp, 'root');
fs.mkdirSync(path.join(rootDir, 'bin'), {recursive: true});

const guestC = path.join(tmp, 'mt_guest.c');
fs.writeFileSync(guestC, `
#include <stdint.h>

__attribute__((import_module("vmia"), import_name("syscall")))
extern int64_t vmia_syscall(int64_t nr, int64_t a0, int64_t a1, int64_t a2, int64_t a3, int64_t a4, int64_t a5);

static uint32_t g_arrived = 0;
static uint32_t g_done = 0;
static uint64_t g_total = 0;
static uint8_t g_stacks[3][65536] __attribute__((aligned(16)));
static uint8_t g_async[3][4096] __attribute__((aligned(16)));

static uint64_t work_chunk(uint32_t id) {
    uint64_t acc = 0x123456789abcdef0ull ^ ((uint64_t)id * 0x9e3779b97f4a7c15ull);
    for (uint32_t i = 0; i < 10000000u; ++i) {
        acc = (acc * 6364136223846793005ull) + 1442695040888963407ull + (uint64_t)i;
    }
    return acc;
}

static void worker_fn(uint32_t id) {
    __atomic_fetch_add(&g_arrived, 1, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&g_arrived, __ATOMIC_ACQUIRE) < 4u) {}
    uint64_t r = work_chunk(id);
    __atomic_fetch_add(&g_total, r, __ATOMIC_SEQ_CST);
    __atomic_fetch_add(&g_done, 1, __ATOMIC_SEQ_CST);
    vmia_syscall(93, 0, 0, 0, 0, 0, 0);
}

__attribute__((export_name("__vmia_thread_entry")))
void __vmia_thread_entry(uint32_t fn_ptr, uint32_t arg_ptr, uint32_t newtls) {
    (void)newtls;
    ((void (*)(uint32_t))(uintptr_t)fn_ptr)(arg_ptr);
}

static void write_str(const char *s) {
    uint32_t n = 0;
    while (s[n]) n++;
    vmia_syscall(64, 1, (int64_t)(uintptr_t)s, (int64_t)n, 0, 0, 0);
}

__attribute__((export_name("_start")))
void _start(void) {
    for (uint32_t i = 0; i < 3; ++i) {
        uint32_t sp = (uint32_t)(uintptr_t)(&g_stacks[i][sizeof(g_stacks[i]) - 16]);
        uint32_t fn = (uint32_t)(uintptr_t)worker_fn;
        uint32_t ab = (uint32_t)(uintptr_t)&g_async[i][0];
        int64_t tid = vmia_syscall(220, 0x00010000, sp, fn, i + 1, ab, 0);
        if (tid <= 0) { write_str("CLONE_FAIL\\n"); vmia_syscall(94, 1, 0, 0, 0, 0, 0); }
    }
    __atomic_fetch_add(&g_arrived, 1, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&g_arrived, __ATOMIC_ACQUIRE) < 4u) {}
    uint64_t r0 = work_chunk(0);
    __atomic_fetch_add(&g_total, r0, __ATOMIC_SEQ_CST);
    __atomic_fetch_add(&g_done, 1, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&g_done, __ATOMIC_ACQUIRE) < 4u) {}
    uint64_t expected = work_chunk(0) + work_chunk(1) + work_chunk(2) + work_chunk(3);
    if (__atomic_load_n(&g_total, __ATOMIC_ACQUIRE) == expected) {
        write_str("MT_NATIVE_WASM_4WAY_BARRIER_OK\\n");
        vmia_syscall(94, 0, 0, 0, 0, 0, 0);
    } else {
        write_str("CHECKSUM_MISMATCH\\n");
        vmia_syscall(94, 2, 0, 0, 0, 0, 0);
    }
}
`);

try {
  execFileSync(zig, [
    'cc', '-target', 'wasm32-freestanding', '-O2', '-nostdlib',
    '-matomics', '-mbulk-memory',
    '-Wl,--no-entry,--import-memory,--shared-memory,--max-memory=4194304',
    '-Wl,--export=__stack_pointer,--export=__vmia_thread_entry,--export=_start',
    guestC, '-o', path.join(rootDir, 'bin', 'mt_guest.wasm'),
  ], {stdio: 'inherit'});
  const packPath = path.join(tmp, 'rootfs.pack');
  execFileSync('python3', ['runtime/tools/pack_rootfs.py', rootDir, packPath], {stdio: 'inherit'});

  let out = '', err = '';
  const vmia = await Vmia.load(fs.readFileSync(wasmPath), {
    threads: true,
    workers: 4,
    stdout: b => { out += Buffer.from(b).toString(); },
    stderr: b => { err += Buffer.from(b).toString(); },
  });
  vmia.image('root', fs.readFileSync(packPath));
  const timer = setTimeout(() => {
    console.error('native_wasm_mt: TIMEOUT! out=', out, 'err=', err);
    process.exit(3);
  }, 15000);
  const rc = await vmia.run(['run', '--root', 'root', '/bin/mt_guest.wasm']);
  clearTimeout(timer);
  assert.equal(rc, 0, `expected exit 0, got ${rc}, stderr=${err}`);
  assert.equal(out.trim(), 'MT_NATIVE_WASM_4WAY_BARRIER_OK');
  console.log('native_wasm_mt: 4-thread true multi-core shared-memory spin-barrier + reduction ok');
} finally {
  fs.rmSync(tmp, {recursive: true, force: true});
}
