#!/bin/sh
# End-to-end verification for Path B4 (refactor/56-host-emit.md):
#   1. Compute & parity benchmark: unmodified x86-64 static-pie musl Linux ELF on macOS Apple Silicon
#      via `vmia run --engine ir-jit` (x86_64/lift.c -> ir_jit.c -> emit_aarch64.c, zero Rosetta 2),
#      with optional side-by-side parity + timing comparison against Rosetta 2 (`vmia-x86_64`).
#   2. Full Linux container/runtime closure:
#      - Dynamic ELF `PT_INTERP` loader + Linux x86-64 vDSO (`AT_SYSINFO_EHDR`) + `AT_PLATFORM="x86_64"`
#      - `fork()` + `vfork()` + `execve()` + `#!` shebang script + `pipe()` + `waitpid()`
#      - `clone(CLONE_THREAD)` pthreads + `__thread` TLS + detached `__unmapself` + `futex` mutex +
#        concurrent `mmap`/`mprotect`/`munmap` cross-thread `map_gen` TLB/chain invalidation
#      - `sigaltstack` + `rt_sigaction(SIGSEGV, SA_SIGINFO|SA_ONSTACK)` catching `PROT_NONE` fault,
#        verifying `si_addr` & `REG_RIP` & XMM `XSAVE` preservation across `mprotect` + `rt_sigreturn`,
#        plus thread-targeted `tgkill(SIGUSR2)`.
#
# Usage:
#   sh tests/arch/macos_x86_64_ir_jit.sh /path/to/vmia-arm64 [/path/to/vmia-x86_64-rosetta]
set -eu

repo=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
vmia_arm64=${1:-}
vmia_rosetta=${2:-}
if [ -z "$vmia_arm64" ] || [ ! -x "$vmia_arm64" ]; then
    echo "usage: sh tests/arch/macos_x86_64_ir_jit.sh /path/to/vmia-arm64 [/path/to/vmia-x86_64]" >&2
    exit 2
fi

zig=${ZIG:-$(command -v zig 2>/dev/null || echo "$HOME/.local/bin/zig")}
if [ ! -x "$zig" ]; then
    echo "macos_x86_64_ir_jit: zig not found (set ZIG=...)" >&2
    exit 1
fi

out=$(mktemp -d /private/tmp/vmia-b4-test-XXXXXX 2>/dev/null || mktemp -d)
trap 'rm -rf "$out"' EXIT
cd "$repo"
. runtime/tools/sources.sh

# ---- 1. Compute benchmark & Rosetta 2 parity ----
cat >"$out/bench.c" <<'EOF'
#include "core/util/sha256.h"
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>

static uint64_t fib_crc(int iters) {
    uint64_t a = 1, b = 2, acc = UINT64_C(0x123456789abcdef0);
    for (int i = 0; i < iters; ++i) {
        uint64_t c = a + b;
        a = b; b = c;
        acc = (acc ^ c) * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407);
    }
    return acc;
}

static int cmp_int(const void *a, const void *b) {
    int x = *(const int *)a, y = *(const int *)b;
    return (x > y) - (x < y);
}

int main(void) {
    struct utsname u;
    memset(&u, 0, sizeof(u));
    if (uname(&u) != 0) return 10;

    uint64_t h = fib_crc(5000000);

    size_t n = 512u * 1024u;
    uint8_t *buf = (uint8_t *)malloc(n);
    if (!buf) return 11;
    for (size_t i = 0; i < n; ++i) buf[i] = (uint8_t)((i * 73u + 19u) ^ (i >> 8));
    uint8_t dig[32];
    sha256(buf, n, dig);
    free(buf);

    int *arr = (int *)malloc(2048 * sizeof(int));
    if (!arr) return 12;
    for (int i = 0; i < 2048; ++i) arr[i] = (i * 1009 + 7) % 2048;
    qsort(arr, 2048, sizeof(int), cmp_int);
    for (int i = 0; i < 2048; ++i) if (arr[i] != i) return 13;
    free(arr);

    double m = sin(1.234567) * sin(1.234567) + cos(1.234567) * cos(1.234567) + sqrt(16.0);
    if (fabs(m - 5.0) > 1e-9) return 14;

    printf("X64_ON_MACOS_OK machine=%s h=%016llx sha=%02x%02x%02x%02x m=%.1f\n",
           u.machine, (unsigned long long)h, dig[0], dig[1], dig[2], dig[3], m);
    return 42;
}
EOF

