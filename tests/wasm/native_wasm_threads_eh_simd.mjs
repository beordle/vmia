// Comprehensive regression & stress suite for native WASM32 guests:
//   1. Per-thread WasmThread + KernelTask + O(1) waitqueue (poll + pipe + futex + nanosleep + join)
//   2. SYS_set_tid_address (musl __pthread_exit __thread_list_lock release) across 16 worker waves
//   3. Preemptive time-slice yielding on tight clock_gettime spin-wait loops (no worker starvation)
//   4. Wasm SIMD128 (0xfd / v128) live vector preservation across Asyncify UNWIND/REWIND (-msimd128 -O2)
//   5. Phase 4 Wasm EH try_table (0x1f) + Asyncify UNWIND/REWIND + real throw/catch branch depth
//   6. Legacy Wasm EH try/catch <tag> (0x06/0x07) blocking syscall INSIDE catch handler + local preservation
//
// Usage: node tests/wasm/native_wasm_threads_eh_simd.mjs <vmia.wasm> <zig> <tmp_dir>

import assert from 'node:assert/strict';
import {execFileSync} from 'node:child_process';
import {chmodSync, mkdirSync, readFileSync, rmSync, writeFileSync} from 'node:fs';
import {dirname, join, resolve} from 'node:path';
import {fileURLToPath} from 'node:url';
import {Vmia} from '../../runtime/embed/js/vmia.mjs';
import {
  instrumentNativeWasm, readVmiaMeta,
  VMIA_META_PRE_INSTRUMENTED, VMIA_META_SINGLE_THREADED, VMIA_META_HAS_LOOP_FUEL,
} from '../../runtime/embed/js/wasm_stream_instrument.mjs';

const [, , wasmPath, zigBin, tmpArg] = process.argv;
if (!wasmPath || !zigBin || !tmpArg) {
  console.error('usage: node tests/wasm/native_wasm_threads_eh_simd.mjs <vmia.wasm> <zig> <tmp_dir>');
  process.exit(2);
}

const repo = resolve(dirname(fileURLToPath(import.meta.url)), '../..');
const tmpDir = resolve(tmpArg);
const rootDir = join(tmpDir, 'rootfs');
rmSync(tmpDir, {recursive: true, force: true});
mkdirSync(join(rootDir, 'bin'), {recursive: true});

