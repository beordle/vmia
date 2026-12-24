// End-to-end test for wasm32-vmia-musl Wasm EH setjmp/longjmp/sigsetjmp/siglongjmp
// and real VMIA kernel signal delivery (SIGINT, SIGPIPE, sigprocmask, TTY Ctrl+C, cross-.so longjmp).
//
// Usage: node tests/wasm/native_wasm_sjlj_signal.mjs VMIA_WASM MUSL_SDK_DIR OUT_DIR
import fs from 'node:fs';
import path from 'node:path';
import { execFileSync } from 'node:child_process';
import { Vmia } from '../../runtime/embed/js/vmia.mjs';
import { instrumentNativeWasm } from '../../runtime/embed/js/wasm_stream_instrument.mjs';

const [, , vmiaWasmPath, sdkDir, outDir] = process.argv;
if (!vmiaWasmPath || !sdkDir || !outDir) {
  console.error('usage: node tests/wasm/native_wasm_sjlj_signal.mjs VMIA_WASM MUSL_SDK_DIR OUT_DIR');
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

// 4. Round-2 torture cases: nested SA_SIGINFO|SA_NODEFER, 3x Ctrl+C REPL loop, execve reset,
//    ppoll atomic sigmask, SIG_DFL Ctrl+C (130), sigpending+sigsuspend, fork+independent setjmp/longjmp.
fs.writeFileSync(path.join(srcDir, 'test_rt2.c'), `
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <setjmp.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>
#include <sys/wait.h>

static volatile int g_depth = 0, g_max_depth = 0, g_nested_ok = 1;
static volatile sig_atomic_t g_cnt = 0;
static sigjmp_buf g_repl_jb;
static jmp_buf g_fork_jb;

static void nested_info_handler(int sig, siginfo_t *info, void *uctx) {
    (void)uctx;
    int d = ++g_depth;
    if (d > g_max_depth) g_max_depth = d;
    if (!info || info->si_signo != sig) g_nested_ok = 0;
    if (sig == SIGUSR1 && d == 1) {
        raise(SIGUSR2);
        if (!info || info->si_signo != SIGUSR1) g_nested_ok = 0;
    } else if (sig == SIGUSR2 && d == 2) {
        raise(SIGUSR2);
        if (!info || info->si_signo != SIGUSR2) g_nested_ok = 0;
    }
    --g_depth;
}

static void on_sigusr1(int sig) {
    if (sig == SIGUSR1) g_cnt++;
}

static void on_repl_sigint(int sig) {
    (void)sig;
    g_cnt++;
    siglongjmp(g_repl_jb, (int)g_cnt);
}

int main(int argc, char **argv) {
    if (argc < 2) return 99;
    if (strcmp(argv[1], "nested_siginfo") == 0) {
        struct sigaction sa = {0};
        sa.sa_sigaction = nested_info_handler;
        sa.sa_flags = SA_SIGINFO | SA_NODEFER;
        if (sigaction(SIGUSR1, &sa, NULL) != 0) return 1;
        if (sigaction(SIGUSR2, &sa, NULL) != 0) return 2;
        raise(SIGUSR1);
        printf("NESTED_SIGINFO:%d,%d,%d\\n", g_nested_ok, g_max_depth, g_depth);
        return (g_nested_ok == 1 && g_max_depth == 3 && g_depth == 0) ? 0 : 3;
    }
    if (strcmp(argv[1], "repl_loop") == 0) {
        struct sigaction sa = {0};
        sa.sa_handler = on_repl_sigint;
        if (sigaction(SIGINT, &sa, NULL) != 0) return 1;
        volatile int jumps = 0;
        int r = sigsetjmp(g_repl_jb, 1);
        if (r != 0) {
            jumps++;
            char msg[32];
            int len = snprintf(msg, sizeof(msg), "JMP%d\\n", r);
            write(1, msg, (size_t)len);
        } else {
            write(1, "READY\\n", 6);
        }
        char buf[16] = {0};
        ssize_t n = read(0, buf, sizeof(buf) - 1);
        printf("REPL_DONE:%d,%d,%zd,%s", jumps, (int)g_cnt, n, buf);
        return (jumps == 3 && g_cnt == 3 && n > 0 && strncmp(buf, "ok", 2) == 0) ? 0 : 2;
    }
    if (strcmp(argv[1], "exec_parent") == 0) {
        struct sigaction sa = {0};
        sa.sa_handler = on_sigusr1;
        if (sigaction(SIGUSR1, &sa, NULL) != 0) return 1;
        sa.sa_handler = SIG_IGN;
        if (sigaction(SIGUSR2, &sa, NULL) != 0) return 2;
        char *av[] = { "/bin/test_rt2", "exec_child", NULL };
        char *ev[] = { "PATH=/bin", NULL };
        execve("/bin/test_rt2", av, ev);
        return 3;
    }
    if (strcmp(argv[1], "exec_child") == 0) {
        struct sigaction o1 = {0}, o2 = {0};
        if (sigaction(SIGUSR1, NULL, &o1) != 0) return 1;
        if (sigaction(SIGUSR2, NULL, &o2) != 0) return 2;
        printf("EXEC_SIG:%d,%d\\n", o1.sa_handler == SIG_DFL, o2.sa_handler == SIG_IGN);
        return (o1.sa_handler == SIG_DFL && o2.sa_handler == SIG_IGN) ? 0 : 3;
    }
    if (strcmp(argv[1], "ppoll_mask") == 0) {
        struct sigaction sa = {0};
        sa.sa_handler = on_sigusr1;
        if (sigaction(SIGUSR1, &sa, NULL) != 0) return 1;
        sigset_t blk, empty;
        sigemptyset(&blk); sigaddset(&blk, SIGUSR1);
        sigemptyset(&empty);
        if (sigprocmask(SIG_BLOCK, &blk, NULL) != 0) return 2;
        raise(SIGUSR1);
        if (g_cnt != 0) return 3;
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 50000000 };
        int pr = ppoll(NULL, 0, &ts, &empty);
        int perr = errno;
        raise(SIGUSR1);
        printf("PPOLL_MASK:%d,%d,%d\\n", pr, perr, (int)g_cnt);
        return (pr == -1 && perr == EINTR && g_cnt == 1) ? 0 : 4;
    }
    if (strcmp(argv[1], "dfl_ctrlc") == 0) {
        write(1, "READY\\n", 6);
        char c;
        read(0, &c, 1);
        return 0;
    }
    if (strcmp(argv[1], "sigsuspend") == 0) {
        struct sigaction sa = {0};
        sa.sa_handler = on_sigusr1;
        if (sigaction(SIGUSR1, &sa, NULL) != 0) return 1;
        sigset_t blk, pend, empty;
        sigemptyset(&blk); sigaddset(&blk, SIGUSR1);
        sigemptyset(&empty);
        if (sigprocmask(SIG_BLOCK, &blk, NULL) != 0) return 2;
        raise(SIGUSR1);
        if (sigpending(&pend) != 0 || !sigismember(&pend, SIGUSR1)) return 3;
        int sr = sigsuspend(&empty);
        int serr = errno;
        raise(SIGUSR1);
        printf("SIGSUSPEND:%d,%d,%d\\n", sr, serr, (int)g_cnt);
        return (sr == -1 && serr == EINTR && g_cnt == 1) ? 0 : 4;
    }
    if (strcmp(argv[1], "fork_sjlj") == 0) {
        volatile int role = 0;
        int r = setjmp(g_fork_jb);
        if (r != 0) {
            if (role == 1) _exit(r);
            int st = 0;
            waitpid(-1, &st, 0);
            printf("FORK_SJLJ:%d,%d\\n", r, WIFEXITED(st) ? WEXITSTATUS(st) : -1);
            return (r == 22 && WIFEXITED(st) && WEXITSTATUS(st) == 11) ? 0 : 5;
        }
        pid_t pid = fork();
        if (pid < 0) return 1;
        if (pid == 0) { role = 1; longjmp(g_fork_jb, 11); }
        role = 2;
        longjmp(g_fork_jb, 22);
    }
    return 98;
}
`);

// 5. C++17 try/catch(...) <-> setjmp/longjmp bidirectional tag isolation
fs.writeFileSync(path.join(srcDir, 'test_rt2_cpp.cpp'), `
#include <string>
#include <cstdio>
#include <csetjmp>
#include <stdexcept>

static jmp_buf g_cpp_jb;

__attribute__((noinline))
static void throw_through_cpp_catch() {
    try {
        longjmp(g_cpp_jb, 88);
    } catch (...) {
        std::printf("BUG: caught longjmp in C++ catch(...)!\\n");
    }
}

__attribute__((noinline))
static void throw_cpp_inside_setjmp() {
    jmp_buf local_jb;
    if (setjmp(local_jb) != 0) {
        std::printf("BUG: setjmp caught C++ exception!\\n");
        return;
    }
    throw std::runtime_error("cpp-ok");
}

int main() {
    int r = setjmp(g_cpp_jb);
    if (r == 0) { throw_through_cpp_catch(); return 1; }
    if (r != 88) return 2;
    int caught_cpp = 0;
    try {
        throw_cpp_inside_setjmp();
    } catch (const std::runtime_error &e) {
        if (std::string(e.what()) == "cpp-ok") caught_cpp = 1;
    }
    if (!caught_cpp) return 3;
    // 3. C++ sigsetjmp / siglongjmp compiles cleanly (no void* -> struct __jmp_buf_tag* error!)
    sigjmp_buf sjb;
    int sr = sigsetjmp(sjb, 1);
    if (sr == 0) { siglongjmp(sjb, 44); return 4; }
    if (sr != 44) return 5;
    std::printf("CPP_SJLJ_INTEROP_OK:%d,%d,%d\\n", r, caught_cpp, sr);
    return 0;
}
`);

// 6. Round-3: dlopen'd .so signal handler (with siglongjmp back to main) + setitimer/SIGALRM +
//    SIGCHLD waitpid reaper + fork pending-signal clearing + nested depth-2 siglongjmp + spill across read().
fs.writeFileSync(path.join(srcDir, 'libtest_rt3.c'), `
#define _GNU_SOURCE
#include <signal.h>
#include <setjmp.h>

static volatile sig_atomic_t g_so_sig_cnt = 0;
static sigjmp_buf *g_so_jb = 0;

void so_sig_handler(int sig) {
    if (sig == SIGINT) g_so_sig_cnt++;
    if (g_so_jb) {
        sigjmp_buf *jb = g_so_jb;
        g_so_jb = 0;
        siglongjmp(*jb, 66);
    }
}

int so_get_cnt(void) { return (int)g_so_sig_cnt; }
void so_set_jb(sigjmp_buf *jb) { g_so_jb = jb; }
`);

fs.writeFileSync(path.join(srcDir, 'test_rt3.c'), `
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <setjmp.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <dlfcn.h>

static volatile sig_atomic_t g_alrm = 0;
static volatile sig_atomic_t g_chld_reaped = 0, g_chld_code = -1;
static volatile sig_atomic_t g_usr1 = 0, g_usr2 = 0;
static sigjmp_buf g_nest_jb;

static void on_sigalrm(int sig) { if (sig == SIGALRM) g_alrm++; }

static void on_sigchld(int sig) {
    (void)sig;
    int st = 0;
    pid_t p;
    while ((p = waitpid(-1, &st, WNOHANG)) > 0) {
        g_chld_reaped++;
        if (WIFEXITED(st)) g_chld_code = WEXITSTATUS(st);
    }
}

static void on_usr1(int sig) { if (sig == SIGUSR1) g_usr1++; }

static void on_nest_u1(int sig) { (void)sig; g_usr1++; raise(SIGUSR2); }
static void on_nest_u2(int sig) { (void)sig; g_usr2++; siglongjmp(g_nest_jb, 99); }

__attribute__((noinline))
static int add_read_spill(int fd, int a, int b) {
    char c = 0;
    return a + (int)read(fd, &c, 1) + b + (int)c;
}

int main(int argc, char **argv) {
    if (argc < 2) return 99;
    if (strcmp(argv[1], "alarm") == 0) {
        struct sigaction sa = {0};
        sa.sa_handler = on_sigalrm;
        sa.sa_flags = SA_RESTART;
        if (sigaction(SIGALRM, &sa, NULL) != 0) return 1;
        struct itimerval it;
        memset(&it, 0xaa, sizeof(it));
        it.it_interval.tv_sec = 0; it.it_interval.tv_usec = 0;
        it.it_value.tv_sec = 0; it.it_value.tv_usec = 30000;
        if (setitimer(ITIMER_REAL, &it, NULL) != 0) return 2;
        int pr = pause();
        int perr = errno;
        printf("ALARM_OK:%d,%d,%d\\n", pr, perr, (int)g_alrm);
        return (pr == -1 && perr == EINTR && g_alrm == 1) ? 0 : 3;
    }
    if (strcmp(argv[1], "sigchld") == 0) {
        struct sigaction sa = {0};
        sa.sa_handler = on_sigchld;
        if (sigaction(SIGCHLD, &sa, NULL) != 0) return 1;
        pid_t pid = fork();
        if (pid < 0) return 2;
        if (pid == 0) {
            struct timespec ts = { .tv_sec = 0, .tv_nsec = 20000000 };
            nanosleep(&ts, NULL);
            _exit(42);
        }
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 500000000 };
        nanosleep(&ts, NULL);
        printf("SIGCHLD_OK:%d,%d\\n", (int)g_chld_reaped, (int)g_chld_code);
        return (g_chld_reaped == 1 && g_chld_code == 42) ? 0 : 3;
    }
    if (strcmp(argv[1], "fork_pending") == 0) {
        struct sigaction sa = {0};
        sa.sa_handler = on_usr1;
        if (sigaction(SIGUSR1, &sa, NULL) != 0) return 1;
        sigset_t blk;
        sigemptyset(&blk); sigaddset(&blk, SIGUSR1);
        if (sigprocmask(SIG_BLOCK, &blk, NULL) != 0) return 2;
        raise(SIGUSR1);
        pid_t pid = fork();
        if (pid < 0) return 3;
        if (pid == 0) {
            sigprocmask(SIG_UNBLOCK, &blk, NULL);
            if (g_usr1 != 0) _exit(10);
            raise(SIGUSR1);
            _exit(g_usr1 == 1 ? 0 : 11);
        }
        int st = 0;
        if (waitpid(pid, &st, 0) != pid) return 4;
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) return 5;
        sigprocmask(SIG_UNBLOCK, &blk, NULL);
        printf("FORK_PENDING_OK:%d\\n", (int)g_usr1);
        return (g_usr1 == 1) ? 0 : 6;
    }
    if (strcmp(argv[1], "nested_longjmp") == 0) {
        struct sigaction s1 = {0}, s2 = {0};
        s1.sa_handler = on_nest_u1;
        s2.sa_handler = on_nest_u2;
        if (sigaction(SIGUSR1, &s1, NULL) != 0) return 1;
        if (sigaction(SIGUSR2, &s2, NULL) != 0) return 2;
        int r = sigsetjmp(g_nest_jb, 1);
        if (r == 0) { raise(SIGUSR1); return 3; }
        s1.sa_handler = on_usr1;
        sigaction(SIGUSR1, &s1, NULL);
        raise(SIGUSR1);
        printf("NESTED_LJ_OK:%d,%d,%d\\n", r, (int)g_usr1, (int)g_usr2);
        return (r == 99 && g_usr1 == 2 && g_usr2 == 1) ? 0 : 4;
    }
    if (strcmp(argv[1], "so_handler") == 0) {
        void *h = dlopen("libtest_rt3.so", RTLD_NOW);
        if (!h) return 1;
        void (*sh)(int) = (void (*)(int))dlsym(h, "so_sig_handler");
        int (*get_cnt)(void) = (int (*)(void))dlsym(h, "so_get_cnt");
        void (*set_jb)(sigjmp_buf *) = (void (*)(sigjmp_buf *))dlsym(h, "so_set_jb");
        if (!sh || !get_cnt || !set_jb) return 2;
        struct sigaction sa = {0};
        sa.sa_handler = sh;
        if (sigaction(SIGINT, &sa, NULL) != 0) return 3;
        int r = sigsetjmp(g_nest_jb, 1);
        if (r != 0) {
            int cnt = get_cnt();
            printf("SO_HANDLER_OK:%d,%d\\n", r, cnt);
            dlclose(h);
            return (r == 66 && cnt == 1) ? 0 : 4;
        }
        set_jb(&g_nest_jb);
        write(1, "READY\\n", 6);
        char c;
        read(0, &c, 1);
        return 5;
    }
    if (strcmp(argv[1], "spill_sjlj") == 0) {
        int pfd[2];
        if (pipe(pfd) != 0) return 1;
        pid_t pid = fork();
        if (pid == 0) {
            close(pfd[0]);
            struct timespec ts = { .tv_sec = 0, .tv_nsec = 15000000 };
            nanosleep(&ts, NULL);
            write(pfd[1], "A", 1);
            _exit(0);
        }
        close(pfd[1]);
        int val = add_read_spill(pfd[0], 10, 20);
        close(pfd[0]);
        waitpid(pid, NULL, 0);
        printf("SPILL_SJLJ_OK:%d\\n", val);
        return (val == 96) ? 0 : 2;
    }
    return 98;
}
`);

// 7. Round-4 (5-agent audit): ABI canaries (statfs/fstatfs/wait4/sigaltstack/times/sysinfo),
//    multi-signal LIFO mask restoration, sigtimedwait (pending + EAGAIN timeout), periodic setitimer,
//    SIG_DFL SIGPIPE child kill, process-group kill(0), and sigsetjmp single-evaluation.
fs.writeFileSync(path.join(srcDir, 'test_rt4.c'), `
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <setjmp.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <sys/time.h>
#include <sys/statfs.h>
#include <sys/resource.h>
#include <sys/times.h>
#include <sys/sysinfo.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/wait.h>

static volatile sig_atomic_t g_ticks = 0;
static volatile sig_atomic_t g_u1 = 0, g_u2 = 0, g_reraise_cnt = 0;

static void on_tick(int sig) { if (sig == SIGALRM) g_ticks++; }
static void on_u1(int sig) { if (sig == SIGUSR1) g_u1++; }
static void on_u2(int sig) { if (sig == SIGUSR2) g_u2++; }
static void on_u2_with_write(int sig) {
    if (sig == SIGUSR2) {
        g_u2++;
        (void)write(1, "U2", 2);
    }
}
static void on_reraise_u1(int sig) {
    if (sig == SIGUSR1) {
        g_reraise_cnt++;
        if (g_reraise_cnt == 1) raise(SIGUSR1); // blocked now, must fire immediately on sigreturn!
    }
}

int main(int argc, char **argv) {
    if (argc < 2) return 99;

    if (strcmp(argv[1], "abi_canaries") == 0) {
        struct { struct statfs sf; unsigned long canary; } sbox;
        sbox.canary = 0xdeadbeefUL;
        if (statfs("/", &sbox.sf) != 0) return 1;
        if (sbox.canary != 0xdeadbeefUL || sbox.sf.f_bsize == 0 || sbox.sf.f_namelen == 0) return 2;
        int fd = open("/", O_RDONLY);
        if (fd < 0) return 3;
        sbox.canary = 0xcafebabeUL;
        if (fstatfs(fd, &sbox.sf) != 0) return 4;
        close(fd);
        if (sbox.canary != 0xcafebabeUL) return 5;

        struct { struct tms tm; unsigned long canary; } tbox;
        tbox.canary = 0x55aa55aaUL;
        (void)times(&tbox.tm);
        if (tbox.canary != 0x55aa55aaUL) return 6;

        struct { stack_t oss; unsigned long canary; } kbox;
        kbox.canary = 0x13572468UL;
        if (sigaltstack(NULL, &kbox.oss) != 0 || kbox.canary != 0x13572468UL) return 7;

        struct { struct sysinfo si; unsigned long canary; } ibox;
        ibox.canary = 0x24681357UL;
        if (sysinfo(&ibox.si) != 0 || ibox.canary != 0x24681357UL) return 8;

        struct { struct rusage ru; unsigned long canary; } rbox;
        pid_t pid = fork();
        if (pid < 0) return 9;
        if (pid == 0) _exit(7);
        int st = 0;
        rbox.canary = 0x87654321UL;
        if (wait4(pid, &st, 0, &rbox.ru) != pid) return 10;
        if (rbox.canary != 0x87654321UL || !WIFEXITED(st) || WEXITSTATUS(st) != 7) return 11;
        printf("ABI_CANARIES_OK:%lu,%lu\\n", sbox.sf.f_bsize, sbox.sf.f_namelen);
        return 0;
    }

    if (strcmp(argv[1], "multi_sig_lifo") == 0) {
        struct sigaction s1 = {0}, s2 = {0};
        s1.sa_handler = on_u1;
        s2.sa_handler = on_u2;
        if (sigaction(SIGUSR1, &s1, NULL) != 0) return 1;
        if (sigaction(SIGUSR2, &s2, NULL) != 0) return 2;
        sigset_t both, cur;
        sigemptyset(&both); sigaddset(&both, SIGUSR1); sigaddset(&both, SIGUSR2);
        if (sigprocmask(SIG_BLOCK, &both, NULL) != 0) return 3;
        raise(SIGUSR1);
        raise(SIGUSR2);
        if (g_u1 != 0 || g_u2 != 0) return 4;
        // Unblock BOTH simultaneously -> kernel queues 2 signals in one exit!
        if (sigprocmask(SIG_UNBLOCK, &both, NULL) != 0) return 5;
        if (g_u1 != 1 || g_u2 != 1) return 6;
        // Verify NEITHER signal was left permanently blocked by FIFO mask corruption!
        if (sigprocmask(SIG_SETMASK, NULL, &cur) != 0) return 7;
        if (sigismember(&cur, SIGUSR1) || sigismember(&cur, SIGUSR2)) return 8;
        raise(SIGUSR1);
        raise(SIGUSR2);
        printf("MULTI_SIG_LIFO_OK:%d,%d\\n", (int)g_u1, (int)g_u2);
        return (g_u1 == 2 && g_u2 == 2) ? 0 : 9;
    }

    if (strcmp(argv[1], "sigtimedwait") == 0) {
        sigset_t blk;
        sigemptyset(&blk); sigaddset(&blk, SIGUSR1);
        if (sigprocmask(SIG_BLOCK, &blk, NULL) != 0) return 1;
        kill(getpid(), SIGUSR1);
        siginfo_t si = {0};
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 20000000 };
        int s1 = sigtimedwait(&blk, &si, &ts);
        if (s1 != SIGUSR1 || si.si_signo != SIGUSR1 || si.si_pid != getpid()) return 2;
        int s2 = sigtimedwait(&blk, &si, &ts);
        int e2 = errno;
        printf("SIGTIMEDWAIT_OK:%d,%d,%d,%d\\n", s1, (int)si.si_pid, s2, e2);
        return (s1 == SIGUSR1 && s2 == -1 && e2 == EAGAIN) ? 0 : 3;
    }

    if (strcmp(argv[1], "periodic_alrm") == 0) {
        struct sigaction sa = {0};
        sa.sa_handler = on_tick;
        if (sigaction(SIGALRM, &sa, NULL) != 0) return 1;
        struct itimerval it = { .it_interval = {0, 15000}, .it_value = {0, 15000} };
        if (setitimer(ITIMER_REAL, &it, NULL) != 0) return 2;
        while (g_ticks < 3) pause();
        struct itimerval zero = {0}, old = {0};
        if (setitimer(ITIMER_REAL, &zero, &old) != 0) return 3;
        printf("PERIODIC_ALRM_OK:%d\\n", (int)g_ticks);
        return (g_ticks >= 3) ? 0 : 4;
    }

    if (strcmp(argv[1], "dfl_sigpipe") == 0) {
        pid_t pid = fork();
        if (pid < 0) return 1;
        if (pid == 0) {
            int pfd[2];
            if (pipe(pfd) != 0) _exit(10);
            close(pfd[0]);
            write(pfd[1], "x", 1);
            _exit(11);
        }
        int st = 0;
        if (waitpid(pid, &st, 0) != pid) return 2;
        printf("DFL_SIGPIPE:%d,%d\\n", WIFSIGNALED(st), WTERMSIG(st));
        return (WIFSIGNALED(st) && WTERMSIG(st) == SIGPIPE) ? 0 : 3;
    }

    if (strcmp(argv[1], "pgrp_kill") == 0) {
        struct sigaction sa = {0};
        sa.sa_handler = on_u1;
        if (sigaction(SIGUSR1, &sa, NULL) != 0) return 1;
        int pfd[2];
        if (pipe(pfd) != 0) return 2;
        pid_t pid = fork();
        if (pid < 0) return 3;
        if (pid == 0) {
            close(pfd[0]);
            write(pfd[1], "R", 1);
            close(pfd[1]);
            pause();
            _exit(g_u1 == 1 ? 0 : 20);
        }
        close(pfd[1]);
        char c;
        if (read(pfd[0], &c, 1) != 1) return 4;
        close(pfd[0]);
        if (kill(0, SIGUSR1) != 0) return 5;
        int st = 0;
        if (waitpid(pid, &st, 0) != pid) return 6;
        printf("PGRP_KILL:%d,%d\\n", (int)g_u1, WIFEXITED(st) ? WEXITSTATUS(st) : -1);
        return (g_u1 == 1 && WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : 7;
    }

    if (strcmp(argv[1], "sigsetjmp_once") == 0) {
        sigjmp_buf envs[3];
        volatile int idx = 0;
        int r = sigsetjmp(envs[idx++], 1);
        if (r == 0) {
            if (idx != 1) return 1; // must evaluate env ONCE!
            siglongjmp(envs[0], 33);
            return 2;
        }
        printf("SIGSETJMP_ONCE_OK:%d,%d\\n", r, idx);
        return (r == 33 && idx == 1) ? 0 : 3;
    }

    if (strcmp(argv[1], "scm_rights") == 0) {
        int sv[2], pfd[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return 1;
        if (pipe(pfd) != 0) return 2;
        if (write(pfd[1], "FD_PASS_OK", 10) != 10) return 3;
        close(pfd[1]);
        char byte = 'X';
        struct iovec iov = { .iov_base = &byte, .iov_len = 1 };
        union { char buf[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } cu;
        memset(&cu, 0, sizeof(cu));
        struct msghdr smsg = {0};
        smsg.msg_iov = &iov; smsg.msg_iovlen = 1;
        smsg.msg_control = cu.buf; smsg.msg_controllen = sizeof(cu.buf);
        struct cmsghdr *cmsg = CMSG_FIRSTHDR(&smsg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cmsg), &pfd[0], sizeof(int));
        if (sendmsg(sv[0], &smsg, 0) != 1) return 4;
        close(pfd[0]);
        char rbyte = 0;
        struct iovec riov = { .iov_base = &rbyte, .iov_len = 1 };
        union { char buf[CMSG_SPACE(sizeof(int))]; struct cmsghdr align; } rcu;
        memset(&rcu, 0, sizeof(rcu));
        struct msghdr rmsg = {0};
        rmsg.msg_iov = &riov; rmsg.msg_iovlen = 1;
        rmsg.msg_control = rcu.buf; rmsg.msg_controllen = sizeof(rcu.buf);
        if (recvmsg(sv[1], &rmsg, 0) != 1 || rbyte != 'X') return 5;
        struct cmsghdr *rc = CMSG_FIRSTHDR(&rmsg);
        if (!rc || rc->cmsg_level != SOL_SOCKET || rc->cmsg_type != SCM_RIGHTS) return 6;
        int got_fd = -1;
        memcpy(&got_fd, CMSG_DATA(rc), sizeof(int));
        if (got_fd < 0) return 7;
        char msg[16] = {0};
        if (read(got_fd, msg, 10) != 10) return 8;
        close(got_fd); close(sv[0]); close(sv[1]);
        printf("SCM_RIGHTS_OK:%s\\n", msg);
        return (strcmp(msg, "FD_PASS_OK") == 0) ? 0 : 9;
    }

    if (strcmp(argv[1], "waitid_siginfo") == 0) {
        pid_t pid = fork();
        if (pid < 0) return 1;
        if (pid == 0) _exit(53);
        siginfo_t si = {0};
        if (waitid(P_PID, (id_t)pid, &si, WEXITED) != 0) return 2;
        printf("WAITID_OK:%d,%d,%d\\n", si.si_signo, (int)si.si_pid, si.si_status);
        return (si.si_signo == SIGCHLD && si.si_pid == pid && si.si_status == 53) ? 0 : 3;
    }

    if (strcmp(argv[1], "preadv_lseek") == 0) {
        int fd = open("/tmp/rt4_pv.bin", O_RDWR | O_CREAT | O_TRUNC, 0600);
        if (fd < 0) return 1;
        struct iovec wv[2] = { { "HELLO_", 6 }, { "WORLD!", 6 } };
        if (pwritev(fd, wv, 2, 16) != 12) return 2;
        char a[7] = {0}, b[7] = {0};
        struct iovec rv[2] = { { a, 6 }, { b, 6 } };
        if (preadv(fd, rv, 2, 16) != 12) return 3;
        off_t pos = lseek(fd, 16, SEEK_SET);
        close(fd);
        unlink("/tmp/rt4_pv.bin");
        printf("PREADV_OK:%s%s,%lld\\n", a, b, (long long)pos);
        return (strcmp(a, "HELLO_") == 0 && strcmp(b, "WORLD!") == 0 && pos == 16) ? 0 : 4;
    }

    if (strcmp(argv[1], "sock_trunc") == 0) {
        int sv[2];
        if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0) return 1;
        struct timeval tv_in;
        memset(&tv_in, 0xaa, sizeof(tv_in)); // poison padding
        tv_in.tv_sec = 0; tv_in.tv_usec = 50000;
        if (setsockopt(sv[0], SOL_SOCKET, SO_RCVTIMEO, &tv_in, sizeof(tv_in)) != 0) return 2;
        struct { struct timeval tv; unsigned long canary; } tbox;
        tbox.canary = 0xfeedfaceUL;
        socklen_t tlen = sizeof(tbox.tv);
        if (getsockopt(sv[0], SOL_SOCKET, SO_RCVTIMEO, &tbox.tv, &tlen) != 0) return 3;
        if (tbox.canary != 0xfeedfaceUL || tbox.tv.tv_usec != 50000) return 4;
        // Truncated getsockname must NOT overwrite canary past caller buffer!
        struct { char small[2]; unsigned long canary; } sbox;
        sbox.canary = 0xdeadc0deUL;
        socklen_t slen = sizeof(sbox.small);
        if (getsockname(sv[0], (struct sockaddr *)sbox.small, &slen) != 0) return 5;
        if (sbox.canary != 0xdeadc0deUL) return 6;
        close(sv[0]); close(sv[1]);
        printf("SOCK_TRUNC_OK:%ld\\n", (long)tbox.tv.tv_usec);
        return 0;
    }

    if (strcmp(argv[1], "multi_sig_syscall") == 0) {
        struct sigaction s1 = {0}, s2 = {0};
        s1.sa_handler = on_u1;
        s2.sa_handler = on_u2_with_write;
        if (sigaction(SIGUSR1, &s1, NULL) != 0 || sigaction(SIGUSR2, &s2, NULL) != 0) return 1;
        sigset_t both, cur;
        sigemptyset(&both); sigaddset(&both, SIGUSR1); sigaddset(&both, SIGUSR2);
        if (sigprocmask(SIG_BLOCK, &both, NULL) != 0) return 2;
        raise(SIGUSR1);
        raise(SIGUSR2);
        if (sigprocmask(SIG_UNBLOCK, &both, NULL) != 0) return 3;
        if (sigprocmask(SIG_SETMASK, NULL, &cur) != 0) return 4;
        if (sigismember(&cur, SIGUSR1) || sigismember(&cur, SIGUSR2)) return 5;
        printf(":MULTI_SYSCALL_OK:%d,%d\\n", (int)g_u1, (int)g_u2);
        return (g_u1 == 1 && g_u2 == 1) ? 0 : 6;
    }

    if (strcmp(argv[1], "sigreturn_pending") == 0) {
        struct sigaction sa = {0};
        sa.sa_handler = on_reraise_u1; // NOT SA_NODEFER!
        if (sigaction(SIGUSR1, &sa, NULL) != 0) return 1;
        raise(SIGUSR1);
        // Must ALREADY be 2 immediately upon return without needing another syscall!
        int immediate = (int)g_reraise_cnt;
        printf("SIGRET_PEND_OK:%d\\n", immediate);
        return (immediate == 2) ? 0 : 2;
    }

    if (strcmp(argv[1], "cmsg_err_and_opt") == 0) {
        int sv[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return 1;
        char byte = 'Z';
        struct iovec iov = { .iov_base = &byte, .iov_len = 1 };
        struct msghdr smsg = {0};
        smsg.msg_iov = &iov; smsg.msg_iovlen = 1;
        // NULL msg_control with non-zero len -> EFAULT
        smsg.msg_control = NULL; smsg.msg_controllen = 16;
        if (sendmsg(sv[0], &smsg, 0) != -1 || errno != EFAULT) return 2;
        // Malformed cmsg_len < 12 -> EINVAL
        char bad[16] = {0};
        smsg.msg_control = bad; smsg.msg_controllen = 16;
        if (sendmsg(sv[0], &smsg, 0) != -1 || errno != EINVAL) return 3;
        // Small getsockopt SO_RCVTIMEO buffer must NOT overflow canary
        struct { char small[4]; unsigned long canary; } obox;
        obox.canary = 0xabcdef01UL;
        socklen_t olen = 4;
        if (getsockopt(sv[0], SOL_SOCKET, SO_RCVTIMEO, obox.small, &olen) != 0) return 4;
        if (obox.canary != 0xabcdef01UL || olen != 4) return 5;
        close(sv[0]); close(sv[1]);
        printf("CMSG_ERR_OPT_OK\\n");
        return 0;
    }

    return 98;
}
`);

// Shared library loaded with RTLD_LOCAL to verify self-GOT (GOT.func + GOT.mem) and path normalization
fs.writeFileSync(path.join(srcDir, 'liblocal_got.c'), `
int local_var = 1234;
int local_helper(int x) { return x + local_var; }
int local_call_via_got(int x) {
    int (*volatile fp)(int) = local_helper;
    int *volatile vp = &local_var;
    if (!fp || !vp) return -1;
    return fp(x) + *vp;
}
`);

// Round-4 (Our-Glue 5-agent audit) C torture tests (static binary)
fs.writeFileSync(path.join(srcDir, 'test_rt5.c'), `
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <inttypes.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <dlfcn.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <asm/bitsperlong.h>

static int g_ctor_ran = 0;
__attribute__((constructor)) static void my_static_ctor(void) {
    g_ctor_ran = 42;
}

static void *dummy_thr(void *p) { return p; }

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "";

    if (strcmp(mode, "static_ctors_and_headers") == 0) {
        if (g_ctor_ran != 42) return 1;
        if (__BITS_PER_LONG != 32) return 2;
#if !defined(__linux__) || !defined(__unix__)
        return 3;
#endif
        intptr_t v = (intptr_t)123456;
        char fbuf[32];
        snprintf(fbuf, sizeof(fbuf), "%" PRIdPTR, v);
        if (strcmp(fbuf, "123456") != 0) return 4;
        pthread_t th;
        int rc = pthread_create(&th, NULL, dummy_thr, (void *)(uintptr_t)0x55);
        if (rc != 0) return 5;
        void *rv = NULL;
        if (pthread_join(th, &rv) != 0 || (uintptr_t)rv != 0x55) return 6;
        printf("CTORS_HDR_OK:%d,%d,%s,1\\n", g_ctor_ran, __BITS_PER_LONG, fbuf);
        return 0;
    }

    if (strcmp(mode, "getcwd_no_clobber") == 0) {
        char buf[128];
        memset(buf, 0x5a, sizeof(buf));
        if (!getcwd(buf, sizeof(buf))) return 1;
        size_t len = strlen(buf);
        for (size_t i = len + 1; i < sizeof(buf); ++i) {
            if ((unsigned char)buf[i] != 0x5a) return 2;
        }
        int sv[2];
        if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) != 0) return 3;
        const char *msg = "hello_trunc";
        if (send(sv[0], msg, strlen(msg), 0) != (ssize_t)strlen(msg)) return 4;
        char rbuf[32];
        memset(rbuf, 0x6b, sizeof(rbuf));
        ssize_t n = recvfrom(sv[1], rbuf, 0, MSG_PEEK | MSG_TRUNC, NULL, NULL);
        if (n != (ssize_t)strlen(msg)) return 5;
        for (size_t i = 0; i < sizeof(rbuf); ++i) {
            if ((unsigned char)rbuf[i] != 0x6b) return 6;
        }
        close(sv[0]); close(sv[1]);
        printf("GETCWD_RECV0_OK:%zu,%zd\\n", len, n);
        return 0;
    }

    if (strcmp(mode, "map_shared_msync_ro") == 0) {
        int fd = open("/tmp/shm_r4.bin", O_CREAT | O_TRUNC | O_RDWR, 0600);
        if (fd < 0) return 1;
        if (write(fd, "AAAAAAAA", 8) != 8) return 2;
        char *rw = (char *)mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (rw == MAP_FAILED) return 3;
        char *ro = (char *)mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
        if (ro == MAP_FAILED) return 4;
        memcpy(rw, "BBBBBBBB", 8);
        if (msync(rw, 4096, MS_SYNC) != 0) return 5;
        // Unmapping PROT_READ MAP_SHARED must NOT overwrite "BBBBBBBB" with stale "AAAAAAAA"!
        if (munmap(ro, 4096) != 0) return 6;
        char check[9] = {0};
        if (pread(fd, check, 8, 0) != 8) return 7;
        munmap(rw, 4096);
        close(fd);
        printf("SHM_RO_OK:%s\\n", check);
        return 0;
    }

    if (strcmp(mode, "execve_long_arg") == 0) {
        if (argc >= 3 && strcmp(argv[2], "child") == 0) {
            size_t alen = argc >= 4 ? strlen(argv[3]) : 0;
            int ok = (alen == 3500 && argv[3][0] == 'Y' && argv[3][3499] == 'Z');
            printf("EXEC_LONG_OK:%zu,%d\\n", alen, ok);
            return ok ? 0 : 10;
        }
        char *bige = (char *)malloc(8 + 6001);
        memcpy(bige, "BIG_ENV=", 8);
        memset(bige + 8, 'X', 6000);
        bige[8 + 5999] = 'Z';
        bige[8 + 6000] = '\\0';
        char *biga = (char *)malloc(3501);
        memset(biga, 'Y', 3500);
        biga[3499] = 'Z';
        biga[3500] = '\\0';
        char *nargv[] = { "/bin/test_rt5", "execve_long_arg", "child", biga, NULL };
        char *nenvp[] = { bige, NULL };
        execve("/bin/test_rt5", nargv, nenvp);
        return 11;
    }

    if (strcmp(mode, "rtld_local_got") == 0) {
        void *h1 = dlopen("/lib/wasm32//./liblocal_got.so", RTLD_NOW | RTLD_LOCAL);
        if (!h1) return 1;
        void *h2 = dlopen("/lib/wasm32/liblocal_got.so", RTLD_NOW | RTLD_LOCAL);
        if (!h2 || h1 != h2) return 2;
        int (*fn)(int) = (int (*)(int))dlsym(h1, "local_call_via_got");
        if (!fn) return 3;
        int r = fn(10);
        dlclose(h2);
        dlclose(h1);
        printf("RTLD_LOCAL_OK:%d\\n", r);
        return 0;
    }

    return 97;
}
`);

// Round-4 C++ static constructor + cxx_wrapper trailing flags / --sysroot / -pthread test
fs.writeFileSync(path.join(srcDir, 'test_rt5_cpp.cpp'), `
#include <cstdio>
#include <string>
struct GlobalInit {
    int v;
    std::string s;
    GlobalInit() : v(MY_TRAIL_VAL), s("STATIC_CTOR_OK") {}
};
static GlobalInit g_init;
int main() {
    std::printf("%s:%d\\n", g_init.s.c_str(), g_init.v);
    return (g_init.v == 77 && g_init.s == "STATIC_CTOR_OK") ? 0 : 1;
}
`);

// Shared library whose constructor calls exit_group(73) (verifies loadLibrary does not swallow Exit)
fs.writeFileSync(path.join(srcDir, 'libctor_exit.c'), `
#include <stdint.h>
__attribute__((import_module("vmia"), import_name("syscall")))
extern int64_t vmia_syscall(int64_t nr, int64_t a0, int64_t a1, int64_t a2, int64_t a3, int64_t a4, int64_t a5);
__attribute__((constructor)) static void exit_in_ctor(void) {
    (void)vmia_syscall(94 /* NR_EXIT_GROUP */, 73, 0, 0, 0, 0, 0);
}
int dummy_ctor_exit(void) { return 0; }
`);

// Round-5 (Our-Glue 5-agent audit) C torture tests
fs.writeFileSync(path.join(srcDir, 'test_rt6.c'), `
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <dlfcn.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <net/if.h>

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "";

    if (strcmp(mode, "envp_and_long_execve") == 0) {
        if (argc >= 3 && strcmp(argv[2], "child") == 0) {
            const char *ev = getenv("BIG_ENV");
            size_t elen = ev ? strlen(ev) : 0;
            size_t alen = argc >= 4 ? strlen(argv[3]) : 0;
            int ok = (elen == 6000 && ev[0] == 'X' && ev[5999] == 'Z' &&
                      alen == 6000 && argv[3][0] == 'Y' && argv[3][5999] == 'W');
            printf("ENV_LONG_OK:%zu,%zu,%d\\n", elen, alen, ok);
            return ok ? 0 : 10;
        }
        const char *init_e = getenv("FOOBAR");
        if (!init_e || strcmp(init_e, "hello_env") != 0) return 9;
        char *bige = (char *)malloc(8 + 6001);
        memcpy(bige, "BIG_ENV=", 8);
        memset(bige + 8, 'X', 6000);
        bige[8 + 5999] = 'Z';
        bige[8 + 6000] = '\\0';
        char *biga = (char *)malloc(6001);
        memset(biga, 'Y', 6000);
        biga[5999] = 'W';
        biga[6000] = '\\0';
        char *nargv[] = { "/bin/test_rt6", "envp_and_long_execve", "child", biga, NULL };
        char *nenvp[] = { bige, NULL };
        execve("/bin/test_rt6", nargv, nenvp);
        return 11;
    }

    if (strcmp(mode, "dlopen_empty_and_ctor_exit") == 0) {
        if (dlopen("", RTLD_NOW) != NULL) return 1;
        // Loading libctor_exit.so must terminate with status 73, NOT return NULL!
        (void)dlopen("/lib/wasm32/libctor_exit.so", RTLD_NOW | RTLD_GLOBAL);
        return 2;
    }

    if (strcmp(mode, "ioctl_ifreq_no_overflow") == 0) {
        int s = socket(AF_INET, SOCK_DGRAM, 0);
        if (s < 0) return 1;
        struct { struct ifreq ifr; uint64_t canary; } box;
        memset(&box.ifr, 0, sizeof(box.ifr));
        strcpy(box.ifr.ifr_name, "lo");
        box.canary = 0x1122334455667788ULL;
        (void)ioctl(s, SIOCGIFFLAGS, &box.ifr);
        close(s);
        if (box.canary != 0x1122334455667788ULL) return 2;
        printf("IOCTL_IFREQ_OK:%zu\\n", sizeof(struct ifreq));
        return 0;
    }

    if (strcmp(mode, "shm_ftruncate_and_no_lowfd") == 0) {
        int fd = open("/tmp/shm_r5.bin", O_CREAT | O_TRUNC | O_RDWR, 0600);
        if (fd < 0) return 1;
        // File is initially 0 bytes (got == 0 at mmap time); grow via ftruncate!
        char *p = (char *)mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) return 2;
        int next_fd = open("/tmp/shm_r5.bin", O_RDONLY);
        if (next_fd != fd + 1) return 3; // mmap's internal dup must NOT steal fd + 1!
        close(next_fd);
        if (ftruncate(fd, 16) != 0) return 4;
        memcpy(p, "FTRUNC_SHM_OK123", 16);
        if (msync(p, 4096, MS_SYNC) != 0) return 5;
        char chk[17] = {0};
        if (pread(fd, chk, 16, 0) != 16) return 6;
        munmap(p, 4096);
        close(fd);
        printf("SHM_FTRUNC_OK:%s\\n", chk);
        return 0;
    }

    return 96;
}
`);

// Round-5 C++ test: SIZE_MAX type matches size_t (std::min), quoted space macro, split -Wl,-soname, -pedantic
fs.writeFileSync(path.join(srcDir, 'test_rt6_cpp.cpp'), `
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
int main() {
    std::size_t n = 123;
    std::size_t m = std::min(n, SIZE_MAX);
    const char *s = QUOTED_STR;
    std::printf("CXX_R5_OK:%zu,%s\\n", m, s);
    return (m == 123 && std::strcmp(s, "hello world") == 0) ? 0 : 1;
}
`);

// Test 47 + 56: C++ .so whose constructor throws a custom exception + cross-DSO dynamic_cast & generic_category
fs.writeFileSync(path.join(srcDir, 'libctor_throw.cpp'), `
#include <exception>
#include <system_error>
struct SoCtorErr : public std::exception {
    const char *what() const noexcept override { return "SO_CTOR_BOOM"; }
};
struct Thrower {
    Thrower() { throw SoCtorErr(); }
};
static Thrower g_thrower;
extern "C" int libctor_throw_dummy() { return 1; }
`);

fs.writeFileSync(path.join(srcDir, 'libcpp_rtti.cpp'), `
#include <system_error>
struct Base { virtual ~Base() = default; virtual int id() const = 0; };
struct Derived : public Base { int id() const override { return 99; } };
extern "C" Base *make_so_derived() {
    static Derived d; // exercises __cxa_guard_acquire/release
    return &d;
}
extern "C" const std::error_category *so_generic_cat() {
    return &std::generic_category();
}
`);

fs.writeFileSync(path.join(srcDir, 'test_ctor_throw.cpp'), `
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <exception>
#include <system_error>
struct Base { virtual ~Base() = default; virtual int id() const = 0; };
struct Other : public Base { int id() const override { return 1; } };
int main() {
    // 1. Cross-DSO ctor throw caught as std::exception
    try {
        (void)dlopen("/lib/wasm32/libctor_throw.so", RTLD_NOW | RTLD_GLOBAL);
        return 1;
    } catch (const std::exception &e) {
        if (std::strcmp(e.what(), "SO_CTOR_BOOM") != 0) return 2;
    }
    // 2. Cross-DSO dynamic_cast + unified std::generic_category() singleton + __cxa_guard
    void *h = dlopen("/lib/wasm32/libcpp_rtti.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h) return 3;
    auto mk = reinterpret_cast<Base *(*)()>(dlsym(h, "make_so_derived"));
    auto gc = reinterpret_cast<const std::error_category *(*)()>(dlsym(h, "so_generic_cat"));
    if (!mk || !gc) return 4;
    Base *b = mk();
    if (!b || b->id() != 99) return 5;
    if (dynamic_cast<Other *>(b) != nullptr) return 6;
    if (gc() != &std::generic_category()) return 7;
    std::printf("CTOR_THROW_OK:SO_CTOR_BOOM,RTTI_OK\\n");
    return 0;
}
`);

// Test 48: Two .so libs exporting same_sym() for RTLD_LOCAL -> RTLD_GLOBAL promotion + fork
fs.writeFileSync(path.join(srcDir, 'libpromo_a.c'), `int same_sym(void) { return 111; }\n`);
fs.writeFileSync(path.join(srcDir, 'libpromo_b.c'), `int same_sym(void) { return 222; }\n`);

// Test 51: NEEDED .so whose ctor uses malloc(), getenv(), and errno BEFORE main()
fs.writeFileSync(path.join(srcDir, 'libctor_libc.c'), `
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
static int g_so_ok = 0;
__attribute__((constructor)) static void so_init_check(void) {
    char *p = (char *)malloc(64);
    const char *e = getenv("CTOR_ENV");
    errno = 0;
    int fd = open("/definitely_missing_xyz", O_RDONLY);
    int saved_err = errno;
    if (p && e && strcmp(e, "LIVE_BEFORE_SO") == 0 && fd < 0 && saved_err == ENOENT) {
        g_so_ok = 1;
    }
    free(p);
}
int get_so_init_ok(void) { return g_so_ok; }
`);

fs.writeFileSync(path.join(srcDir, 'test_so_ctor_libc.c'), `
#include <stdio.h>
extern int get_so_init_ok(void);
int main(void) {
    int ok = get_so_init_ok();
    printf("SO_CTOR_LIBC_OK:%d\\n", ok);
    return ok == 1 ? 0 : 1;
}
`);

// Test 55: .so whose constructor calls execve() (verifies loadLibrary does not swallow ExecveReplaced)
fs.writeFileSync(path.join(srcDir, 'libctor_exec.c'), `
#include <unistd.h>
__attribute__((constructor)) static void exec_in_ctor(void) {
    char *argv[] = { "/bin/test_rt7", "exec_landed", NULL };
    char *envp[] = { "FROM_CTOR=1", NULL };
    execve("/bin/test_rt7", argv, envp);
}
int dummy_ctor_exec(void) { return 0; }
`);

// Round-6 stress tests: RTLD_LOCAL promote+fork, SysV msg, PIC snapshot, fork+MAP_SHARED, a_crash, ctor execve
fs.writeFileSync(path.join(srcDir, 'test_rt7.c'), `
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <dlfcn.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <sys/ipc.h>
#include <sys/msg.h>

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "";

    if (strcmp(mode, "rtld_promote_fork") == 0) {
        void *hA = dlopen("/lib/wasm32/libpromo_a.so", RTLD_NOW | RTLD_LOCAL);
        void *hB = dlopen("/lib/wasm32/libpromo_b.so", RTLD_NOW | RTLD_GLOBAL);
        if (!hA || !hB) return 1;
        // Promote A to RTLD_GLOBAL AFTER B is already global
        void *hA2 = dlopen("/lib/wasm32/libpromo_a.so", RTLD_NOW | RTLD_GLOBAL);
        if (hA2 != hA) return 2;
        int (*fnA)(void) = (int (*)(void))dlsym(hA, "same_sym");
        int (*fnDef)(void) = (int (*)(void))dlsym(RTLD_DEFAULT, "same_sym");
        if (!fnA || !fnDef || fnA() != 111 || fnDef() != 222) return 3;
        pid_t pid = fork();
        if (pid < 0) return 4;
        if (pid == 0) {
            int (*cDef)(void) = (int (*)(void))dlsym(RTLD_DEFAULT, "same_sym");
            int ok = (fnA() == 111 && fnDef() == 222 && cDef && cDef() == 222);
            _exit(ok ? 0 : 7);
        }
        int st = 0;
        if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) return 5;
        printf("PROMO_FORK_OK:%d,%d\\n", fnA(), fnDef());
        return 0;
    }

    if (strcmp(mode, "sysv_msg") == 0) {
        int qid = msgget(IPC_PRIVATE, IPC_CREAT | 0600);
        if (qid < 0) return 1;
        struct { long mtype; char mtext[16]; } sbuf;
        sbuf.mtype = 42;
        memcpy(sbuf.mtext, "MSG_ABI_64_OK!!", 16);
        if (msgsnd(qid, &sbuf, 16, 0) != 0) return 2;
        struct { struct { long mtype; char mtext[16]; } m; uint64_t canary; } rbox;
        memset(&rbox.m, 0, sizeof(rbox.m));
        rbox.canary = 0xdeadbeefcafebabeULL;
        ssize_t n = msgrcv(qid, &rbox.m, 16, 42, 0);
        if (n != 16 || rbox.m.mtype != 42 || memcmp(rbox.m.mtext, "MSG_ABI_64_OK!!", 16) != 0) return 3;
        if (rbox.canary != 0xdeadbeefcafebabeULL) return 4;
        printf("SYSV_MSG_OK:%ld,%s\\n", rbox.m.mtype, rbox.m.mtext);
        return 0;
    }

    if (strcmp(mode, "pic_snap_probe") == 0) {
        printf("SNAP_READY\\n");
        fflush(stdout);
        usleep(20000);
        for (int i = 0; i < 10; ++i) {
            (void)getpid();
        }
        printf("SNAP_SURVIVED\\n");
        return 0;
    }

    if (strcmp(mode, "fork_shm_no_clobber") == 0) {
        int fd = open("/tmp/fork_shm.bin", O_CREAT | O_TRUNC | O_RDWR, 0600);
        if (fd < 0) return 1;
        if (write(fd, "OLD_PARENT_DATA!", 16) != 16) return 2;
        char *p = (char *)mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) return 3;
        pid_t pid = fork();
        if (pid < 0) return 4;
        if (pid == 0) {
            memcpy(p, "CHILD_WROTE_THIS", 16);
            msync(p, 4096, MS_SYNC);
            _exit(0);
        }
        int st = 0;
        waitpid(pid, &st, 0);
        // Both printf() AND munmap() in the unmodified parent must NOT clobber child's MAP_SHARED data!
        printf("PARENT_LOG\\n");
        fflush(stdout);
        munmap(p, 4096);
        char chk[17] = {0};
        if (pread(fd, chk, 16, 0) != 16) return 5;
        printf("FORK_SHM_OK:%s\\n", chk);
        return 0;
    }

    if (strcmp(mode, "execve_ldpath") == 0) {
        if (argc >= 3 && strcmp(argv[2], "child") == 0) {
            void *h = dlopen("libextra_env.so", RTLD_NOW | RTLD_LOCAL);
            if (!h) return 1;
            int (*fn)(void) = (int (*)(void))dlsym(h, "same_sym");
            if (!fn || fn() != 111) return 2;
            printf("EXEC_LDPATH_OK:%d\\n", fn());
            return 0;
        }
        char *nargv[] = { "/bin/test_rt7", "execve_ldpath", "child", NULL };
        char *nenvp[] = { "LD_LIBRARY_PATH=/opt/dyn_extra", NULL };
        execve("/bin/test_rt7", nargv, nenvp);
        return 3;
    }

    if (strcmp(mode, "a_crash_trap") == 0) {
        // Trigger musl's a_crash() via double-free / abort
        abort();
        return 0;
    }

    if (strcmp(mode, "ctor_execve") == 0) {
        (void)dlopen("/lib/wasm32/libctor_exec.so", RTLD_NOW | RTLD_GLOBAL);
        return 9;
    }

    if (strcmp(mode, "exec_landed") == 0) {
        const char *e = getenv("FROM_CTOR");
        printf("CTOR_EXEC_OK:%s\\n", e ? e : "NONE");
        return (e && strcmp(e, "1") == 0) ? 0 : 8;
    }

    return 95;
}
`);

const libJmpPath = path.join(rootDir, 'lib', 'wasm32', 'libjmp.so');
const libRt3Path = path.join(rootDir, 'lib', 'wasm32', 'libtest_rt3.so');
const libLocalGotPath = path.join(rootDir, 'lib', 'wasm32', 'liblocal_got.so');
const libCtorExitPath = path.join(rootDir, 'lib', 'wasm32', 'libctor_exit.so');
const libCtorThrowPath = path.join(rootDir, 'lib', 'wasm32', 'libctor_throw.so');
const libCppRttiPath = path.join(rootDir, 'lib', 'wasm32', 'libcpp_rtti.so');
const libPromoAPath = path.join(rootDir, 'lib', 'wasm32', 'libpromo_a.so');
fs.mkdirSync(path.join(rootDir, 'opt', 'dyn_extra'), { recursive: true });
const libExtraEnvPath = path.join(rootDir, 'opt', 'dyn_extra', 'libextra_env.so');
const libPromoBPath = path.join(rootDir, 'lib', 'wasm32', 'libpromo_b.so');
const libCtorLibcPath = path.join(rootDir, 'lib', 'wasm32', 'libctor_libc.so');
const libCtorExecPath = path.join(rootDir, 'lib', 'wasm32', 'libctor_exec.so');
const binSjljPath = path.join(rootDir, 'bin', 'test_sjlj_sig');
const binTtyPath = path.join(rootDir, 'bin', 'test_tty_sigint');
const binRt2Path = path.join(rootDir, 'bin', 'test_rt2');
const binRt2CppPath = path.join(rootDir, 'bin', 'test_rt2_cpp');
const binRt3Path = path.join(rootDir, 'bin', 'test_rt3');
const binRt4Path = path.join(rootDir, 'bin', 'test_rt4');
const binRt5Path = path.join(rootDir, 'bin', 'test_rt5');
const binRt5CppPath = path.join(rootDir, 'bin', 'test_rt5_cpp');
const binRt6Path = path.join(rootDir, 'bin', 'test_rt6');
const binRt6CppPath = path.join(rootDir, 'bin', 'test_rt6_cpp');
const binCtorThrowPath = path.join(rootDir, 'bin', 'test_ctor_throw');
const binSoCtorLibcPath = path.join(rootDir, 'bin', 'test_so_ctor_libc');
const binRt7Path = path.join(rootDir, 'bin', 'test_rt7');
// Runs 57-61 (libc_whole_*): a program links and runs what Zig's bundled musl no longer has the source of (the
// strcasecmp and abs families, bzero), and setjmp/longjmp, whose exception tag no shared library supplies
// here: C and C++, with and without -pthread. The main thread also finds its own stack, static or
// position-independent (_pie).
fs.writeFileSync(path.join(srcDir, 'libc_whole.c'), `
#define _GNU_SOURCE
#include <inttypes.h>
#include <locale.h>
#include <math.h>
#include <pthread.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
static jmp_buf env;
int main(int argc, char **argv) {
    (void)argv;
    char zeroed[4] = "abc";
    bzero(zeroed, sizeof zeroed);
    locale_t c = newlocale(LC_ALL_MASK, "C", (locale_t)0);
    int same = !strcasecmp("AbC", "aBc") && !strncasecmp("ABx", "aby", 2) && strcasecmp("a", "b") < 0 &&
        !strcasecmp_l("Q", "q", c) && !strncasecmp_l("Qx", "qy", 1, c);
    int positive = abs(-argc) == argc && labs(-2L) == 2 && llabs(-3LL) == 3 && imaxabs(-4) == 4;
    volatile long double x = argc; /* 128 bits: libc's own code, whose helpers compiler-rt also names */
    int exact = fabsl(sinl(x) * sinl(x) + cosl(x) * cosl(x) - 1) < 1e-30L && fabsl(tanl(x) - sinl(x) / cosl(x)) < 1e-30L;
    int jumped = setjmp(env);
    if (!jumped) longjmp(env, 7);
    pthread_attr_t attr;
    void *low = 0;
    size_t size = 0;
    char here;
    int bounded = !pthread_getattr_np(pthread_self(), &attr) && !pthread_attr_getstack(&attr, &low, &size) &&
        &here > (char *)low && &here < (char *)low + size && size >= 65536 && size <= 1 << 20;
    printf("LIBC_WHOLE:%d,%d,%d,%d,%d,%d\\n", same, positive, zeroed[0] == 0 && zeroed[2] == 0, exact, jumped, bounded);
    return 0;
}
`);
fs.copyFileSync(path.join(srcDir, 'libc_whole.c'), path.join(srcDir, 'libc_whole.cpp'));
const libcWhole = [
  ['libc_whole_c', vmiaCc, 'libc_whole.c', []],
  ['libc_whole_cxx', vmiaCxx, 'libc_whole.cpp', []],
  ['libc_whole_c_mt', vmiaCc, 'libc_whole.c', ['-pthread']],
  ['libc_whole_cxx_mt', vmiaCxx, 'libc_whole.cpp', ['-pthread']],
  ['libc_whole_c_pie', vmiaCc, 'libc_whole.c', ['-rdynamic']],
];
for (const [name, compiler, source, flags] of libcWhole) {
  execFileSync(compiler, ['-O2', ...flags, path.join(srcDir, source), '-o', path.join(rootDir, 'bin', name)],
    { stdio: 'inherit' });
}
execFileSync(vmiaCc, ['-O2', '-shared', path.join(srcDir, 'libjmp.c'), '-o', libJmpPath], { stdio: 'inherit' });
execFileSync(vmiaCc, ['-O2', '-shared', path.join(srcDir, 'libtest_rt3.c'), '-o', libRt3Path], { stdio: 'inherit' });
execFileSync(vmiaCc, ['-O2', '-shared', '-Wl,-soname=liblocal_got.so', path.join(srcDir, 'liblocal_got.c'), '-o', libLocalGotPath], { stdio: 'inherit' });
execFileSync(vmiaCc, ['-O2', '-shared', '-Wl,-soname', '-Wl,libctor_exit.so', path.join(srcDir, 'libctor_exit.c'), '-o', libCtorExitPath], { stdio: 'inherit' });
execFileSync(vmiaCxx, ['-O2', '-std=c++17', '-shared', path.join(srcDir, 'libctor_throw.cpp'), '-o', libCtorThrowPath], { stdio: 'inherit' });
execFileSync(vmiaCxx, ['-O2', '-std=c++17', '-shared', path.join(srcDir, 'libcpp_rtti.cpp'), '-o', libCppRttiPath], { stdio: 'inherit' });
execFileSync(vmiaCc, ['-O2', '-shared', path.join(srcDir, 'libpromo_a.c'), '-o', libPromoAPath], { stdio: 'inherit' });
fs.copyFileSync(libPromoAPath, libExtraEnvPath);
execFileSync(vmiaCc, ['-O2', '-shared', path.join(srcDir, 'libpromo_b.c'), '-o', libPromoBPath], { stdio: 'inherit' });
execFileSync(vmiaCc, ['-O2', '-shared', path.join(srcDir, 'libctor_libc.c'), '-o', libCtorLibcPath], { stdio: 'inherit' });
execFileSync(vmiaCc, ['-O2', '-shared', path.join(srcDir, 'libctor_exec.c'), '-o', libCtorExecPath], { stdio: 'inherit' });
execFileSync(vmiaCc, ['-O2', path.join(srcDir, 'test_sjlj_sig.c'), libJmpPath, '-o', binSjljPath], { stdio: 'inherit' });
execFileSync(vmiaCc, ['-O2', path.join(srcDir, 'test_tty_sigint.c'), '-o', binTtyPath], { stdio: 'inherit' });
execFileSync(vmiaCc, ['-O2', path.join(srcDir, 'test_rt2.c'), '-o', binRt2Path], { stdio: 'inherit' });
execFileSync(vmiaCxx, ['-O2', '-std=c++17', path.join(srcDir, 'test_rt2_cpp.cpp'), '-o', binRt2CppPath], { stdio: 'inherit' });
execFileSync(vmiaCc, ['-O2', '-rdynamic', path.join(srcDir, 'test_rt3.c'), '-o', binRt3Path], { stdio: 'inherit' });
execFileSync(vmiaCc, ['-O2', path.join(srcDir, 'test_rt4.c'), '-o', binRt4Path], { stdio: 'inherit' });
execFileSync(vmiaCc, ['-O2', path.join(srcDir, 'test_rt5.c'), '-o', binRt5Path], { stdio: 'inherit' });
// Intentionally pass source BEFORE flags + --sysroot=... + -pthread to lock cxx_wrapper two-pass parsing!
execFileSync(vmiaCxx, [path.join(srcDir, 'test_rt5_cpp.cpp'), '-DMY_TRAIL_VAL=77', '--sysroot=/tmp', '-pthread', '-O2', '-std=c++17', '-o', binRt5CppPath], { stdio: 'inherit' });
execFileSync(vmiaCc, ['-O2', path.join(srcDir, 'test_rt6.c'), '-o', binRt6Path], { stdio: 'inherit' });
// Lock quoted space macro, split -Wl,-soname -Wl,..., -pedantic, and SIZE_MAX == unsigned long!
execFileSync(vmiaCxx, ['-O2', '-std=c++17', '-pedantic', '-DQUOTED_STR="hello world"', '-Wl,-soname', '-Wl,libdummy.so', path.join(srcDir, 'test_rt6_cpp.cpp'), '-o', binRt6CppPath], { stdio: 'inherit' });
execFileSync(vmiaCxx, ['-O2', '-std=c++17', '-rdynamic', path.join(srcDir, 'test_ctor_throw.cpp'), '-o', binCtorThrowPath], { stdio: 'inherit' });
execFileSync(vmiaCc, ['-O2', path.join(srcDir, 'test_so_ctor_libc.c'), libCtorLibcPath, '-o', binSoCtorLibcPath], { stdio: 'inherit' });
execFileSync(vmiaCc, ['-O2', '-rdynamic', path.join(srcDir, 'test_rt7.c'), '-o', binRt7Path], { stdio: 'inherit' });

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

// Runs 7..14: Round-2 torture regressions
async function runCheck(name, bin, args, expectStatus, expectSubstr, ttyHandler) {
  let out = '', err = '';
  let vm;
  vm = await Vmia.load(wasmBytes, {
    stdout: b => {
      out += dec.decode(b, { stream: true });
      ttyHandler?.(out, vm);
    },
    stderr: b => { err += dec.decode(b, { stream: true }); },
  });
  vm.image('root', packBytes);
  const runOpts = ttyHandler ? { terminal: { cols: 80, rows: 24 } } : {};
  const st = await vm.run(['run', '--root', 'root', bin, ...args], runOpts);
  if (st !== expectStatus || (expectSubstr && !out.includes(expectSubstr))) {
    console.error(`FAIL ${name} status=${st} (want ${expectStatus}) stdout=${JSON.stringify(out)} stderr=${JSON.stringify(err)}`);
    process.exit(1);
  }
}

await runCheck('nested_siginfo', '/bin/test_rt2', ['nested_siginfo'], 0, 'NESTED_SIGINFO:1,3,0');
{
  let stage = 0;
  await runCheck('repl_loop_x3', '/bin/test_rt2', ['repl_loop'], 0, 'REPL_DONE:3,3,3,ok', (out, vm) => {
    if (stage === 0 && out.includes('READY')) { stage = 1; setTimeout(() => vm.input(new Uint8Array([0x03])), 15); }
    else if (stage === 1 && out.includes('JMP1')) { stage = 2; setTimeout(() => vm.input(new Uint8Array([0x03])), 15); }
    else if (stage === 2 && out.includes('JMP2')) { stage = 3; setTimeout(() => vm.input(new Uint8Array([0x03])), 15); }
    else if (stage === 3 && out.includes('JMP3')) { stage = 4; setTimeout(() => vm.input(new TextEncoder().encode('ok\r')), 15); }
  });
}
await runCheck('cpp_sjlj_interop', '/bin/test_rt2_cpp', [], 0, 'CPP_SJLJ_INTEROP_OK:88,1,44');
await runCheck('exec_sig_reset', '/bin/test_rt2', ['exec_parent'], 0, 'EXEC_SIG:1,1');
await runCheck('ppoll_mask', '/bin/test_rt2', ['ppoll_mask'], 0, 'PPOLL_MASK:-1,4,1');
{
  let sent = false;
  await runCheck('dfl_ctrlc_130', '/bin/test_rt2', ['dfl_ctrlc'], 130, null, (out, vm) => {
    if (!sent && out.includes('READY')) { sent = true; setTimeout(() => vm.input(new Uint8Array([0x03])), 15); }
  });
}
await runCheck('sigsuspend', '/bin/test_rt2', ['sigsuspend'], 0, 'SIGSUSPEND:-1,4,1');
await runCheck('fork_sjlj', '/bin/test_rt2', ['fork_sjlj'], 0, 'FORK_SJLJ:22,11');

// Runs 15..20: Round-3 torture regressions
await runCheck('alarm_setitimer', '/bin/test_rt3', ['alarm'], 0, 'ALARM_OK:-1,4,1');
await runCheck('sigchld_reaper', '/bin/test_rt3', ['sigchld'], 0, 'SIGCHLD_OK:1,42');
await runCheck('fork_pending', '/bin/test_rt3', ['fork_pending'], 0, 'FORK_PENDING_OK:1');
await runCheck('nested_longjmp', '/bin/test_rt3', ['nested_longjmp'], 0, 'NESTED_LJ_OK:99,2,1');
{
  let sent = false;
  await runCheck('so_handler_ctrlc', '/bin/test_rt3', ['so_handler'], 0, 'SO_HANDLER_OK:66,1', (out, vm) => {
    if (!sent && out.includes('READY')) { sent = true; setTimeout(() => vm.input(new Uint8Array([0x03])), 20); }
  });
}
await runCheck('spill_sjlj', '/bin/test_rt3', ['spill_sjlj'], 0, 'SPILL_SJLJ_OK:96');

// Runs 21..31: Round-4 & Round-5 (10-agent audit) regressions
await runCheck('abi_canaries', '/bin/test_rt4', ['abi_canaries'], 0, 'ABI_CANARIES_OK:');
await runCheck('multi_sig_lifo', '/bin/test_rt4', ['multi_sig_lifo'], 0, 'MULTI_SIG_LIFO_OK:2,2');
await runCheck('sigtimedwait', '/bin/test_rt4', ['sigtimedwait'], 0, 'SIGTIMEDWAIT_OK:10,1,-1,11');
await runCheck('periodic_alrm', '/bin/test_rt4', ['periodic_alrm'], 0, 'PERIODIC_ALRM_OK:3');
await runCheck('dfl_sigpipe', '/bin/test_rt4', ['dfl_sigpipe'], 0, 'DFL_SIGPIPE:1,13');
await runCheck('pgrp_kill', '/bin/test_rt4', ['pgrp_kill'], 0, 'PGRP_KILL:1,0');
await runCheck('sigsetjmp_once', '/bin/test_rt4', ['sigsetjmp_once'], 0, 'SIGSETJMP_ONCE_OK:33,1');
await runCheck('scm_rights', '/bin/test_rt4', ['scm_rights'], 0, 'SCM_RIGHTS_OK:FD_PASS_OK');
await runCheck('waitid_siginfo', '/bin/test_rt4', ['waitid_siginfo'], 0, 'WAITID_OK:17,');
await runCheck('preadv_lseek', '/bin/test_rt4', ['preadv_lseek'], 0, 'PREADV_OK:HELLO_WORLD!,16');
await runCheck('sock_trunc', '/bin/test_rt4', ['sock_trunc'], 0, 'SOCK_TRUNC_OK:50000');
await runCheck('multi_sig_syscall', '/bin/test_rt4', ['multi_sig_syscall'], 0, 'U2:MULTI_SYSCALL_OK:1,1');
await runCheck('sigreturn_pending', '/bin/test_rt4', ['sigreturn_pending'], 0, 'SIGRET_PEND_OK:2');
await runCheck('cmsg_err_and_opt', '/bin/test_rt4', ['cmsg_err_and_opt'], 0, 'CMSG_ERR_OPT_OK');

// Runs 35..40: Round-4 (Our-Glue 5-agent audit) regressions
await runCheck('static_ctors_and_headers', '/bin/test_rt5', ['static_ctors_and_headers'], 0, 'CTORS_HDR_OK:42,32,123456,1');
await runCheck('getcwd_no_clobber', '/bin/test_rt5', ['getcwd_no_clobber'], 0, 'GETCWD_RECV0_OK:1,11');
await runCheck('map_shared_msync_ro', '/bin/test_rt5', ['map_shared_msync_ro'], 0, 'SHM_RO_OK:BBBBBBBB');
await runCheck('execve_long_arg', '/bin/test_rt5', ['execve_long_arg'], 0, 'EXEC_LONG_OK:3500,1');
await runCheck('rtld_local_got', '/bin/test_rt5', ['rtld_local_got'], 0, 'RTLD_LOCAL_OK:2478');
await runCheck('cxx_static_ctor_and_flags', '/bin/test_rt5_cpp', [], 0, 'STATIC_CTOR_OK:77');

// Runs 41..46: Round-5 (Our-Glue 5-agent audit) regressions
{
  let out = '', err = '';
  const vm = await Vmia.load(wasmBytes, {
    stdout: b => { out += dec.decode(b, { stream: true }); },
    stderr: b => { err += dec.decode(b, { stream: true }); },
  });
  vm.image('root', packBytes);
  const st = await vm.run(['run', '-e', 'FOOBAR=hello_env', '--root', 'root', '/bin/test_rt6', 'envp_and_long_execve']);
  if (st !== 0 || !out.includes('ENV_LONG_OK:6000,6000,1')) {
    console.error('FAIL envp_and_long_execve status=', st, 'stdout=', out, 'stderr=', err);
    process.exit(1);
  }
}
await runCheck('dlopen_empty_and_ctor_exit', '/bin/test_rt6', ['dlopen_empty_and_ctor_exit'], 73, null);
await runCheck('ioctl_ifreq_no_overflow', '/bin/test_rt6', ['ioctl_ifreq_no_overflow'], 0, 'IOCTL_IFREQ_OK:32');
await runCheck('shm_ftruncate_and_no_lowfd', '/bin/test_rt6', ['shm_ftruncate_and_no_lowfd'], 0, 'SHM_FTRUNC_OK:FTRUNC_SHM_OK123');
await runCheck('cxx_stdint_and_quoted_flags', '/bin/test_rt6_cpp', [], 0, 'CXX_R5_OK:123,hello world');
// Run 46: V8 validation of Asyncify on blocktype index 64 (0x40 collision) + multi-param catch tag (sec 13)
{
  const uleb = v => { const o = []; do { let b = v & 0x7f; v >>>= 7; if (v) b |= 0x80; o.push(b); } while (v); return o; };
  const sec = (id, body) => [id, ...uleb(body.length), ...body];
  const types = [
    [0x60, 7, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 1, 0x7e], // 0: syscall
    [0x60, 0, 0],                                                  // 1: () -> ()
    [0x60, 2, 0x7f, 0x7e, 0],                                      // 2: tag (i32, i64) -> ()
  ];
  while (types.length < 64) types.push([0x60, 0, 0]);
  types.push([0x60, 0, 1, 0x7f]);                                  // 64: () -> i32 (encoded 0xc0 0x00)
  const typeSec = sec(1, [...uleb(types.length), ...types.flat()]);
  const impSec = sec(2, [1, 4, 0x76, 0x6d, 0x69, 0x61, 7, 0x73, 0x79, 0x73, 0x63, 0x61, 0x6c, 0x6c, 0, 0]);
  const funcSec = sec(3, [1, 1]);
  const memSec = sec(5, [1, 0, 1]);
  const tagSec = sec(13, [1, 0, 2]); // tag 0 = type 2 (i32, i64)
  const body = [
    0, // 0 locals
    // (block (type 64) (i32.const 42)) (drop)
    0x02, 0xc0, 0x00, 0x41, 42, 0x0b, 0x1a,
    // (i32.const 99) (try (result i64) (do (i64.const 1)) (catch 0 (drop) (drop) (i64.const 2))) (call $syscall) (drop) (drop) (drop)
    0x41, 99,
    0x06, 0x7e, 0x42, 1, 0x07, 0, 0x1a, 0x1a, 0x42, 2, 0x0b,
    0x42, 0, 0x42, 0, 0x42, 0, 0x42, 0, 0x42, 0, 0x42, 0, 0x42, 0, 0x10, 0,
    0x1a, 0x1a, 0x1a,
    0x0b,
  ];
  const codeSec = sec(10, [1, ...uleb(body.length), ...body]);
  const modBytes = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, ...typeSec, ...impSec, ...funcSec, ...memSec, ...tagSec, ...codeSec]);
  const inst = instrumentNativeWasm(modBytes);
  if (!inst.instrumented) { console.error('FAIL asyncify_blocktype64: not instrumented'); process.exit(1); }
  new WebAssembly.Module(inst.bytes); // throws CompileError if broken
}