mkdir -p "$out/root/lib"
# shellcheck disable=SC2046
"$zig" cc -target x86_64-linux-musl -O2 -fno-sanitize=undefined -fPIE -static-pie \
    -Iruntime "$out/bench.c" $(runtime_sources runtime util-sha256) -lm -o "$out/root/bench.elf"

# ---- 2. Minimal self-contained PT_INTERP dynamic linker + ET_DYN dynamic app + child helper ----
cat >"$out/mini_ld.c" <<'EOF'
#include <stdint.h>

__attribute__((visibility("hidden"))) uint64_t _dl_check_stack(const uint64_t *sp) {
    uint64_t argc = *sp++;
    sp += argc + 1;
    while (*sp++) {}

    uint64_t entry = 0, base = 0, pagesz = 0, vdso = 0;
    const char *plat = 0;
    for (; sp[0] != 0; sp += 2) {
        switch (sp[0]) {
        case 6:  pagesz = sp[1]; break; // AT_PAGESZ
        case 7:  base = sp[1]; break;   // AT_BASE
        case 9:  entry = sp[1]; break;  // AT_ENTRY
        case 15: plat = (const char *)(uintptr_t)sp[1]; break; // AT_PLATFORM
        case 33: vdso = sp[1]; break;   // AT_SYSINFO_EHDR
        }
    }
    if (!entry || !base || pagesz != 4096 || !vdso || !plat ||
        plat[0] != 'x' || plat[1] != '8' || plat[2] != '6' || plat[3] != '_' ||
        plat[4] != '6' || plat[5] != '4' || plat[6] != '\0') {
        __asm__ volatile("syscall" : : "a"(231), "D"(71) : "rcx", "r11", "memory");
    }
    const unsigned char *eh = (const unsigned char *)(uintptr_t)vdso;
    if (eh[0] != 0x7f || eh[1] != 'E' || eh[2] != 'L' || eh[3] != 'F' || eh[18] != 62) {
        __asm__ volatile("syscall" : : "a"(231), "D"(72) : "rcx", "r11", "memory");
    }
    char msg[13] = {'L','D','_','I','N','T','E','R','P','_','O','K',':'};
    long ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(1), "D"(1), "S"(msg), "d"(13) : "rcx", "r11", "memory");
    return entry;
}

__asm__(
    ".global _dl_start\n"
    "_dl_start:\n"
    "  mov %rsp, %rdi\n"
    "  and $-16, %rsp\n"
    "  call _dl_check_stack\n"
    "  jmp *%rax\n"
);
EOF

cat >"$out/dyn_app.c" <<'EOF'
void _app_start(void) {
    char msg[11] = {'D','Y','N','_','A','P','P','_','O','K','\n'};
    long ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(1), "D"(1), "S"(msg), "d"(11) : "rcx", "r11", "memory");
    __asm__ volatile("syscall" : : "a"(231), "D"(0) : "rcx", "r11", "memory");
    __builtin_unreachable();
}
EOF

cat >"$out/child_helper.c" <<'EOF'
#include <stdio.h>
int main(int argc, char **argv) {
    printf("SHEBANG_CHILD_OK argc=%d last=%s\n", argc, argc > 0 ? argv[argc - 1] : "");
    return 0;
}
EOF

cat >"$out/closure.c" <<'EOF'
#define _GNU_SOURCE
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/ucontext.h>
#include <sys/wait.h>
#include <unistd.h>

static __thread uint64_t tls_magic = 0x1122334455667788ULL;
static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint64_t g_sum = 0;
static _Atomic int g_stop_churn = 0;
static _Atomic int g_detached_done = 0;
static _Atomic int g_usr2_tid = 0;

static uint8_t *g_fault_page = NULL;
static uint8_t g_altstack[65536];
static volatile int g_segv_count = 0;
static volatile int g_on_altstack = 0;
static volatile uintptr_t g_segv_addr = 0;
static volatile uint64_t g_segv_rip = 0;