const COMMON_HEADER = `
#include <stdint.h>
#include <stddef.h>
__attribute__((import_module("vmia"), import_name("syscall")))
extern int64_t vmia_syscall(int64_t nr, int64_t a0, int64_t a1, int64_t a2, int64_t a3, int64_t a4, int64_t a5);

enum {
  NR_CLOSE = 57, NR_PIPE2 = 59, NR_READ = 63, NR_WRITE = 64, NR_PPOLL = 73,
  NR_EXIT = 93, NR_EXIT_GROUP = 94, NR_SET_TID_ADDRESS = 96, NR_FUTEX = 98,
  NR_NANOSLEEP = 101, NR_CLOCK_GETTIME = 113, NR_SCHED_YIELD = 124,
  NR_GETTID = 178, NR_CLONE = 220, NR_MMAP = 222,
  CLONE_THREAD = 0x00010000, CLONE_CHILD_CLEARTID = 0x00200000,
  FUTEX_WAIT = 0, FUTEX_WAKE = 1,
};

struct timespec64 { int64_t sec; int64_t nsec; };
struct pollfd { int32_t fd; int16_t events; int16_t revents; };

static uintptr_t g_tp = 0;
__attribute__((export_name("__vmia_get_tp"))) uint32_t __vmia_get_tp(void) { return (uint32_t)g_tp; }
__attribute__((export_name("__vmia_set_tp"))) void __vmia_set_tp(uint32_t tp) { g_tp = tp; }
__attribute__((export_name("__vmia_thread_entry")))
void __vmia_thread_entry(uint32_t fn_ptr, uint32_t arg_ptr, uint32_t newtls) {
  g_tp = newtls;
  int (*fn)(void *) = (int (*)(void *))(uintptr_t)fn_ptr;
  int rc = fn ? fn((void *)(uintptr_t)arg_ptr) : 0;
  vmia_syscall(NR_EXIT, rc, 0, 0, 0, 0, 0);
}

static void wstr(const char *s) {
  size_t n = 0; while (s[n]) ++n;
  vmia_syscall(NR_WRITE, 1, (int64_t)(uintptr_t)s, (int64_t)n, 0, 0, 0);
}
static void wu64(uint64_t v) {
  char b[24], o[24]; int i = 0;
  if (!v) b[i++] = '0';
  else while (v) { b[i++] = (char)('0' + v % 10); v /= 10; }
  for (int j = 0; j < i; ++j) o[j] = b[i - 1 - j];
  vmia_syscall(NR_WRITE, 1, (int64_t)(uintptr_t)o, i, 0, 0, 0);
}
static void sleep_ms(int ms) {
  struct timespec64 ts = { ms / 1000, (int64_t)(ms % 1000) * 1000000LL };
  vmia_syscall(NR_NANOSLEEP, (int64_t)(uintptr_t)&ts, 0, 0, 0, 0, 0);
}
static _Alignas(16) uint8_t g_stacks[32][32768];
static _Alignas(16) uint8_t g_async_bufs[32][32768];
static uint32_t g_next_slot = 0;

static int spawn_thread(int (*fn)(void *), void *arg, volatile uint32_t *ctid_out) {
  uint32_t slot = g_next_slot++ & 31u;
  uint8_t *st = g_stacks[slot];
  uint8_t *ab = g_async_bufs[slot];
  uint32_t *hdr = (uint32_t *)(uintptr_t)ab;
  for (int i = 0; i < 6; ++i) hdr[i] = 0;
  if (ctid_out) {
    *ctid_out = 1;
    hdr[5] = (uint32_t)(uintptr_t)ctid_out;
  }
  uintptr_t sp = ((uintptr_t)(st + 32768)) & ~(uintptr_t)15;
  int flags = CLONE_THREAD | (ctid_out ? CLONE_CHILD_CLEARTID : 0);
  return (int)vmia_syscall(NR_CLONE, flags, (int64_t)sp, (int64_t)(uintptr_t)fn, (int64_t)(uintptr_t)arg, (int64_t)(uintptr_t)ab, 0);
}
static void join_ctid(volatile uint32_t *ctid) {
  while (*ctid != 0) {
    uint32_t v = *ctid;
    if (v == 0) break;
    vmia_syscall(NR_FUTEX, (int64_t)(uintptr_t)ctid, FUTEX_WAIT, v, 0, 0, 0);
  }
}
`;

// Test 1: Multi-thread O(1) waitqueue (poll + pipe + futex + nanosleep + join)
const MT_O1_C = COMMON_HEADER + `
static int pfd[2];
static volatile uint32_t done_futex = 0;
static volatile uint32_t ctid1 = 0, ctid2 = 0;
static volatile int reader_tid = 0, writer_tid = 0;
static char got[32];

static int reader_fn(void *arg) {
  (void)arg;
  reader_tid = (int)vmia_syscall(NR_GETTID, 0, 0, 0, 0, 0, 0);
  struct pollfd p = { .fd = pfd[0], .events = 1 /* POLLIN */, .revents = 0 };
  struct timespec64 ts = { 5, 0 };
  int64_t rc = vmia_syscall(NR_PPOLL, (int64_t)(uintptr_t)&p, 1, (int64_t)(uintptr_t)&ts, 0, 0, 0);
  if (rc == 1 && (p.revents & 1)) {
    int64_t n = vmia_syscall(NR_READ, pfd[0], (int64_t)(uintptr_t)got, sizeof(got) - 1, 0, 0, 0);
    if (n > 0) got[n] = 0;
  }
  done_futex = 1;
  vmia_syscall(NR_FUTEX, (int64_t)(uintptr_t)&done_futex, FUTEX_WAKE, 1, 0, 0, 0);
  return 0;
}

static int writer_fn(void *arg) {
  (void)arg;
  writer_tid = (int)vmia_syscall(NR_GETTID, 0, 0, 0, 0, 0, 0);
  sleep_ms(30);
  const char *msg = "o1-wake-ok";
  vmia_syscall(NR_WRITE, pfd[1], (int64_t)(uintptr_t)msg, 10, 0, 0, 0);
  return 0;
}

void _start(void) {
  if (vmia_syscall(NR_PIPE2, (int64_t)(uintptr_t)pfd, 0, 0, 0, 0, 0) != 0) vmia_syscall(NR_EXIT_GROUP, 1, 0, 0, 0, 0, 0);
  int t1 = spawn_thread(reader_fn, 0, &ctid1);
  int t2 = spawn_thread(writer_fn, 0, &ctid2);
  if (t1 <= 0 || t2 <= 0) vmia_syscall(NR_EXIT_GROUP, 2, 0, 0, 0, 0, 0);
  while (done_futex == 0) {
    vmia_syscall(NR_FUTEX, (int64_t)(uintptr_t)&done_futex, FUTEX_WAIT, 0, 0, 0, 0);
  }
  join_ctid(&ctid1);
  join_ctid(&ctid2);
  wstr("got="); wstr(got); wstr(" t1="); wu64((uint64_t)reader_tid); wstr(" t2="); wu64((uint64_t)writer_tid); wstr("\\n");
  int ok = (reader_tid == t1 && writer_tid == t2 && t1 != t2 && got[0] == 'o' && got[9] == 'k');
  vmia_syscall(NR_EXIT_GROUP, ok ? 0 : 3, 0, 0, 0, 0, 0);
}
`;

