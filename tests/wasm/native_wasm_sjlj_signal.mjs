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

// 3. TTY Ctrl+C (SIGINT) delivery during blocking read(0), plus SA_SIGINFO, SA_RESETHAND,
//    fork+kill(SIGTERM), SA_RESTART, and sigsetjmp + blocking read(0) + Ctrl+C -> siglongjmp!
fs.writeFileSync(path.join(srcDir, 'test_tty_sigint.c'), `
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <setjmp.h>
#include <unistd.h>
#include <errno.h>
#include <sys/wait.h>

static volatile sig_atomic_t g_sigint_cnt = 0;
static volatile int g_si_signo = 0, g_si_pid = 0;
static sigjmp_buf g_top;

static void on_sigint(int sig) {
    if (sig == SIGINT) g_sigint_cnt++;
}

static void on_sigint_longjmp(int sig) {
    if (sig == SIGINT) g_sigint_cnt++;
    siglongjmp(g_top, 55);
}

static void sa_info_handler(int sig, siginfo_t *info, void *uctx) {
    (void)sig; (void)uctx;
    g_sigint_cnt++;
    if (info) {
        g_si_signo = info->si_signo;
        g_si_pid = info->si_pid;
    }
}

int main(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "siginfo") == 0) {
        struct sigaction sa = {0}, old = {0};
        sa.sa_sigaction = sa_info_handler;
        sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
        if (sigaction(SIGUSR1, &sa, NULL) != 0) return 1;
        if (sigaction(SIGUSR1, NULL, &old) != 0 || old.sa_sigaction != sa_info_handler) return 2;
        kill(getpid(), SIGUSR1);
        if (g_sigint_cnt != 1 || g_si_signo != SIGUSR1 || g_si_pid != getpid()) return 3;
        if (sigaction(SIGUSR1, NULL, &old) != 0 || old.sa_handler != SIG_DFL) return 4;
        if (sigaction(SIGKILL, &sa, NULL) == 0 || errno != EINVAL) return 5;
        printf("SIGINFO_FLAGS_OK\\n");
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "killchild") == 0) {
        int pfd[2];
        if (pipe(pfd) != 0) return 1;
        pid_t pid = fork();
        if (pid < 0) return 2;
        if (pid == 0) {
            close(pfd[0]);
            write(pfd[1], "R", 1);
            pause();
            _exit(99);
        }
        close(pfd[1]);
        char c;
        if (read(pfd[0], &c, 1) != 1) return 3;
        close(pfd[0]);
        if (kill(pid, SIGTERM) != 0) return 4;
        int st = 0;
        if (waitpid(pid, &st, 0) != pid) return 5;
        printf("KILLCHILD:%d,%d\\n", WIFSIGNALED(st), WTERMSIG(st));
        return (WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM) ? 0 : 6;
    }
    if (argc >= 2 && strcmp(argv[1], "restart") == 0) {
        struct sigaction sa = {0};
        sa.sa_handler = on_sigint;
        sa.sa_flags = SA_RESTART;
        if (sigaction(SIGINT, &sa, NULL) != 0) return 1;
        write(1, "READY\\n", 6);
        char buf[16] = {0};
        ssize_t n = read(0, buf, sizeof(buf) - 1);
        printf("TTY_RESTART:n=%zd,cnt=%d,buf=%s", n, (int)g_sigint_cnt, buf);
        return (n > 0 && g_sigint_cnt == 1 && strncmp(buf, "hi", 2) == 0) ? 0 : 2;
    }
    if (argc >= 2 && strcmp(argv[1], "tty_sjlj") == 0) {
        struct sigaction sa = {0};
        sa.sa_handler = on_sigint_longjmp;
        if (sigaction(SIGINT, &sa, NULL) != 0) return 1;
        int r = sigsetjmp(g_top, 1);
        if (r != 0) {
            printf("TTY_SJLJ_RECOVERED:%d,%d\\n", r, (int)g_sigint_cnt);
            return (r == 55 && g_sigint_cnt == 1) ? 0 : 2;
        }
        write(1, "READY\\n", 6);
        char ch = 0;
        read(0, &ch, 1);
        return 3;
    }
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

// Run 3: SA_SIGINFO + SA_RESETHAND + sigaction oldact + SIGKILL EINVAL
{
  let out = '', err = '';
  const vm = await Vmia.load(wasmBytes, {
    stdout: b => { out += dec.decode(b, { stream: true }); },
    stderr: b => { err += dec.decode(b, { stream: true }); },
  });
  vm.image('root', packBytes);
  const st = await vm.run(['run', '--root', 'root', '/bin/test_tty_sigint', 'siginfo']);
  if (st !== 0 || out.trim() !== 'SIGINFO_FLAGS_OK') {
    console.error('FAIL siginfo status=', st, 'stdout=', out, 'stderr=', err);
    process.exit(1);
  }
}

// Run 4: fork() + kill(child, SIGTERM) in a function containing sigsetjmp (try/catch/delegate asyncify)
{
  let out = '', err = '';
  const vm = await Vmia.load(wasmBytes, {
    stdout: b => { out += dec.decode(b, { stream: true }); },
    stderr: b => { err += dec.decode(b, { stream: true }); },
  });
  vm.image('root', packBytes);
  const st = await vm.run(['run', '--root', 'root', '/bin/test_tty_sigint', 'killchild']);
  if (st !== 0 || out.trim() !== 'KILLCHILD:1,15') {
    console.error('FAIL killchild status=', st, 'stdout=', out, 'stderr=', err);
    process.exit(1);
  }
}

// Run 5: TTY Ctrl+C with SA_RESTART -> read(0) restarts transparently and receives "hi\n"
{
  let out = '', err = '', sent = false;
  let vm;
  vm = await Vmia.load(wasmBytes, {
    stdout: b => {
      out += dec.decode(b, { stream: true });
      if (!sent && out.includes('READY')) {
        sent = true;
        setTimeout(() => vm.input(new Uint8Array([0x03])), 20);
        setTimeout(() => vm.input(new TextEncoder().encode('hi\r')), 80);
      }
    },
    stderr: b => { err += dec.decode(b, { stream: true }); },
  });
  vm.image('root', packBytes);
  const st = await vm.run(['run', '--root', 'root', '/bin/test_tty_sigint', 'restart'], {
    terminal: { cols: 80, rows: 24 },
  });
  if (st !== 0 || !out.includes('TTY_RESTART:n=3,cnt=1,buf=hi')) {
    console.error('FAIL tty_restart status=', st, 'stdout=', out, 'stderr=', err);
    process.exit(1);
  }
}

// Run 6: sigsetjmp + blocking read(0) + TTY Ctrl+C -> SIGINT handler calls siglongjmp!
{
  let out = '', err = '', sent = false;
  let vm;
  vm = await Vmia.load(wasmBytes, {
    stdout: b => {
      out += dec.decode(b, { stream: true });
      if (!sent && out.includes('READY')) {
        sent = true;
        setTimeout(() => vm.input(new Uint8Array([0x03])), 20);
      }
    },
    stderr: b => { err += dec.decode(b, { stream: true }); },
  });
  vm.image('root', packBytes);
  const st = await vm.run(['run', '--root', 'root', '/bin/test_tty_sigint', 'tty_sjlj'], {
    terminal: { cols: 80, rows: 24 },
  });
  if (st !== 0 || !out.includes('TTY_SJLJ_RECOVERED:55,1')) {
    console.error('FAIL tty_sjlj status=', st, 'stdout=', out, 'stderr=', err);
    process.exit(1);
  }
}

console.log('wasm: native wasm32 Wasm-EH setjmp/longjmp/sigsetjmp/siglongjmp (incl. cross-.so, try/catch/delegate asyncify) + SA_SIGINFO/SA_RESTART/SIGINT/SIGPIPE/TTY Ctrl+C ok');