static void segv_handler(int sig, siginfo_t *si, void *uctx) {
    ucontext_t *uc = (ucontext_t *)uctx;
    uintptr_t sp_now = (uintptr_t)&sig;
    if (sp_now >= (uintptr_t)g_altstack && sp_now < (uintptr_t)(g_altstack + sizeof(g_altstack))) {
        g_on_altstack = 1;
    }
    g_segv_addr = (uintptr_t)si->si_addr;
    g_segv_rip = (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
    g_segv_count++;
    volatile double scratch = sin(0.5) * cos(0.5) + 123.456;
    (void)scratch;
    if (mprotect(g_fault_page, 4096, PROT_READ | PROT_WRITE) != 0) _exit(91);
}

static void usr2_handler(int sig) {
    (void)sig;
    atomic_store(&g_usr2_tid, (int)syscall(SYS_gettid));
}

static void *churn_mmap_thread(void *arg) {
    (void)arg;
    while (!atomic_load(&g_stop_churn)) {
        void *p = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) _exit(81);
        ((volatile uint64_t *)p)[0] = 0xdeadbeefULL;
        ((volatile uint64_t *)p)[512] = 0xcafebabeULL;
        if (mprotect(p, 4096, PROT_READ) != 0) _exit(82);
        if (((volatile uint64_t *)p)[0] != 0xdeadbeefULL) _exit(83);
        if (munmap(p, 8192) != 0) _exit(84);
    }
    return NULL;
}

static void *detached_worker(void *arg) {
    (void)arg;
    tls_magic = 0x9988776655443322ULL;
    if (tls_magic != 0x9988776655443322ULL) _exit(85);
    atomic_store(&g_detached_done, 1);
    return NULL;
}

static void *compute_worker(void *arg) {
    uint64_t id = (uint64_t)(uintptr_t)arg;
    tls_magic ^= (id * 0x0101010101010101ULL);
    uint64_t expected_tls = 0x1122334455667788ULL ^ (id * 0x0101010101010101ULL);

    if (id == 2) {
        int my_tid = (int)syscall(SYS_gettid);
        syscall(SYS_tgkill, getpid(), my_tid, SIGUSR2);
    }

    uint64_t local = 0;
    for (uint64_t i = 1; i <= 40000; ++i) {
        local += (i * (id + 1)) ^ (i >> 3);
        if ((i & 4095) == 0) {
            pthread_mutex_lock(&g_mtx);
            atomic_fetch_add(&g_sum, 1);
            pthread_mutex_unlock(&g_mtx);
        }
    }
    if (tls_magic != expected_tls) _exit(86);
    return (void *)(uintptr_t)local;
}

static int run_child_capture(int use_vfork, const char *prog, char *const argv[], char *out, size_t cap) {
    int pfd[2];
    if (pipe(pfd) != 0) return -1;
    pid_t pid = use_vfork ? vfork() : fork();
    if (pid < 0) return -2;
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        close(pfd[1]);
        char *envp[] = {"PATH=/", NULL};
        execve(prog, argv, envp);
        _exit(99);
    }
    close(pfd[1]);
    size_t used = 0;
    while (used + 1 < cap) {
        ssize_t n = read(pfd[0], out + used, cap - 1 - used);
        if (n <= 0) break;
        used += (size_t)n;
    }
    close(pfd[0]);
    out[used] = '\0';
    int st = 0;
    if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) return -3;
    return 0;
}

int main(void) {
    stack_t ss = {.ss_sp = g_altstack, .ss_size = sizeof(g_altstack), .ss_flags = 0};
    if (sigaltstack(&ss, NULL) != 0) return 10;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = segv_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    if (sigaction(SIGSEGV, &sa, NULL) != 0) return 11;

    struct sigaction sa2;
    memset(&sa2, 0, sizeof(sa2));
    sa2.sa_handler = usr2_handler;
    if (sigaction(SIGUSR2, &sa2, NULL) != 0) return 12;

    g_fault_page = (uint8_t *)mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (g_fault_page == MAP_FAILED) return 13;

    double before_a = 3.141592653589793, before_b = 2.718281828459045;
    volatile double prod_before = before_a * before_b;
    g_fault_page[123] = 0x5a;
    double after_check = before_a * before_b;
    if (g_segv_count != 1 || !g_on_altstack || g_segv_addr != (uintptr_t)&g_fault_page[123] ||
        g_segv_rip == 0 || g_fault_page[123] != 0x5a || fabs(after_check - prod_before) > 1e-15) {
        return 14;
    }
    munmap(g_fault_page, 4096);

    pthread_t det;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&det, &attr, detached_worker, NULL) != 0) return 20;
    pthread_attr_destroy(&attr);

    pthread_t churn;
    if (pthread_create(&churn, NULL, churn_mmap_thread, NULL) != 0) return 21;

    pthread_t th[4];
    for (int i = 0; i < 4; ++i) {
        if (pthread_create(&th[i], NULL, compute_worker, (void *)(uintptr_t)(i + 1)) != 0) return 22;
    }
    uint64_t total = 0;
    for (int i = 0; i < 4; ++i) {
        void *ret = NULL;
        if (pthread_join(th[i], &ret) != 0) return 23;
        total += (uint64_t)(uintptr_t)ret;
    }
    atomic_store(&g_stop_churn, 1);
    pthread_join(churn, NULL);
    while (!atomic_load(&g_detached_done)) usleep(1000);

    if (tls_magic != 0x1122334455667788ULL) return 24;
    if (atomic_load(&g_usr2_tid) <= getpid()) return 25;

    char out1[128] = {0}, out2[128] = {0};
    char *argv1[] = {"/dyn_app.elf", NULL};
    if (run_child_capture(1 /* vfork */, "/dyn_app.elf", argv1, out1, sizeof(out1)) != 0) return 30;
    if (strncmp(out1, "LD_INTERP_OK:DYN_APP_OK", 23) != 0) return 31;

    char *argv2[] = {"/shebang.sh", "hello_irjit", NULL};
    if (run_child_capture(0 /* fork */, "/shebang.sh", argv2, out2, sizeof(out2)) != 0) return 32;
    if (strstr(out2, "SHEBANG_CHILD_OK") == NULL || strstr(out2, "hello_irjit") == NULL) return 33;

    printf("CLOSURE_X64_OK segv=%d alt=%d ticks=%llu total=%llu dyn=LD_INTERP_OK\n",
           g_segv_count, g_on_altstack, (unsigned long long)atomic_load(&g_sum),
           (unsigned long long)total);
    return 0;
}
EOF