// Test 2: SYS_set_tid_address release of global lock on thread exit (16 waves)
const MT_SET_TID_C = COMMON_HEADER + `
static volatile uint32_t tl_lock = 0;
static volatile uint32_t completed = 0;

static int worker_fn(void *arg) {
  (void)arg;
  sleep_ms(2);
  /* Simulate musl __pthread_exit: hold tl_lock, redirect clear_child_tid to &tl_lock, then SYS_exit(0). */
  vmia_syscall(NR_SET_TID_ADDRESS, (int64_t)(uintptr_t)&tl_lock, 0, 0, 0, 0, 0);
  completed++;
  return 0;
}

void _start(void) {
  for (int i = 0; i < 16; ++i) {
    tl_lock = 0x80000001u;
    int t = spawn_thread(worker_fn, 0, 0);
    if (t <= 0) vmia_syscall(NR_EXIT_GROUP, 1, 0, 0, 0, 0, 0);
    while (tl_lock != 0) {
      uint32_t v = tl_lock;
      if (v == 0) break;
      vmia_syscall(NR_FUTEX, (int64_t)(uintptr_t)&tl_lock, FUTEX_WAIT, v, 0, 0, 0);
    }
  }
  wstr("waves="); wu64(completed); wstr("\\n");
  vmia_syscall(NR_EXIT_GROUP, completed == 16 ? 0 : 2, 0, 0, 0, 0, 0);
}
`;

// Test 3: Preemptive slice yielding on tight clock_gettime spin-wait loop
const MT_SPIN_PREEMPT_C = COMMON_HEADER + `
static volatile uint32_t ready = 0;
static volatile uint32_t ctid = 0;

static int worker_fn(void *arg) {
  (void)arg;
  sleep_ms(25);
  ready = 1;
  return 0;
}

void _start(void) {
  if (spawn_thread(worker_fn, 0, &ctid) <= 0) vmia_syscall(NR_EXIT_GROUP, 1, 0, 0, 0, 0, 0);
  struct timespec64 ts;
  uint64_t spins = 0;
  /* Tight spin-wait using ONLY non-blocking clock_gettime (no sched_yield, no futex)! */
  while (!ready) {
    vmia_syscall(NR_CLOCK_GETTIME, 1 /* CLOCK_MONOTONIC */, (int64_t)(uintptr_t)&ts, 0, 0, 0, 0);
    spins++;
    if (spins > 2000000ULL) vmia_syscall(NR_EXIT_GROUP, 2, 0, 0, 0, 0, 0);
  }
  join_ctid(&ctid);
  wstr("preempt_ok spins="); wu64(spins); wstr("\\n");
  vmia_syscall(NR_EXIT_GROUP, 0, 0, 0, 0, 0, 0);
}
`;

