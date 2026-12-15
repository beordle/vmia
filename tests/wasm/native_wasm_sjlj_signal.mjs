// End-to-end test for wasm32-vmia-musl Wasm EH setjmp/longjmp/sigsetjmp/siglongjmp
// and real VMIA kernel signal delivery (SIGINT, SIGPIPE, sigprocmask, TTY Ctrl+C, cross-.so longjmp).
//
// Usage: node tests/wasm/native_wasm_sjlj_signal.mjs VMIA_WASM MUSL_SDK_DIR OUT_DIR
import fs from 'node:fs';
import path from 'node:path';
import { execFileSync } from 'node:child_process';
import { Vmia } from '../../runtime/embed/js/vmia.mjs';

const [, , vmiaWasmPath, sdkDir, outDir] = process.argv;
if (!vmiaWasmPath || !sdkDir || !outDir) {
  console.error('usage: node tests/wasm/native_wasm_sjlj_signal.mjs VMIA_WASM MUSL_SDK_DIR OUT_DIR');
  process.exit(2);
}

const repoRoot = path.resolve(path.dirname(new URL(import.meta.url).pathname), '..', '..');
const vmiaCc = path.join(sdkDir, 'bin', 'wasm32-vmia-musl-cc');
const srcDir = path.join(outDir, 'src');
const rootDir = path.join(outDir, 'root');
fs.rmSync(outDir, { recursive: true, force: true });
fs.mkdirSync(srcDir, { recursive: true });
fs.mkdirSync(path.join(rootDir, 'bin'), { recursive: true });
fs.mkdirSync(path.join(rootDir, 'lib', 'wasm32'), { recursive: true });

// 1. Shared library that calls longjmp() across a .so boundary back into main's setjmp()
fs.writeFileSync(path.join(srcDir, 'libjmp.c'), `
#include <setjmp.h>
void so_trigger_longjmp(jmp_buf env, int val) {
    longjmp(env, val);
}
`);

// 2. Main SJLJ + Signal + SIGPIPE + cross-.so longjmp test (PIE dynamic)
fs.writeFileSync(path.join(srcDir, 'test_sjlj_sig.c'), `
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <setjmp.h>
#include <unistd.h>
#include <errno.h>

extern void so_trigger_longjmp(jmp_buf env, int val);

static jmp_buf g_jb1, g_jb2, g_jb_so;
static sigjmp_buf g_sjb;
static volatile sig_atomic_t g_sigint_cnt = 0;
static volatile sig_atomic_t g_sigpipe_cnt = 0;
static volatile sig_atomic_t g_jump_on_sigint = 0;

static void nested_jump(int v) { longjmp(g_jb2, v); }
static void outer_jump(int v) { longjmp(g_jb1, v); }

static void on_sigint(int sig) {
    if (sig == SIGINT) g_sigint_cnt++;
    if (g_jump_on_sigint) {
        g_jump_on_sigint = 0;
        siglongjmp(g_sjb, 77);
    }
}

static void on_sigpipe(int sig) {
    if (sig == SIGPIPE) g_sigpipe_cnt++;
}

int main(void) {
    // 1. Basic setjmp + longjmp(env, 0) -> returns 1
    volatile int step = 0;
    int r1 = setjmp(g_jb1);
    if (r1 == 0) {
        step = 10;
        outer_jump(0);
        return 1;
    }
    if (r1 != 1 || step != 10) return 2;

    // 2. Nested setjmp + longjmp(env, 42)
    volatile int inner_ok = 0;
    int r2 = setjmp(g_jb2);
    if (r2 == 0) {
        inner_ok = 5;
        nested_jump(42);
        return 3;
    }
    if (r2 != 42 || inner_ok != 5) return 4;

    // 3. Cross-.so longjmp (shared __c_longjmp Wasm EH tag!)
    volatile int so_ok = 0;
    int r3 = setjmp(g_jb_so);
    if (r3 == 0) {
        so_ok = 99;
        so_trigger_longjmp(g_jb_so, 123);
        return 20;
    }
    if (r3 != 123 || so_ok != 99) return 21;

    // 4. sigaction(SIGINT) + raise(SIGINT)
    struct sigaction sa = {0}, old = {0};
    sa.sa_handler = on_sigint;
    if (sigaction(SIGINT, &sa, &old) != 0) return 5;
    if (raise(SIGINT) != 0) return 6;
    if (g_sigint_cnt != 1) return 7;

    // 5. sigprocmask(SIG_BLOCK) defers SIGINT until SIG_UNBLOCK
    sigset_t set, prev;
    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    if (sigprocmask(SIG_BLOCK, &set, &prev) != 0) return 8;
    if (kill(getpid(), SIGINT) != 0) return 9;
    if (g_sigint_cnt != 1) return 10;
    if (sigprocmask(SIG_UNBLOCK, &set, NULL) != 0) return 11;
    if (g_sigint_cnt != 2) return 12;

    // 6. sigsetjmp(env, 1) + SIGINT handler calling siglongjmp(env, 77)
    //    AND verify SIGINT is unblocked afterward so a subsequent raise(SIGINT) fires!
    int sr = sigsetjmp(g_sjb, 1);
    if (sr == 0) {
        g_jump_on_sigint = 1;
        raise(SIGINT);
        return 13;
    }
    if (sr != 77 || g_sigint_cnt != 3) return 14;
    if (raise(SIGINT) != 0) return 15;
    if (g_sigint_cnt != 4) return 16;

    // 7. SIGPIPE on write to closed pipe
    struct sigaction sp = {0};
    sp.sa_handler = on_sigpipe;
    if (sigaction(SIGPIPE, &sp, NULL) != 0) return 17;
    int pfd[2];
    if (pipe(pfd) != 0) return 18;
    close(pfd[0]);
    ssize_t wn = write(pfd[1], "x", 1);
    int werr = errno;
    close(pfd[1]);
    if (wn != -1 || werr != EPIPE || g_sigpipe_cnt != 1) return 19;

    printf("SJLJ_SIG_OK:%d,%d,%d,%d,%d\\n", r1, r2, r3, sr, (int)g_sigint_cnt);
    return 0;
}
`);