// Runs 47..56: Round-6 runtime stress & generalization locks
await runCheck('dlopen_ctor_cpp_throw_and_rtti', '/bin/test_ctor_throw', [], 0, 'CTOR_THROW_OK:SO_CTOR_BOOM,RTTI_OK');
await runCheck('rtld_promote_fork', '/bin/test_rt7', ['rtld_promote_fork'], 0, 'PROMO_FORK_OK:111,222');
await runCheck('sysv_msg_queue_abi', '/bin/test_rt7', ['sysv_msg'], 0, 'SYSV_MSG_OK:42,MSG_ABI_64_OK!!');
// Run 50: snapshotNativeWasm() on PIC guest rejects cleanly AND guest survives to exit 0
{
  let out = '', err = '', snapErr = null, snapPromise = null;
  let vm;
  vm = await Vmia.load(wasmBytes, {
    stdout: b => {
      out += dec.decode(b, { stream: true });
      if (!snapPromise && out.includes('SNAP_READY')) {
        snapPromise = vm.snapshotNativeWasm().catch(e => { snapErr = e; return null; });
      }
    },
    stderr: b => { err += dec.decode(b, { stream: true }); },
  });
  vm.image('root', packBytes);
  const st = await vm.run(['run', '--root', 'root', '/bin/test_rt7', 'pic_snap_probe']);
  const snapBytes = snapPromise ? await snapPromise : null;
  const decodedSnap = snapBytes ? Vmia.decodeNativeWasmSnapshot(snapBytes) : null;
  if (st !== 0 || !out.includes('SNAP_SURVIVED') || snapErr || !decodedSnap || !(decodedSnap.flags & 1) || !decodedSnap.dylinkMeta) {
    console.error('FAIL pic_live_snapshot_v3 status=', st, 'snapErr=', snapErr, 'stdout=', out, 'stderr=', err);
    process.exit(1);
  }
}
// Run 51: NEEDED .so constructor runs AFTER __vmia_init_libc_once() (malloc + getenv + errno work!)
{
  let out = '', err = '';
  const vm = await Vmia.load(wasmBytes, {
    stdout: b => { out += dec.decode(b, { stream: true }); },
    stderr: b => { err += dec.decode(b, { stream: true }); },
  });
  vm.image('root', packBytes);
  const st = await vm.run(['run', '-e', 'CTOR_ENV=LIVE_BEFORE_SO', '--root', 'root', '/bin/test_so_ctor_libc']);
  if (st !== 0 || !out.includes('SO_CTOR_LIBC_OK:1')) {
    console.error('FAIL so_ctor_uses_libc_malloc_env status=', st, 'stdout=', out, 'stderr=', err);
    process.exit(1);
  }
}
await runCheck('fork_shm_no_clobber', '/bin/test_rt7', ['fork_shm_no_clobber'], 0, 'FORK_SHM_OK:CHILD_WROTE_THIS');
// Run 53: V8 validation + instantiation of Asyncify global shift in sec 6 (Global), sec 9 (Element), sec 11 (Data)
{
  const uleb = v => { const o = []; do { let b = v & 0x7f; v >>>= 7; if (v) b |= 0x80; o.push(b); } while (v); return o; };
  const sec = (id, body) => [id, ...uleb(body.length), ...body];
  const typeSec = sec(1, [
    2,
    0x60, 7, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 1, 0x7e, // 0: syscall
    0x60, 0, 1, 0x7f,                                           // 1: () -> i32
  ]);
  const impSec = sec(2, [1, 4, 0x76, 0x6d, 0x69, 0x61, 7, 0x73, 0x79, 0x73, 0x63, 0x61, 0x6c, 0x6c, 0, 0]);
  const funcSec = sec(3, [1, 1]);
  const tblSec = sec(4, [1, 0x70, 0, 16]);
  const memSec = sec(5, [1, 0, 1]);
  // Global 0 (imm i32 = 8); Global 1 (imm i32 = global.get 0) -> tests sec 6 global.get shift!
  const globSec = sec(6, [
    2,
    0x7f, 0, 0x41, 8, 0x0b,
    0x7f, 0, 0x23, 0, 0x0b,
  ]);
  const expSec = sec(7, [
    2,
    1, 0x66, 0, 1, // export "f" func 1
    1, 0x67, 3, 1, // export "g" global 1
  ]);
  // Elem 0: active table 0, offset = global.get 0, func 1 -> tests sec 9 global.get shift!
  const elemSec = sec(9, [1, 0, 0x23, 0, 0x0b, 1, 1]);
  const body = [0, 0x42, 0, 0x42, 0, 0x42, 0, 0x42, 0, 0x42, 0, 0x42, 0, 0x42, 0, 0x10, 0, 0x1a, 0x23, 1, 0x0b];
  const codeSec = sec(10, [1, ...uleb(body.length), ...body]);
  // Data 0: active mem 0, offset = global.get 0, bytes "OK" -> tests sec 11 global.get shift!
  const dataSec = sec(11, [1, 0, 0x23, 0, 0x0b, 2, 0x4f, 0x4b]);
  const modBytes = new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, ...typeSec, ...impSec, ...funcSec, ...tblSec, ...memSec, ...globSec, ...expSec, ...elemSec, ...codeSec, ...dataSec]);
  const res = instrumentNativeWasm(modBytes, {extended: true});
  const mod = new WebAssembly.Module(res.bytes);
  const ag = new WebAssembly.Global({ value: 'i32', mutable: true }, 0);
  const inst = new WebAssembly.Instance(mod, { vmia: { syscall: () => 0n, __async_base: ag } });
  if (inst.exports.g.value !== 8) {
    console.error('FAIL asyncify_sec6_9_11_global_shift g=', inst.exports.g.value);
    process.exit(1);
  }
}
// Run 54: abort() terminates abnormally (non-zero, does not silently corrupt addr 0 and return 0)
await runCheck('a_crash_trap', '/bin/test_rt7', ['a_crash_trap'], 134, null);
// Run 55: .so constructor calling execve() replaces the process cleanly (not swallowed by loadLibrary)
await runCheck('dlopen_ctor_execve', '/bin/test_rt7', ['ctor_execve'], 0, 'CTOR_EXEC_OK:1');
// Run 56: post-execve LD_LIBRARY_PATH in envp works for bare-name dlopen()
await runCheck('execve_ld_library_path', '/bin/test_rt7', ['execve_ldpath'], 0, 'EXEC_LDPATH_OK:111');

for (const [name] of libcWhole) await runCheck(name, `/bin/${name}`, [], 0, 'LIBC_WHOLE:1,1,1,1,7,1');

console.log('wasm: native wasm32 Wasm-EH SJLJ + signals + ABI (61 cases locked) ok');