// Test 4: Wasm SIMD128 (0xfd / v128) live vector preservation across Asyncify UNWIND/REWIND
const SIMD_ASYNC_C = COMMON_HEADER + `
#include <wasm_simd128.h>

__attribute__((noinline))
static v128_t simd_across_park(v128_t a, v128_t b, int ms) {
  /* Hold live v128 values across blocking nanosleep (KERNEL_PARK -> UNWIND/REWIND)! */
  v128_t sum = wasm_i32x4_add(a, b);
  v128_t xored = wasm_v128_xor(a, wasm_i32x4_splat(0x55AA55AA));
  sleep_ms(ms);
  v128_t prod = wasm_i32x4_mul(sum, wasm_i32x4_splat(3));
  sleep_ms(ms);
  return wasm_i32x4_add(prod, xored);
}

__attribute__((noinline))
static double simd_f64_across_park(double x, double y) {
  v128_t v = wasm_f64x2_make(x, y);
  v128_t s = wasm_f64x2_mul(v, wasm_f64x2_splat(2.5));
  sleep_ms(10);
  v128_t r = wasm_f64x2_add(s, v);
  return wasm_f64x2_extract_lane(r, 0) + wasm_f64x2_extract_lane(r, 1);
}

void _start(void) {
  v128_t a = wasm_i32x4_make(10, 20, 30, 40);
  v128_t b = wasm_i32x4_make(1, 2, 3, 4);
  v128_t res = simd_across_park(a, b, 10);
  int32_t r0 = wasm_i32x4_extract_lane(res, 0);
  int32_t r1 = wasm_i32x4_extract_lane(res, 1);
  int32_t r2 = wasm_i32x4_extract_lane(res, 2);
  int32_t r3 = wasm_i32x4_extract_lane(res, 3);
  int32_t e0 = (10 + 1) * 3 + (10 ^ 0x55AA55AA);
  int32_t e1 = (20 + 2) * 3 + (20 ^ 0x55AA55AA);
  int32_t e2 = (30 + 3) * 3 + (30 ^ 0x55AA55AA);
  int32_t e3 = (40 + 4) * 3 + (40 ^ 0x55AA55AA);
  double fd = simd_f64_across_park(4.0, 6.0); /* (4*2.5+4) + (6*2.5+6) = 14 + 21 = 35 */
  int ok = (r0 == e0 && r1 == e1 && r2 == e2 && r3 == e3 && fd == 35.0);
  wstr("simd="); wu64((uint64_t)ok); wstr(" fd="); wu64((uint64_t)fd); wstr("\\n");
  vmia_syscall(NR_EXIT_GROUP, ok ? 0 : 1, 0, 0, 0, 0, 0);
}
`;

// Test 7: Zero-syscall pure volatile spinlock (`while (!ready) {}`) + long pure-compute preemption
const MT_ZERO_SYSCALL_SPIN_C = COMMON_HEADER + `
static volatile uint32_t spin_ready = 0;
static volatile uint32_t worker_ran = 0;
static volatile uint32_t ctid1 = 0, ctid2 = 0;

__attribute__((noinline))
static void pure_spin_wait(volatile uint32_t *flag) {
  /* ZERO syscalls inside this loop! Only loop-fuel preemption can yield it. */
  while (*flag == 0) {
    __asm__ volatile("" ::: "memory");
  }
}

__attribute__((noinline))
static uint64_t long_compute_loop(uint64_t n) {
  uint64_t acc = 1;
  for (uint64_t i = 0; i < n; ++i) {
    acc = acc * 6364136223846793005ULL + 1442695040888963407ULL;
  }
  return acc;
}

static int waker_fn(void *arg) {
  (void)arg;
  sleep_ms(30);
  spin_ready = 1;
  return 0;
}

static int compute_fn(void *arg) {
  (void)arg;
  volatile uint64_t r = long_compute_loop(25000000ULL);
  (void)r;
  worker_ran = 1;
  return 0;
}

void _start(void) {
  if (spawn_thread(waker_fn, 0, &ctid1) <= 0) vmia_syscall(NR_EXIT_GROUP, 1, 0, 0, 0, 0, 0);
  pure_spin_wait(&spin_ready);
  join_ctid(&ctid1);

  /* Now spawn a heavy pure-compute thread and verify main thread can concurrently wake & join it. */
  if (spawn_thread(compute_fn, 0, &ctid2) <= 0) vmia_syscall(NR_EXIT_GROUP, 2, 0, 0, 0, 0, 0);
  pure_spin_wait(&worker_ran);
  join_ctid(&ctid2);
  wstr("zero_syscall_spin_ok\\n");
  vmia_syscall(NR_EXIT_GROUP, 0, 0, 0, 0, 0, 0);
}
`;