// 3. TTY Ctrl+C (SIGINT) delivery during blocking read(0)
fs.writeFileSync(path.join(srcDir, 'test_tty_sigint.c'), `
#define _GNU_SOURCE
#include <stdio.h>
#include <signal.h>
#include <unistd.h>
#include <errno.h>

static volatile sig_atomic_t g_sigint_cnt = 0;
static void on_sigint(int sig) {
    if (sig == SIGINT) g_sigint_cnt++;
}

int main(void) {
    struct sigaction sa = {0};
    sa.sa_handler = on_sigint;
    if (sigaction(SIGINT, &sa, NULL) != 0) return 90;
    write(1, "READY\\n", 6);
    char ch = 0;
    ssize_t n = read(0, &ch, 1);
    printf("TTY_READ:n=%zd,errno=%d,sigint=%d\\n", n, (int)errno, (int)g_sigint_cnt);
    return (n < 0 && errno == EINTR && g_sigint_cnt == 1) ? 0 : 91;
}
`);

const libJmpPath = path.join(rootDir, 'lib', 'wasm32', 'libjmp.so');
const binSjljPath = path.join(rootDir, 'bin', 'test_sjlj_sig');
const binTtyPath = path.join(rootDir, 'bin', 'test_tty_sigint');
execFileSync(vmiaCc, ['-O2', '-shared', path.join(srcDir, 'libjmp.c'), '-o', libJmpPath], { stdio: 'inherit' });
execFileSync(vmiaCc, ['-O2', path.join(srcDir, 'test_sjlj_sig.c'), libJmpPath, '-o', binSjljPath], { stdio: 'inherit' });
execFileSync(vmiaCc, ['-O2', path.join(srcDir, 'test_tty_sigint.c'), '-o', binTtyPath], { stdio: 'inherit' });

const packPath = path.join(outDir, 'root.pack');
execFileSync('python3', [path.join(repoRoot, 'runtime', 'tools', 'pack_rootfs.py'), rootDir, packPath], { stdio: 'inherit' });

const wasmBytes = fs.readFileSync(vmiaWasmPath);
const packBytes = fs.readFileSync(packPath);
const dec = new TextDecoder();

// Run 1: SJLJ + cross-.so longjmp + SIGINT + sigprocmask + sigsetjmp/siglongjmp + SIGPIPE
{
  let out = '', err = '';
  const vm = await Vmia.load(wasmBytes, {
    stdout: b => { out += dec.decode(b, { stream: true }); },
    stderr: b => { err += dec.decode(b, { stream: true }); },
  });
  vm.image('root', packBytes);
  const st = await vm.run(['run', '--root', 'root', '/bin/test_sjlj_sig']);
  if (st !== 0 || out.trim() !== 'SJLJ_SIG_OK:1,42,123,77,4') {
    console.error('FAIL test_sjlj_sig status=', st, 'stdout=', out, 'stderr=', err);
    process.exit(1);
  }
}

// Run 2: TTY Ctrl+C (0x03) -> SIGINT handler + EINTR wakeup
{
  let out = '', err = '', sentCtrlC = false;
  let vm;
  vm = await Vmia.load(wasmBytes, {
    stdout: b => {
      out += dec.decode(b, { stream: true });
      if (!sentCtrlC && out.includes('READY')) {
        sentCtrlC = true;
        setTimeout(() => vm.input(new Uint8Array([0x03])), 20);
      }
    },
    stderr: b => { err += dec.decode(b, { stream: true }); },
  });
  vm.image('root', packBytes);
  const st = await vm.run(['run', '--root', 'root', '/bin/test_tty_sigint'], {
    terminal: { cols: 80, rows: 24 },
  });
  if (st !== 0 || !out.includes('TTY_READ:n=-1,errno=4,sigint=1')) {
    console.error('FAIL test_tty_sigint status=', st, 'stdout=', out, 'stderr=', err);
    process.exit(1);
  }
}

console.log('wasm: native wasm32 Wasm-EH setjmp/longjmp/sigsetjmp/siglongjmp (incl. cross-.so) + SIGINT/SIGPIPE/TTY Ctrl+C ok');