"$zig" cc -target x86_64-linux-musl -O2 -nostdlib -shared -fPIC -Wl,-Bsymbolic -Wl,-e,_dl_start \
    "$out/mini_ld.c" -o "$out/root/lib/mini_ld.so"
"$zig" cc -target x86_64-linux-musl -O2 -nostdlib -fPIE -pie \
    -Wl,-e,_app_start -Wl,--dynamic-linker=/lib/mini_ld.so \
    "$out/dyn_app.c" "$out/root/lib/mini_ld.so" -o "$out/root/dyn_app.elf"
"$zig" cc -target x86_64-linux-musl -O2 -fPIE -static-pie \
    "$out/child_helper.c" -o "$out/root/child_helper.elf"
cat >"$out/root/shebang.sh" <<'EOF'
#!/child_helper.elf
EOF
chmod +x "$out/root/shebang.sh"
"$zig" cc -target x86_64-linux-musl -O2 -pthread -fPIE -static-pie \
    "$out/closure.c" -lm -o "$out/root/closure.elf"

python3 - "$vmia_arm64" "$vmia_rosetta" "$out/root" <<'PY'
import subprocess, sys, time

vmia_arm64, vmia_rosetta, root = sys.argv[1], sys.argv[2], sys.argv[3]

def run(label, cmd):
    t0 = time.perf_counter()
    p = subprocess.run(cmd, capture_output=True, text=True)
    dt = (time.perf_counter() - t0) * 1000.0
    print(f"  {label:32s} | rc={p.returncode:2d} | {dt:7.1f} ms | {p.stdout.strip()}")
    if p.stderr.strip():
        print(f"    stderr: {p.stderr.strip()}", file=sys.stderr)
    return p.returncode, p.stdout.strip(), dt

rc_j, out_j, t_j = run("VMIA arm64 (--engine ir-jit)", [vmia_arm64, "run", "--engine", "ir-jit", "--root", root, "/bench.elf"])
assert rc_j == 42, f"ir-jit rc={rc_j}"
assert "X64_ON_MACOS_OK machine=x86_64 " in out_j, f"ir-jit bad out={out_j}"

rc_c, out_c, _ = run("VMIA arm64 closure (fork/thr/sig)", [vmia_arm64, "run", "--engine", "ir-jit", "--root", root, "/closure.elf"])
assert rc_c == 0, f"ir-jit closure rc={rc_c}"
assert "CLOSURE_X64_OK segv=1 alt=1 ticks=36 total=11215130464 dyn=LD_INTERP_OK" in out_c, f"bad closure out={out_c!r}"

if vmia_rosetta:
    rc_r, out_r, t_r = run("VMIA Rosetta 2 (x86_64)", [vmia_rosetta, "run", "--root", root, "/bench.elf"])
    assert rc_r == 42, f"rosetta rc={rc_r}"
    assert out_j == out_r, f"parity mismatch: {out_j!r} != {out_r!r}"
    print(f"  Parity: EXACT MATCH | Ratio (IR-JIT / Rosetta2): {t_j / t_r:.2f}x")
PY

printf 'MACOS_X86_64_IR_JIT_OK\n'