function compileWasm(name, src, extraFlags = []) {
  const cPath = join(tmpDir, `${name}.c`);
  const outPath = join(rootDir, 'bin', `${name}.wasm`);
  writeFileSync(cPath, src);
  execFileSync(zigBin, [
    'cc', '-target', 'wasm32-freestanding', '-O2', '-nostdlib',
    '-Wl,--no-entry,--export=_start,--export=__vmia_thread_entry,--export=__vmia_get_tp,--export=__vmia_set_tp,--export-memory',
    ...extraFlags,
    cPath, '-o', outPath,
  ], {stdio: 'inherit'});
  chmodSync(outPath, 0o755);
}

// Helper to emit minimal raw Wasm modules for exact Phase 4 try_table (0x1f) and Legacy try/catch <tag> (0x06/0x07) tests
function uleb(v) {
  const out = [];
  do { let b = v & 0x7f; v >>>= 7; if (v) b |= 0x80; out.push(b); } while (v);
  return out;
}
function sleb(v) {
  const out = [];
  let more = true;
  while (more) {
    let b = v & 0x7f; v >>= 7;
    if ((v === 0 && (b & 0x40) === 0) || (v === -1 && (b & 0x40) !== 0)) more = false;
    else b |= 0x80;
    out.push(b);
  }
  return out;
}
function sec(id, body) { return [id, ...uleb(body.length), ...body]; }
function str(s) { const b = [...Buffer.from(s)]; return [...uleb(b.length), ...b]; }
function emitCallSyscall(nr, a0Expr) {
  // syscall(nr, a0, 0, 0, 0, 0, 0) -> i64
  return [
    0x42, ...sleb(nr),
    ...a0Expr,
    0x42, 0, 0x42, 0, 0x42, 0, 0x42, 0, 0x42, 0,
    0x10, 0x00, // call 0 (vmia.syscall)
  ];
}
function emitNanosleep10ms() {
  // Store {sec=0, nsec=10_000_000} at memory[1024], call NR_NANOSLEEP (101)
  return [
    0x41, ...sleb(1024), 0x42, 0, 0x37, 3, 0,              // i64.store [1024] = 0
    0x41, ...sleb(1032), 0x42, ...sleb(10000000), 0x37, 3, 0, // i64.store [1032] = 10ms
    ...emitCallSyscall(101, [0x42, ...sleb(1024)]),
    0x1a, // drop
  ];
}

function buildEhModule(mode) {
  // Types:
  //   type 0: (i64 x 7) -> (i64)    [vmia.syscall]
  //   type 1: () -> ()              [_start]
  //   type 2: (i32) -> ()           [tag 0: __cpp_exception]
  //   type 3: (i32) -> (i32)        [helper(doThrow) -> code]
  const typeSec = sec(1, [
    4,
    0x60, 7, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 1, 0x7e,
    0x60, 0, 0,
    0x60, 1, 0x7f, 0,
    0x60, 1, 0x7f, 1, 0x7f,
  ]);
  const importSec = sec(2, [1, ...str('vmia'), ...str('syscall'), 0x00, 0]);
  const funcSec = sec(3, [2, 1, 3]); // func 1 = _start (type 1), func 2 = helper (type 3)
  const memSec = sec(5, [1, 0x00, 2]); // 2 pages
  const tagSec = sec(13, [1, 0x00, 2]); // tag 0: type 2 (i32) -> ()
  const exportSec = sec(7, [
    2,
    ...str('memory'), 0x02, 0,
    ...str('_start'), 0x00, 1,
  ]);

  let helperBody;
  if (mode === 'try_table') {
    // func 2 (param $doThrow i32) (result i32) (local $x i32):
    //   $x = 100
    //   block $caught (result i32)
    //     try_table (catch 0 0)
    //       nanosleep(10ms)      ;; UNWIND + REWIND inside try_table!
    //       if ($doThrow) { throw 0 (0x1234) }
    //       return ($x + 7)      ;; 107
    //     end
    //     i32.const 999
    //   end
    //   ;; stack has caught i32 (0x1234)
    //   local.get $x; i32.add  ;; 0x1234 + 100 = 4760
    helperBody = [
      1, 1, 0x7f, // 1 local: $x (local 1)
      0x41, ...sleb(100), 0x21, 1, // $x = 100
      0x02, 0x7f, // block $caught (result i32)
        0x1f, 0x40, 1, 0x00, 0, 0, // try_table (void) (catch tag=0 label=0)
          ...emitNanosleep10ms(),
          0x20, 0, 0x04, 0x40, // if ($doThrow)
            0x41, ...sleb(0x1234),
            0x08, 0, // throw 0
          0x0b,
          0x20, 1, 0x41, 7, 0x6a, 0x0f, // return $x + 7
        0x0b, // end try_table
        0x41, ...sleb(999),
      0x0b, // end block $caught
      0x20, 1, 0x6a, // caught + $x
      0x0b, // end func
    ];
  } else {
    // mode === 'catch_tag': exact OrcaSlicer fn12549 -> fn29752 regression!
    // func 2 (param $val i32) (result i32) (local $exn i32):
    //   try (result i32)
    //     local.get $val
    //     throw 0
    //     i32.const 0
    //   catch 0
    //     local.set $exn       ;; save real thrown value (0xCAFE)
    //     nanosleep(10ms)      ;; BLOCKING SYSCALL INSIDE catch 0 -> UNWIND + REWIND!
    //     local.get $exn       ;; MUST still be 0xCAFE (not dummy 0 from rewind throw!)
    //     i32.const 1
    //     i32.add              ;; 0xCAFF
    //   end
    helperBody = [
      1, 1, 0x7f, // 1 local: $exn (local 1)
      0x06, 0x7f, // try (result i32)
        0x20, 0,
        0x08, 0, // throw 0
        0x41, 0,
      0x07, 0, // catch 0
        0x21, 1, // local.set $exn
        ...emitNanosleep10ms(),
        0x20, 1, // local.get $exn
        0x41, 1,
        0x6a,    // i32.add
      0x0b, // end try
      0x0b, // end func
    ];
  }

  let startBody;
  if (mode === 'try_table') {
    // r1 = helper(0) [expect 107], r2 = helper(1) [expect 0x1234 + 100 = 4760]
    startBody = [
      1, 2, 0x7f, // locals 0, 1
      0x41, 0, 0x10, 2, 0x21, 0, // r1 = helper(0)
      0x41, 1, 0x10, 2, 0x21, 1, // r2 = helper(1)
      // exit_group(r1 == 107 && r2 == 4760 ? 0 : 1)
      0x20, 0, 0x41, ...sleb(107), 0x46,
      0x20, 1, 0x41, ...sleb(0x1234 + 100), 0x46,
      0x71, // i32.and
      0x45, // i32.eqz (0 if ok, 1 if fail)
      0xac, // i64.extend_i32_s
      0x21, 0, // wait: local 0 is i32! Use stack directly:
    ];
    // Cleaner: exit_group(0) if ok else exit_group(1)
    startBody = [
      1, 2, 0x7f,
      0x41, 0, 0x10, 2, 0x21, 0,
      0x41, 1, 0x10, 2, 0x21, 1,
      0x20, 0, 0x41, ...sleb(107), 0x46,
      0x20, 1, 0x41, ...sleb(0x1234 + 100), 0x46,
      0x71,
      0x04, 0x40,
        ...emitCallSyscall(94, [0x42, 0]), 0x1a,
      0x05,
        ...emitCallSyscall(94, [0x42, 1]), 0x1a,
      0x0b,
      0x0b,
    ];
  } else {
    // r = helper(0xCAFE) [expect 0xCAFF]
    startBody = [
      0,
      0x41, ...sleb(0xCAFE), 0x10, 2,
      0x41, ...sleb(0xCAFF), 0x46,
      0x04, 0x40,
        ...emitCallSyscall(94, [0x42, 0]), 0x1a,
      0x05,
        ...emitCallSyscall(94, [0x42, 1]), 0x1a,
      0x0b,
      0x0b,
    ];
  }

  const codeSec = sec(10, [
    2,
    ...uleb(startBody.length), ...startBody,
    ...uleb(helperBody.length), ...helperBody,
  ]);
  return new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
    ...typeSec, ...importSec, ...funcSec, ...memSec, ...tagSec, ...exportSec, ...codeSec]);
}

compileWasm('mt_o1_wake', MT_O1_C);
compileWasm('mt_set_tid', MT_SET_TID_C);
compileWasm('mt_spin_preempt', MT_SPIN_PREEMPT_C);
compileWasm('mt_zero_syscall_spin', MT_ZERO_SYSCALL_SPIN_C);
compileWasm('simd128_async', SIMD_ASYNC_C, ['-msimd128']);

const supportsTryTable = WebAssembly.validate(buildEhModule('try_table'));
for (const mode of ['try_table', 'catch_tag']) {
  const raw = buildEhModule(mode);
  const inst = instrumentNativeWasm(raw, {extended: true});
  if (mode === 'try_table' && !supportsTryTable) {
    assert.ok(inst.bytes.length > raw.length, 'try_table must still be instrumented');
    continue;
  }
  assert.equal(WebAssembly.validate(raw), true, `raw ${mode} module must validate`);
  assert.equal(WebAssembly.validate(inst.bytes), true, `instrumented ${mode} module must validate`);
  const outPath = join(rootDir, 'bin', `eh_${mode}.wasm`);
  writeFileSync(outPath, raw);
  chmodSync(outPath, 0o755);
}

const packPath = join(tmpDir, 'rootfs.pack');
execFileSync('python3', [join(repo, 'runtime/tools/pack_rootfs.py'), rootDir, packPath], {stdio: 'inherit'});

const vmiaBytes = readFileSync(wasmPath);
const packBytes = readFileSync(packPath);

async function runGuest(prog) {
  let out = '';
  let err = '';
  const dec = new TextDecoder();
  const vmia = await Vmia.load(vmiaBytes, {
    stdout: b => { out += dec.decode(b, {stream: true}); },
    stderr: b => { err += dec.decode(b, {stream: true}); },
  });
  vmia.image('root', packBytes);
  const status = await vmia.run(['run', '--root', 'root', prog]);
  return {status, stdout: out, stderr: err};
}

// 1. Multi-thread O(1) waitqueue (poll + pipe + futex + nanosleep + join)
{
  const r = await runGuest('/bin/mt_o1_wake.wasm');
  assert.equal(r.status, 0, `mt_o1_wake failed: status=${r.status} out=${r.stdout} err=${r.stderr}`);
  assert.match(r.stdout, /got=o1-wake-ok t1=\d+ t2=\d+/);
}

// 2. SYS_set_tid_address release of global lock across 16 waves
{
  const r = await runGuest('/bin/mt_set_tid.wasm');
  assert.equal(r.status, 0, `mt_set_tid failed: status=${r.status} out=${r.stdout} err=${r.stderr}`);
  assert.match(r.stdout, /waves=16/);
}

// 3. Preemptive slice yielding on tight clock_gettime spin-wait loop
{
  const r = await runGuest('/bin/mt_spin_preempt.wasm');
  assert.equal(r.status, 0, `mt_spin_preempt failed: status=${r.status} out=${r.stdout} err=${r.stderr}`);
  assert.match(r.stdout, /preempt_ok spins=\d+/);
}

// 4. Wasm SIMD128 (0xfd / v128) across Asyncify UNWIND/REWIND
{
  const r = await runGuest('/bin/simd128_async.wasm');
  assert.equal(r.status, 0, `simd128_async failed: status=${r.status} out=${r.stdout} err=${r.stderr}`);
  assert.match(r.stdout, /simd=1 fd=35/);
}

// 5. Phase 4 Wasm EH try_table (0x1f) + Asyncify UNWIND/REWIND + throw/catch
if (supportsTryTable) {
  const r = await runGuest('/bin/eh_try_table.wasm');
  assert.equal(r.status, 0, `eh_try_table failed: status=${r.status} out=${r.stdout} err=${r.stderr}`);
}

// 6. Legacy Wasm EH try/catch <tag> (0x06/0x07) blocking syscall INSIDE catch handler
{
  const r = await runGuest('/bin/eh_catch_tag.wasm');
  assert.equal(r.status, 0, `eh_catch_tag failed: status=${r.status} out=${r.stdout} err=${r.stderr}`);
}

// 7. Zero-syscall pure volatile spinlock + heavy pure-compute preemption via loop-header fuel
{
  const r = await runGuest('/bin/mt_zero_syscall_spin.wasm');
  assert.equal(r.status, 0, `mt_zero_syscall_spin failed: status=${r.status} out=${r.stdout} err=${r.stderr}`);
  assert.match(r.stdout, /zero_syscall_spin_ok/);
}

// 8. Offline pre-instrumentation via preinstrument_wasm.mjs + 0ms runtime fastBypass (both MT loop-fuel and ST)
{
  const preMtOut = join(rootDir, 'bin', 'mt_zero_syscall_spin_pre.wasm');
  execFileSync(process.execPath, [
    join(repo, 'runtime/tools/preinstrument_wasm.mjs'),
    '--multi-thread',
    join(rootDir, 'bin', 'mt_zero_syscall_spin.wasm'),
    preMtOut,
  ], {stdio: 'pipe'});
  chmodSync(preMtOut, 0o755);
  const preMtMeta = readVmiaMeta(readFileSync(preMtOut));
  assert.ok(preMtMeta && (preMtMeta.flags & VMIA_META_PRE_INSTRUMENTED), 'MT pre-instrumented must set PRE_INSTRUMENTED');
  assert.ok((preMtMeta.flags & VMIA_META_HAS_LOOP_FUEL) !== 0, 'MT pre-instrumented must set HAS_LOOP_FUEL');
  assert.equal((preMtMeta.flags & VMIA_META_SINGLE_THREADED), 0, 'MT pre-instrumented must not set SINGLE_THREADED');

  const preStOut = join(rootDir, 'bin', 'simd128_async_pre_st.wasm');
  execFileSync(process.execPath, [
    join(repo, 'runtime/tools/preinstrument_wasm.mjs'),
    '--single-thread',
    join(rootDir, 'bin', 'simd128_async.wasm'),
    preStOut,
  ], {stdio: 'pipe'});
  chmodSync(preStOut, 0o755);
  const preStMeta = readVmiaMeta(readFileSync(preStOut));
  assert.ok(preStMeta && (preStMeta.flags & VMIA_META_PRE_INSTRUMENTED), 'ST pre-instrumented must set PRE_INSTRUMENTED');
  assert.ok((preStMeta.flags & VMIA_META_SINGLE_THREADED) !== 0, 'ST pre-instrumented must set SINGLE_THREADED');
  assert.equal((preStMeta.flags & VMIA_META_HAS_LOOP_FUEL), 0, 'ST pre-instrumented must not set HAS_LOOP_FUEL');

  // Re-pack with the pre-instrumented binaries and verify 0ms fastBypass at runtime!
  const packPrePath = join(tmpDir, 'rootfs_pre.pack');
  execFileSync('python3', [join(repo, 'runtime/tools/pack_rootfs.py'), rootDir, packPrePath], {stdio: 'pipe'});
  const packPreBytes = readFileSync(packPrePath);

  async function runPreGuest(prog) {
    let out = '', err = '';
    let stats = null;
    const dec = new TextDecoder();
    const vmia = await Vmia.load(vmiaBytes, {
      stdout: b => { out += dec.decode(b, {stream: true}); },
      stderr: b => { err += dec.decode(b, {stream: true}); },
      nativeWasmStats: s => { stats = s; },
    });
    vmia.image('root', packPreBytes);
    const status = await vmia.run(['run', '--root', 'root', prog]);
    return {status, stdout: out, stderr: err, stats};
  }

  const rMt = await runPreGuest('/bin/mt_zero_syscall_spin_pre.wasm');
  assert.equal(rMt.status, 0, `pre-instrumented MT failed: status=${rMt.status} err=${rMt.stderr}`);
  assert.match(rMt.stdout, /zero_syscall_spin_ok/);
  assert.equal(rMt.stats?.fastBypass, true, 'pre-instrumented MT must hit 0ms fastBypass');
  assert.equal(rMt.stats?.preInstrumented, true, 'pre-instrumented MT must report preInstrumented=true');

  const rSt = await runPreGuest('/bin/simd128_async_pre_st.wasm');
  assert.equal(rSt.status, 0, `pre-instrumented ST failed: status=${rSt.status} err=${rSt.stderr}`);
  assert.match(rSt.stdout, /simd=1 fd=35/);
  assert.equal(rSt.stats?.fastBypass, true, 'pre-instrumented ST must hit 0ms fastBypass');
  assert.equal(rSt.stats?.preInstrumented, true, 'pre-instrumented ST must report preInstrumented=true');
}

console.log('wasm: native wasm32 threads + O(1) waitqueue + set_tid_address + spin/fuel preemption + SIMD128 + EH (try_table & catch <tag>) + offline preinstrument fastBypass ok');
