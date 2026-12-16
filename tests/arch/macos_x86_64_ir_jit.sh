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

cat >"$out/exec_target.c" <<'EOF'
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>

static volatile sig_atomic_t g_got_usr1 = 0;
static void on_usr1(int s) { (void)s; g_got_usr1 = 1; }

int main(void) {
    pid_t pid = getpid();
    pid_t tid = (pid_t)syscall(SYS_gettid);
    if (pid != tid) return 11;
    struct sigaction sa = {0};
    sa.sa_handler = on_usr1;
    if (sigaction(SIGUSR1, &sa, NULL) != 0) return 12;
    if (syscall(SYS_tgkill, pid, tid, SIGUSR1) != 0) return 13;
    if (!g_got_usr1) return 14;
    puts("NONLEADER_EXEC_OK");
    fflush(stdout);
    return 55;
}
EOF

cat >"$out/redteam.c" <<'EOF'
#define _GNU_SOURCE
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <setjmp.h>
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

static uint8_t g_altstack[65536];

// ---- 1. DF=1 (STD) cleared on handler entry and restored on rt_sigreturn + SEGV_MAPERR/ACCERR ----
static uint8_t *g_df_page = NULL;
static volatile int g_df_saved_was_set = 0;
static volatile int g_df_handler_was_clear = 0;

static void df_segv_handler(int sig, siginfo_t *si, void *uctx) {
    (void)sig;
    ucontext_t *uc = (ucontext_t *)uctx;
    uint64_t live_efl = 0;
    __asm__ volatile("pushfq\n\tpopq %0" : "=r"(live_efl));
    g_df_handler_was_clear = ((live_efl & 0x400ULL) == 0);
    g_df_saved_was_set = ((uc->uc_mcontext.gregs[REG_EFL] & 0x400ULL) != 0);
    if (si->si_code != SEGV_ACCERR) _exit(101);
    // Exercise string copy inside handler (would corrupt backwards if DF leaked into handler).
    char src[32] = "handler_cld_copy_check_ok!";
    char dst[32] = {0};
    const char *p = src;
    char *q = dst;
    size_t n = 27;
    __asm__ volatile("rep movsb"
                     : "+S"(p), "+D"(q), "+c"(n)
                     :
                     : "memory");
    if (memcmp(dst, "handler_cld_copy_check_ok!", 27) != 0) _exit(102);
    if (mprotect(g_df_page, 4096, PROT_READ | PROT_WRITE) != 0) _exit(103);
}

static int test_df_and_si_code(void) {
    g_df_page = (uint8_t *)mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (g_df_page == MAP_FAILED) return 10;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = df_segv_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    if (sigaction(SIGSEGV, &sa, NULL) != 0) return 11;

    uint64_t after_efl = 0;
    __asm__ volatile(
        "std\n\t"
        "movb $0x5c, (%1)\n\t"
        "pushfq\n\t"
        "popq %0\n\t"
        "cld\n\t"
        : "=r"(after_efl)
        : "r"(g_df_page + 64)
        : "memory");

    if (!g_df_handler_was_clear || !g_df_saved_was_set) return 12;
    if ((after_efl & 0x400ULL) == 0) return 13; // DF=1 must be restored by rt_sigreturn!
    if (g_df_page[64] != 0x5c) return 14;
    munmap(g_df_page, 4096);
    return 0;
}

// ---- 2. Exact SEGV_MAPERR vs SEGV_ACCERR + siglongjmp + nested fault on sigaltstack (SS_ONSTACK) ----
static sigjmp_buf g_jmp;
static volatile int g_last_si_code = 0;
static volatile uint64_t g_last_err = 0;
static uint8_t *g_nested_inner_page = NULL;
static volatile int g_nested_depth = 0;
static volatile uintptr_t g_outer_sp = 0;
static volatile uintptr_t g_inner_sp = 0;
static volatile int g_outer_onstack_flag = 0;

static void nested_segv_handler(int sig, siginfo_t *si, void *uctx) {
    ucontext_t *uc = (ucontext_t *)uctx;
    g_last_si_code = si->si_code;
    g_last_err = (uint64_t)uc->uc_mcontext.gregs[REG_ERR];
    if (g_nested_depth == 0) {
        g_nested_depth = 1;
        g_outer_sp = (uintptr_t)&sig;
        stack_t cur = {0};
        if (sigaltstack(NULL, &cur) == 0 && (cur.ss_flags & SS_ONSTACK)) g_outer_onstack_flag = 1;
        volatile uint64_t canary[8];
        for (int i = 0; i < 8; ++i) canary[i] = 0xa5a5000000000000ULL + (uint64_t)i;
        // Trigger a nested SIGSEGV while already on sigaltstack!
        g_nested_inner_page[16] = 0x99;
        for (int i = 0; i < 8; ++i) {
            if (canary[i] != 0xa5a5000000000000ULL + (uint64_t)i) _exit(105);
        }
        if (g_nested_inner_page[16] != 0x99) _exit(106);
        siglongjmp(g_jmp, 2);
    } else if (g_nested_depth == 1) {
        g_nested_depth = 2;
        g_inner_sp = (uintptr_t)&sig;
        if (mprotect(g_nested_inner_page, 4096, PROT_READ | PROT_WRITE) != 0) _exit(107);
        return; // rt_sigreturn back into outer handler on sigaltstack!
    }
    _exit(108);
}

static void maperr_handler(int sig, siginfo_t *si, void *uctx) {
    (void)sig;
    ucontext_t *uc = (ucontext_t *)uctx;
    g_last_si_code = si->si_code;
    g_last_err = (uint64_t)uc->uc_mcontext.gregs[REG_ERR];
    siglongjmp(g_jmp, 1);
}

static volatile int g_resethand_hits = 0;
static void resethand_usr1(int s) { (void)s; g_resethand_hits++; }

static int test_nested_altstack_and_fault_codes(void) {
    // 2a. Unmapped address write -> SEGV_MAPERR (PF_PROT == 0, PF_WRITE != 0)
    uint8_t *unmapped = (uint8_t *)mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (unmapped == MAP_FAILED) return 20;
    munmap(unmapped, 4096);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = maperr_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    if (sigaction(SIGSEGV, &sa, NULL) != 0) return 21;

    if (sigsetjmp(g_jmp, 1) == 0) {
        unmapped[8] = 0x11;
        return 22;
    }
    if (g_last_si_code != SEGV_MAPERR || (g_last_err & 1ULL) != 0 || (g_last_err & 2ULL) == 0) return 23;

    // 2b. PROT_NONE read -> SEGV_ACCERR (PF_PROT != 0, PF_WRITE == 0)
    uint8_t *pnone = (uint8_t *)mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pnone == MAP_FAILED) return 24;
    if (sigsetjmp(g_jmp, 1) == 0) {
        volatile uint8_t v = pnone[4];
        (void)v;
        return 25;
    }
    munmap(pnone, 4096);
    if (g_last_si_code != SEGV_ACCERR || (g_last_err & 1ULL) == 0 || (g_last_err & 2ULL) != 0) return 26;

    // 2c. Nested fault on sigaltstack (SA_ONSTACK | SA_NODEFER)
    uint8_t *outer_p = (uint8_t *)mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    g_nested_inner_page = (uint8_t *)mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (outer_p == MAP_FAILED || g_nested_inner_page == MAP_FAILED) return 27;

    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = nested_segv_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    if (sigaction(SIGSEGV, &sa, NULL) != 0) return 28;

    if (sigsetjmp(g_jmp, 1) == 0) {
        outer_p[0] = 1;
        return 29;
    }
    munmap(outer_p, 4096);
    munmap(g_nested_inner_page, 4096);
    if (g_nested_depth != 2 || !g_outer_onstack_flag) return 30;
    uintptr_t alt_lo = (uintptr_t)g_altstack, alt_hi = alt_lo + sizeof(g_altstack);
    if (g_outer_sp < alt_lo || g_outer_sp >= alt_hi) return 31;
    if (g_inner_sp < alt_lo || g_inner_sp >= g_outer_sp) return 32; // inner frame must sit below outer frame!

    // 2d. SA_RESETHAND
    struct sigaction ur = {0}, old_ur = {0};
    ur.sa_handler = resethand_usr1;
    ur.sa_flags = SA_RESETHAND;
    if (sigaction(SIGUSR1, &ur, NULL) != 0) return 33;
    raise(SIGUSR1);
    if (g_resethand_hits != 1) return 34;
    if (sigaction(SIGUSR1, NULL, &old_ur) != 0 || old_ur.sa_handler != SIG_DFL) return 35;

    // 2e. Unmapped sigaltstack overflow -> Linux force_sigsegv termination (WTERMSIG == SIGSEGV)
    pid_t pid = fork();
    if (pid < 0) return 36;
    if (pid == 0) {
        stack_t bad_ss = {.ss_sp = unmapped, .ss_size = 8192, .ss_flags = 0};
        (void)sigaltstack(&bad_ss, NULL);
        struct sigaction csa = {0};
        csa.sa_sigaction = maperr_handler;
        csa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigaction(SIGSEGV, &csa, NULL);
        *(volatile int *)0x0 = 1;
        _exit(0);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) != pid || !WIFSIGNALED(st) || WTERMSIG(st) != SIGSEGV) return 37;
    return 0;
}

// ---- 3. PROT_EXEC + NX (PROT_READ non-exec PF_INSTR) & dual-mapped MAP_SHARED W^X JIT ----
static int test_xom_and_dual_map_wx(void) {
    // 3a. PROT_EXEC: execute succeeds, write faults with SEGV_ACCERR;
    //     then PROT_READ (NX): instruction fetch faults with SIGSEGV + SEGV_ACCERR + PF_INSTR|PF_PROT|PF_USER (0x15)!
    uint8_t *xom = (uint8_t *)mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (xom == MAP_FAILED) return 40;
    // mov eax, 1337; ret
    const uint8_t code1337[6] = {0xb8, 0x39, 0x05, 0x00, 0x00, 0xc3};
    memcpy(xom, code1337, sizeof(code1337));
    if (mprotect(xom, 4096, PROT_EXEC) != 0) return 41;
    int (*xfn)(void) = (int (*)(void))(uintptr_t)xom;
    if (xfn() != 1337) return 42;

    struct sigaction sa = {0};
    sa.sa_sigaction = maperr_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    if (sigaction(SIGSEGV, &sa, NULL) != 0) return 43;
    g_last_si_code = 0;
    if (sigsetjmp(g_jmp, 1) == 0) {
        xom[0] = 0x90;
        return 44; // write to PROT_EXEC page MUST fault with SEGV_ACCERR!
    }
    if (g_last_si_code != SEGV_ACCERR) return 45;

    // Now mark NX (PROT_READ without PROT_EXEC) and jump into it!
    if (mprotect(xom, 4096, PROT_READ) != 0) return 140;
    g_last_si_code = 0;
    g_last_err = 0;
    if (sigsetjmp(g_jmp, 1) == 0) {
        (void)xfn();
        return 141; // executing PROT_READ (NX) page MUST fault with SIGSEGV!
    }
    munmap(xom, 4096);
    // x86 PF_PROT(1) | PF_USER(4) | PF_INSTR(16) == 0x15
    if (g_last_si_code != SEGV_ACCERR || (g_last_err & 0x17ULL) != 0x15ULL) return 142;

    // 3b. Dual-mapped MAP_SHARED (RW + RX) JIT patching without any mprotect/mmap between calls!
    int mfd = (int)syscall(SYS_memfd_create, "wx_jit", 0);
    if (mfd < 0) return 46;
    if (ftruncate(mfd, 4096) != 0) return 47;
    uint8_t *rw = (uint8_t *)mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
    uint8_t *rx = (uint8_t *)mmap(NULL, 4096, PROT_READ | PROT_EXEC, MAP_SHARED, mfd, 0);
    close(mfd);
    if (rw == MAP_FAILED || rx == MAP_FAILED || rw == rx) return 48;

    const uint8_t c111[6] = {0xb8, 0x6f, 0x00, 0x00, 0x00, 0xc3}; // mov eax, 111; ret
    const uint8_t c222[6] = {0xb8, 0xde, 0x00, 0x00, 0x00, 0xc3}; // mov eax, 222; ret
    memcpy(rw, c111, sizeof(c111));
    int (*jfn)(void) = (int (*)(void))(uintptr_t)rx;
    for (int i = 0; i < 8; ++i) {
        if (jfn() != 111) return 49;
    }
    // Patch through RW alias with zero syscalls before calling RX alias!
    memcpy(rw, c222, sizeof(c222));
    if (jfn() != 222) return 50;
    munmap(rw, 4096);
    munmap(rx, 4096);
    return 0;
}

// ---- 4. True CLONE_VM | CLONE_VFORK shared-memory errno propagation (glibc posix_spawn pattern) ----
static int test_vfork_shared_errno(void) {
    volatile int shared_err = 0;
    pid_t pid = vfork();
    if (pid < 0) return 60;
    if (pid == 0) {
        char *argv[] = {"/no_such_binary_redteam", NULL};
        char *envp[] = {NULL};
        execve("/no_such_binary_redteam", argv, envp);
        shared_err = errno;
        _exit(127);
    }
    // Parent MUST only resume after child _exit(127) and MUST observe child's write in shared VM!
    if (shared_err != ENOENT) return 61;
    int st = 0;
    if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 127) return 62;
    return 0;
}

// ---- 5. Non-leader worker thread calling execve() while siblings spin & sleep ----
static int g_exec_pipe[2];
static _Atomic int g_spin_ready = 0;

static void *spinner_thread(void *arg) {
    (void)arg;
    atomic_fetch_add(&g_spin_ready, 1);
    volatile uint64_t x = 1;
    for (;;) x = x * 6364136223846793005ULL + 1ULL;
    return NULL;
}

static void *blocker_thread(void *arg) {
    (void)arg;
    atomic_fetch_add(&g_spin_ready, 1);
    char c;
    (void)read(g_exec_pipe[0], &c, 1);
    return NULL;
}

static void *execer_thread(void *arg) {
    (void)arg;
    while (atomic_load(&g_spin_ready) < 2) sched_yield();
    if ((pid_t)syscall(SYS_gettid) == getpid()) _exit(91);
    char *argv[] = {"/exec_target.elf", NULL};
    char *envp[] = {"PATH=/", NULL};
    execve("/exec_target.elf", argv, envp);
    _exit(92);
}

static int test_nonleader_execve(void) {
    int out_pipe[2];
    if (pipe(out_pipe) != 0) return 70;
    pid_t pid = fork();
    if (pid < 0) return 71;
    if (pid == 0) {
        close(out_pipe[0]);
        dup2(out_pipe[1], STDOUT_FILENO);
        close(out_pipe[1]);
        if (pipe(g_exec_pipe) != 0) _exit(90);
        pthread_t t1, t2, t3;
        if (pthread_create(&t1, NULL, spinner_thread, NULL) != 0) _exit(93);
        if (pthread_create(&t2, NULL, blocker_thread, NULL) != 0) _exit(94);
        if (pthread_create(&t3, NULL, execer_thread, NULL) != 0) _exit(95);
        // Main thread also blocks in futex (pthread_join) until killed by t3's execve!
        pthread_join(t1, NULL);
        _exit(96);
    }
    close(out_pipe[1]);
    char buf[128] = {0};
    size_t used = 0;
    while (used + 1 < sizeof(buf)) {
        ssize_t n = read(out_pipe[0], buf + used, sizeof(buf) - 1 - used);
        if (n <= 0) break;
        used += (size_t)n;
    }
    close(out_pipe[0]);
    int st = 0;
    if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 55) return 72;
    if (strstr(buf, "NONLEADER_EXEC_OK") == NULL) return 73;
    return 0;
}

// ---- 6. Main thread SYS_exit while worker thread survives + Robust mutex EOWNERDEAD ----
static void *survivor_worker(void *arg) {
    (void)arg;
    usleep(15000);
    _exit(77);
}

static pthread_mutex_t g_robust_mtx;
static void *dying_lock_owner(void *arg) {
    (void)arg;
    if (pthread_mutex_lock(&g_robust_mtx) != 0) _exit(97);
    // Exit thread WITHOUT unlocking! Kernel must walk robust_list and set FUTEX_OWNER_DIED.
    return NULL;
}

static int test_main_thread_exit_and_robust_futex(void) {
    pid_t pid = fork();
    if (pid < 0) return 80;
    if (pid == 0) {
        pthread_t w;
        if (pthread_create(&w, NULL, survivor_worker, NULL) != 0) _exit(81);
        pthread_detach(w);
        // Exit ONLY the main thread via SYS_exit (NOT exit_group)!
        syscall(SYS_exit, 0);
        _exit(82);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 77) return 83;

    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    if (pthread_mutexattr_setrobust(&ma, PTHREAD_MUTEX_ROBUST) != 0) return 84;
    if (pthread_mutex_init(&g_robust_mtx, &ma) != 0) return 85;
    pthread_mutexattr_destroy(&ma);

    pthread_t owner;
    if (pthread_create(&owner, NULL, dying_lock_owner, NULL) != 0) return 86;
    pthread_join(owner, NULL);

    int lrc = pthread_mutex_lock(&g_robust_mtx);
    if (lrc != EOWNERDEAD) return 87;
    if (pthread_mutex_consistent(&g_robust_mtx) != 0) return 88;
    if (pthread_mutex_unlock(&g_robust_mtx) != 0) return 89;
    pthread_mutex_destroy(&g_robust_mtx);
    return 0;
}

// ---- 7. Multi-threaded fork() during mmap/mprotect/munmap churn ----
static _Atomic int g_fork_churn_stop = 0;
static void *fork_churner(void *arg) {
    (void)arg;
    while (!atomic_load(&g_fork_churn_stop)) {
        uint8_t *p = (uint8_t *)mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) _exit(98);
        p[0] = 0x42;
        p[8192] = 0x24;
        mprotect(p, 4096, PROT_READ);
        munmap(p, 16384);
    }
    return NULL;
}

static int test_mt_fork_under_churn(void) {
    pthread_t c1, c2;
    if (pthread_create(&c1, NULL, fork_churner, NULL) != 0) return 90;
    if (pthread_create(&c2, NULL, fork_churner, NULL) != 0) return 91;
    for (int i = 0; i < 6; ++i) {
        pid_t pid = fork();
        if (pid < 0) return 92;
        if (pid == 0) {
            uint8_t *m = (uint8_t *)mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (m == MAP_FAILED) _exit(93);
            m[100] = (uint8_t)(0x30 + i);
            _exit(m[100] == (uint8_t)(0x30 + i) ? (40 + i) : 94);
        }
        int st = 0;
        if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != (40 + i)) return 95;
    }
    atomic_store(&g_fork_churn_stop, 1);
    pthread_join(c1, NULL);
    pthread_join(c2, NULL);
    return 0;
}

// ---- 8. High-contention multi-thread LOCK XADD/CMPXCHG (aligned + cross-page) & CoW REP MOVSB TLB ----
typedef struct {
    _Atomic uint64_t aligned_xadd;
    _Atomic uint64_t aligned_cas;
    uint8_t *cross_page_ptr;
} AtomicArena;

static void *atomic_hammer_worker(void *arg) {
    AtomicArena *a = (AtomicArena *)arg;
    for (int i = 0; i < 4000; ++i) {
        atomic_fetch_add_explicit(&a->aligned_xadd, 1, memory_order_seq_cst);
    }
    for (int i = 0; i < 1500; ++i) {
        uint64_t cur = atomic_load_explicit(&a->aligned_cas, memory_order_relaxed);
        while (!atomic_compare_exchange_weak_explicit(&a->aligned_cas, &cur, cur + 1,
                                                      memory_order_seq_cst, memory_order_relaxed)) {
        }
    }
    uint8_t *up = a->cross_page_ptr;
    for (int i = 0; i < 300; ++i) {
        uint64_t one = 1;
        __asm__ volatile("lock xaddq %0, (%1)" : "+r"(one) : "r"(up) : "memory", "cc");
    }
    return NULL;
}

static int test_mt_atomics_and_cow_store_state(void) {
    uint8_t *pages = (uint8_t *)mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pages == MAP_FAILED) return 100;
    memset(pages, 0, 8192);
    AtomicArena arena = {.aligned_xadd = 0, .aligned_cas = 0, .cross_page_ptr = pages + 4093};
    pthread_t th[6];
    for (int i = 0; i < 6; ++i) {
        if (pthread_create(&th[i], NULL, atomic_hammer_worker, &arena) != 0) return 101;
    }
    for (int i = 0; i < 6; ++i) pthread_join(th[i], NULL);
    uint64_t cross_val = 0;
    memcpy(&cross_val, pages + 4093, 8);
    munmap(pages, 8192);
    if (arena.aligned_xadd != 24000ULL || arena.aligned_cas != 9000ULL || cross_val != 1800ULL) return 102;

    // CoW page split via IR_STORE_STATE (REP MOVSB) after warming read TLB:
    uint8_t *cow = (uint8_t *)mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (cow == MAP_FAILED) return 103;
    memcpy(cow, "BEFORE_COW_12345", 16);
    pid_t pid = fork();
    if (pid < 0) return 104;
    if (pid == 0) {
        // 1. Warm fast->tlb.rtag on the shared CoW page via scalar load:
        volatile uint64_t warm = *(volatile uint64_t *)cow;
        (void)warm;
        // 2. Overwrite via REP MOVSB (IR_STORE_STATE -> mem_write_slow splits CoW page):
        const char *src = "AFTER__COW_67890";
        char *dst = (char *)cow;
        size_t n = 16;
        __asm__ volatile("cld\n\trep movsb" : "+S"(src), "+D"(dst), "+c"(n) : : "memory");
        // 3. Read back via scalar load (MUST see post-split CoW page, NOT stale pre-split rdelta!):
        _exit(memcmp(cow, "AFTER__COW_67890", 16) == 0 ? 66 : 105);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 66) return 106;
    if (memcmp(cow, "BEFORE_COW_12345", 16) != 0) return 107;
    munmap(cow, 4096);
    return 0;
}

int main(int argc, char **argv) {
    // Optional mode `--check-v2-sigill`: verifies `--cpu x86-64-v2` traps AVX2 with SIGILL!
    if (argc > 1 && strcmp(argv[1], "--check-v2-sigill") == 0) {
        struct sigaction sa = {0};
        sa.sa_sigaction = maperr_handler;
        sa.sa_flags = SA_SIGINFO;
        if (sigaction(SIGILL, &sa, NULL) != 0) return 111;
        if (sigsetjmp(g_jmp, 1) == 0) {
            // vpaddd ymm0, ymm0, ymm0 (c5 fd fe c0)
            __asm__ volatile(".byte 0xc5, 0xfd, 0xfe, 0xc0" : : : "memory");
            return 112; // MUST NOT reach here on x86-64-v2!
        }
        puts("V2_SIGILL_OK");
        return 0;
    }

    stack_t ss = {.ss_sp = g_altstack, .ss_size = sizeof(g_altstack), .ss_flags = 0};
    if (sigaltstack(&ss, NULL) != 0) return 1;

    int rc;
    if ((rc = test_df_and_si_code()) != 0) return rc;
    if ((rc = test_nested_altstack_and_fault_codes()) != 0) return rc;
    if ((rc = test_xom_and_dual_map_wx()) != 0) return rc;
    if ((rc = test_vfork_shared_errno()) != 0) return rc;
    if ((rc = test_nonleader_execve()) != 0) return rc;
    if ((rc = test_main_thread_exit_and_robust_futex()) != 0) return rc;
    if ((rc = test_mt_fork_under_churn()) != 0) return rc;
    if ((rc = test_mt_atomics_and_cow_store_state()) != 0) return rc;

    puts("REDTEAM_X64_OK df=1 nested_alt=1 xom_wx=1 vfork_err=1 nonleader_exec=1 robust=1 mt_fork=6 atomics=24000");
    return 0;
}
EOF

"$zig" cc -target x86_64-linux-musl -O2 -fPIE -static-pie \
    "$out/exec_target.c" -o "$out/root/exec_target.elf"
"$zig" cc -target x86_64-linux-musl -O2 -pthread -fPIE -static-pie \
    "$out/redteam.c" -lm -o "$out/root/redteam.elf"

# Build a dynamically mmap'd read-only code module (/lib/plug_code.bin) + two different-sized
# PT_INTERP (/lib/mini_ld.so) binaries + a 30x vfork+execve subprocess storm driver:
python3 - "$out/root/lib/plug_code.bin" <<'PYPLUG'
import sys
# x86-64 PIC function: uint64_t plug_fn(uint64_t rdi) { for (int ecx=32; ecx; --ecx) rdi = rdi * 13 + 7; return rdi; }
# 48 89 f8             mov rax, rdi
# b9 20 00 00 00       mov ecx, 32
# 48 6b c0 0d          imul rax, rax, 13
# 48 83 c0 07          add rax, 7
# ff c9                dec ecx
# 75 f4                jnz -12
# c3                   ret
code = bytes.fromhex("4889f8b920000000486bc00d4883c007ffc975f4c3")
with open(sys.argv[1], "wb") as f:
    f.write(code.ljust(4096, b"\x90"))
PYPLUG

cat >"$out/dyn_plug.c" <<'EOF'
#include <stdint.h>
#ifndef EXTRA_PAD_BYTES
#define EXTRA_PAD_BYTES 16
#endif
__attribute__((used)) static const unsigned char g_pad[EXTRA_PAD_BYTES] = {1, 2, 3, 4};

static long sys3(long n, long a, long b, long c) {
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c) : "rcx", "r11", "memory");
    return r;
}
static long sys6(long n, long a, long b, long c, long d, long e, long f) {
    long r;
    register long r10 __asm__("r10") = d;
    register long r8  __asm__("r8")  = e;
    register long r9  __asm__("r9")  = f;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory");
    return r;
}

void _app_start(void) {
    // openat(AT_FDCWD=-100, "/lib/plug_code.bin", O_RDONLY=0, 0)
    long fd = sys6(257, -100, (long)"/lib/plug_code.bin", 0, 0, 0, 0);
    if (fd < 0) sys3(231, 91, 0, 0);
    // mmap(NULL, 4096, PROT_READ|PROT_EXEC = 5, MAP_PRIVATE = 2, fd, 0)
    long addr = sys6(9, 0, 4096, 5, 2, fd, 0);
    sys3(3, fd, 0, 0); // close(fd)
    if (addr < 0 && addr > -4096) sys3(231, 92, 0, 0);
    uint64_t (*fn)(uint64_t) = (uint64_t (*)(uint64_t))(uintptr_t)addr;
    uint64_t v = fn(0x1234ULL + g_pad[0]);
    sys3(11, addr, 4096, 0); // munmap
    sys3(231, (v != 0) ? 0 : 93, 0, 0);
    __builtin_unreachable();
}
EOF

"$zig" cc -target x86_64-linux-musl -O2 -nostdlib -fPIE -pie -DEXTRA_PAD_BYTES=16 \
    -Wl,-e,_app_start -Wl,--dynamic-linker=/lib/mini_ld.so \
    "$out/dyn_plug.c" "$out/root/lib/mini_ld.so" -o "$out/root/dyn_plug_a.elf"
"$zig" cc -target x86_64-linux-musl -O2 -nostdlib -fPIE -pie -DEXTRA_PAD_BYTES=81920 \
    -Wl,-e,_app_start -Wl,--dynamic-linker=/lib/mini_ld.so \
    "$out/dyn_plug.c" "$out/root/lib/mini_ld.so" -o "$out/root/dyn_plug_b.elf"

cat >"$out/storm.c" <<'EOF'
#include <fcntl.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void) {
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull < 0) return 10;
    static const char *progs[3] = {"/dyn_plug_a.elf", "/dyn_plug_b.elf", "/child_helper.elf"};
    for (int i = 0; i < 30; ++i) {
        const char *p = progs[i % 3];
        pid_t pid = vfork();
        if (pid < 0) return 11;
        if (pid == 0) {
            dup2(devnull, STDOUT_FILENO);
            char *argv[] = {(char *)p, "ok", NULL};
            char *envp[] = {"PATH=/", NULL};
            execve(p, argv, envp);
            _exit(99);
        }
        int st = 0;
        if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) return 12;
    }
    close(devnull);
    puts("STORM_30X_OK");
    return 0;
}
EOF
"$zig" cc -target x86_64-linux-musl -O2 -fPIE -static-pie \
    "$out/storm.c" -o "$out/root/storm.elf"

# Out-of-order shared-library (.so) loading test:
# Build two real multi-segment PIC ELF ET_DYN shared libraries (-z separate-code: PT_LOAD[0] is
# PF_R at offset 0, PT_LOAD[1] is PF_R|PF_X .text mapped with MAP_FIXED, using RIP-relative data
# so compiled blocks depend on guest_pc). Verify that loading [libalpha.so, libbeta.so] vs
# [libbeta.so, libalpha.so] across processes assigns identical base VAs in the deterministic hint
# band, hits IrJitShare without recompiling, and falls back cleanly when the hinted slot collides.
cat >"$out/dso_lib.c" <<'EOF'
#include <stdint.h>

static const uint64_t k_tab[8] = {
    0x9e3779b97f4a7c15ULL ^ DSO_SEED,
    0xbf58476d1ce4e5b9ULL ^ DSO_SEED,
    0x94d049bb133111ebULL ^ DSO_SEED,
    0x517cc1b727220a95ULL ^ DSO_SEED,
    0x2545f4914f6cdd1dULL ^ DSO_SEED,
    0xd6e8feb86659fd93ULL ^ DSO_SEED,
    0xa5a3564e27f8862dULL ^ DSO_SEED,
    0x3c79ac492ba7b653ULL ^ DSO_SEED,
};

__attribute__((used, section(".rodata.pad")))
static const unsigned char k_pad[DSO_PAD] = {1};

__attribute__((noinline))
static uint64_t dso_round(uint64_t acc, unsigned i) {
    uint64_t k = k_tab[i & 7u] + k_pad[0];
    acc ^= k + (acc << 7) + (acc >> 3);
    return acc * 0x9e3779b97f4a7c15ULL + DSO_SEED;
}

__attribute__((visibility("default")))
uint64_t dso_entry(uint64_t x) {
    uint64_t acc = x ^ DSO_SEED;
    for (unsigned i = 0; i < 64; ++i) acc = dso_round(acc, i);
    return acc;
}
EOF

"$zig" cc -target x86_64-linux-musl -O2 -shared -fPIC -nostdlib \
    -DDSO_SEED=0x1111222233334444ULL -DDSO_PAD=40960 \
    -Wl,-e,dso_entry "$out/dso_lib.c" -o "$out/root/lib/libalpha.so"
"$zig" cc -target x86_64-linux-musl -O2 -shared -fPIC -nostdlib \
    -DDSO_SEED=0x5555666677778888ULL -DDSO_PAD=73728 \
    -Wl,-e,dso_entry "$out/dso_lib.c" -o "$out/root/lib/libbeta.so"

cat >"$out/dlopen_order.c" <<'EOF'
#include <elf.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct {
    uint8_t *base;
    size_t span;
    uint64_t (*entry)(uint64_t);
} LoadedDso;

static int mini_dlopen(const char *path, LoadedDso *out) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    uint8_t hdr_buf[1024];
    ssize_t n = pread(fd, hdr_buf, sizeof(hdr_buf), 0);
    if (n < (ssize_t)sizeof(Elf64_Ehdr)) { close(fd); return -2; }
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)hdr_buf;
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 || eh->e_type != ET_DYN) { close(fd); return -3; }
    if (eh->e_phoff + (size_t)eh->e_phnum * sizeof(Elf64_Phdr) > (size_t)n) { close(fd); return -4; }
    const Elf64_Phdr *ph = (const Elf64_Phdr *)(hdr_buf + eh->e_phoff);

    uint64_t min_v = UINT64_MAX, max_v = 0;
    int first_prot = PROT_READ;
    int seen = 0;
    for (unsigned i = 0; i < eh->e_phnum; ++i) {
        if (ph[i].p_type != PT_LOAD) continue;
        uint64_t lo = ph[i].p_vaddr & ~UINT64_C(0xfff);
        uint64_t hi = (ph[i].p_vaddr + ph[i].p_memsz + 0xfffULL) & ~UINT64_C(0xfff);
        if (!seen) {
            first_prot = ((ph[i].p_flags & PF_R) ? PROT_READ : 0) |
                         ((ph[i].p_flags & PF_W) ? PROT_WRITE : 0) |
                         ((ph[i].p_flags & PF_X) ? PROT_EXEC : 0);
            seen = 1;
        }
        if (lo < min_v) min_v = lo;
        if (hi > max_v) max_v = hi;
    }
    if (!seen || min_v != 0 || max_v <= min_v) { close(fd); return -5; }

    // Reserve full ET_DYN span with start == NULL and offset == 0, matching musl's map_library().
    uint8_t *base = (uint8_t *)mmap(NULL, (size_t)max_v, first_prot, MAP_PRIVATE, fd, 0);
    if (base == MAP_FAILED) { close(fd); return -6; }

    for (unsigned i = 0; i < eh->e_phnum; ++i) {
        if (ph[i].p_type != PT_LOAD) continue;
        uint64_t seg_lo = ph[i].p_vaddr & ~UINT64_C(0xfff);
        uint64_t seg_off = ph[i].p_offset & ~UINT64_C(0xfff);
        uint64_t file_hi = (ph[i].p_vaddr + ph[i].p_filesz + 0xfffULL) & ~UINT64_C(0xfff);
        uint64_t mem_hi = (ph[i].p_vaddr + ph[i].p_memsz + 0xfffULL) & ~UINT64_C(0xfff);
        int prot = ((ph[i].p_flags & PF_R) ? PROT_READ : 0) |
                   ((ph[i].p_flags & PF_W) ? PROT_WRITE : 0) |
                   ((ph[i].p_flags & PF_X) ? PROT_EXEC : 0);
        if (i > 0 && file_hi > seg_lo) {
            if (mmap(base + seg_lo, (size_t)(file_hi - seg_lo), prot,
                     MAP_PRIVATE | MAP_FIXED, fd, (off_t)seg_off) == MAP_FAILED) {
                munmap(base, (size_t)max_v);
                close(fd);
                return -7;
            }
        }
        if ((prot & PROT_WRITE) && ph[i].p_memsz > ph[i].p_filesz) {
            size_t bss_off = (size_t)(ph[i].p_vaddr + ph[i].p_filesz);
            size_t tail = (size_t)file_hi - bss_off;
            if (file_hi > bss_off) memset(base + bss_off, 0, tail);
            if (mem_hi > file_hi) {
                if (mmap(base + file_hi, (size_t)(mem_hi - file_hi), prot,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) {
                    munmap(base, (size_t)max_v);
                    close(fd);
                    return -8;
                }
            }
        }
    }
    close(fd);
    out->base = base;
    out->span = (size_t)max_v;
    out->entry = (uint64_t (*)(uint64_t))(uintptr_t)(base + eh->e_entry);
    return 0;
}

static int run_child_mode(const char *mode, uint64_t collide_addr) {
    if (strcmp(mode, "AB") == 0) {
        LoadedDso a, b;
        if (mini_dlopen("/lib/libalpha.so", &a) != 0) return 21;
        void *noise = mmap(NULL, 262144, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (noise == MAP_FAILED) return 22;
        if (mini_dlopen("/lib/libbeta.so", &b) != 0) return 23;
        uint64_t va = a.entry(0x12345678ULL);
        uint64_t vb = b.entry(0x87654321ULL);
        printf("ORDER_AB alpha=0x%llx beta=0x%llx va=0x%llx vb=0x%llx\n",
               (unsigned long long)(uintptr_t)a.base,
               (unsigned long long)(uintptr_t)b.base,
               (unsigned long long)va, (unsigned long long)vb);
        return 0;
    }
    if (strcmp(mode, "BA") == 0) {
        void *noise = mmap(NULL, 524288, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (noise == MAP_FAILED) return 31;
        LoadedDso b, a;
        if (mini_dlopen("/lib/libbeta.so", &b) != 0) return 32;
        if (mini_dlopen("/lib/libalpha.so", &a) != 0) return 33;
        uint64_t vb = b.entry(0x87654321ULL);
        uint64_t va = a.entry(0x12345678ULL);
        printf("ORDER_BA alpha=0x%llx beta=0x%llx va=0x%llx vb=0x%llx\n",
               (unsigned long long)(uintptr_t)a.base,
               (unsigned long long)(uintptr_t)b.base,
               (unsigned long long)va, (unsigned long long)vb);
        return 0;
    }
    if (strcmp(mode, "COLLIDE") == 0) {
        void *blocker = mmap((void *)(uintptr_t)collide_addr, 4096, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS | 0x100000 /* MAP_FIXED_NOREPLACE */, -1, 0);
        if (blocker != (void *)(uintptr_t)collide_addr) return 41;
        LoadedDso b;
        if (mini_dlopen("/lib/libbeta.so", &b) != 0) return 42;
        if ((uint64_t)(uintptr_t)b.base == collide_addr) return 43;
        uint64_t vb = b.entry(0x87654321ULL);
        printf("ORDER_COLLIDE beta=0x%llx vb=0x%llx\n",
               (unsigned long long)(uintptr_t)b.base, (unsigned long long)vb);
        return 0;
    }
    return 99;
}

static int spawn_capture(const char *mode, const char *arg2, char *buf, size_t cap) {
    int pfd[2];
    if (pipe(pfd) != 0) return -1;
    pid_t pid = vfork();
    if (pid < 0) return -1;
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        close(pfd[1]);
        char *argv[] = {"/dlopen_order.elf", (char *)mode, (char *)arg2, NULL};
        char *envp[] = {"PATH=/", NULL};
        execve("/dlopen_order.elf", argv, envp);
        _exit(127);
    }
    close(pfd[1]);
    size_t used = 0;
    while (used + 1 < cap) {
        ssize_t n = read(pfd[0], buf + used, cap - 1 - used);
        if (n <= 0) break;
        used += (size_t)n;
    }
    buf[used] = '\0';
    close(pfd[0]);
    int st = 0;
    if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st)) return -1;
    return WEXITSTATUS(st);
}

int main(int argc, char **argv) {
    if (argc >= 2) {
        uint64_t caddr = (argc >= 3 && argv[2]) ? strtoull(argv[2], NULL, 0) : 0;
        return run_child_mode(argv[1], caddr);
    }

    char out_ab[256], out_ba[256], out_col[256];
    if (spawn_capture("AB", NULL, out_ab, sizeof(out_ab)) != 0) return 10;
    if (spawn_capture("BA", NULL, out_ba, sizeof(out_ba)) != 0) return 11;

    unsigned long long a1 = 0, b1 = 0, va1 = 0, vb1 = 0;
    unsigned long long a2 = 0, b2 = 0, va2 = 0, vb2 = 0;
    if (sscanf(out_ab, "ORDER_AB alpha=0x%llx beta=0x%llx va=0x%llx vb=0x%llx", &a1, &b1, &va1, &vb1) != 4)
        return 12;
    if (sscanf(out_ba, "ORDER_BA alpha=0x%llx beta=0x%llx va=0x%llx vb=0x%llx", &a2, &b2, &va2, &vb2) != 4)
        return 13;

    // 1. Deterministic base-address parity regardless of dlopen order or prior heap allocations:
    if (a1 != a2 || b1 != b2 || a1 == b1) return 14;
    if (va1 != va2 || vb1 != vb2) return 15;
    // Must lie in macOS B4's [8 GiB, 448 GiB) 2 MiB-aligned hint band:
    if (a1 < 0x200000000ULL || a1 >= 0x7000000000ULL || (a1 & 0x1fffffULL) != 0) return 16;
    if (b1 < 0x200000000ULL || b1 >= 0x7000000000ULL || (b1 & 0x1fffffULL) != 0) return 17;

    // 2. Run 8 alternating AB/BA child processes so IrJitShare serves both libraries at 100% hit rate:
    for (int i = 0; i < 8; ++i) {
        char tmp[256];
        if (spawn_capture((i & 1) ? "BA" : "AB", NULL, tmp, sizeof(tmp)) != 0) return 18;
    }

    // 3. Pre-occupying beta's preferred base VA must fall back cleanly to top-down placement:
    char hex_b[32];
    snprintf(hex_b, sizeof(hex_b), "0x%llx", b1);
    if (spawn_capture("COLLIDE", hex_b, out_col, sizeof(out_col)) != 0) return 19;
    unsigned long long b_col = 0, vb_col = 0;
    if (sscanf(out_col, "ORDER_COLLIDE beta=0x%llx vb=0x%llx", &b_col, &vb_col) != 2) return 20;
    if (b_col == b1 || vb_col != vb1) return 21;

    printf("DLOPEN_ORDER_OK alpha=0x%llx beta=0x%llx fallback=0x%llx\n", a1, b1, b_col);
    return 0;
}
EOF
"$zig" cc -target x86_64-linux-musl -O2 -fPIE -static-pie \
    "$out/dlopen_order.c" -o "$out/root/dlopen_order.elf"

# ---- 6. AVX2 256-bit SIMD + Deep-Call RAS Throughput & Rosetta 2 Parity Benchmark ----
cat >"$out/avx2_ras.c" <<'EOF'
#include <immintrin.h>
#include <stdint.h>
#include <stdio.h>

typedef uint64_t (*VmOpFn)(uint64_t, uint64_t);

__attribute__((noinline)) static uint64_t op_a(uint64_t x, uint64_t y) { return (x + y * 5u) ^ (x >> 11); }
__attribute__((noinline)) static uint64_t op_b(uint64_t x, uint64_t y) { return (x ^ (y + 0x9e3779b9u)) * 3u; }
__attribute__((noinline)) static uint64_t op_c(uint64_t x, uint64_t y) { return (x - y) + ((x << 7) | (x >> 57)); }
__attribute__((noinline)) static uint64_t op_d(uint64_t x, uint64_t y) { return (x * 6364136223846793005ULL) ^ y; }

__attribute__((noinline)) static uint64_t eval_tree(uint32_t depth, uint64_t x, const VmOpFn *vtbl) {
    uint64_t v = vtbl[depth & 3u](x, depth + 17u);
    if (depth == 0) return v;
    return eval_tree(depth - 1u, v, vtbl) + vtbl[(depth + 1u) & 3u](v, depth);
}

__attribute__((noinline)) static uint64_t avx2_kernel(uint32_t rounds) {
    _Alignas(32) static const uint8_t init_a[32] = {
        1, 129, 42, 250, 127, 128, 3, 200, 19, 88, 170, 255, 0, 64, 99, 140,
        201, 15, 77, 130, 254, 12, 81, 127, 128, 5, 60, 190, 33, 111, 222, 9,
    };
    _Alignas(32) static const uint8_t init_b[32] = {
        7, 120, 99, 14, 127, 128, 250, 60, 31, 45, 85, 19, 255, 32, 101, 210,
        44, 180, 23, 129, 6, 240, 73, 128, 127, 90, 11, 67, 205, 52, 13, 155,
    };
    _Alignas(32) static const uint8_t perm[32] = {
        3, 14, 1, 15, 9, 2, 6, 5, 0x80, 11, 8, 4, 13, 7, 10, 12,
        15, 0, 12, 7, 0x80, 3, 9, 1, 14, 6, 2, 11, 5, 8, 13, 4,
    };
    __m256i a = _mm256_load_si256((const __m256i *)init_a);
    __m256i b = _mm256_load_si256((const __m256i *)init_b);
    __m256i p = _mm256_load_si256((const __m256i *)perm);
    __m256 fa = _mm256_set_ps(1.25f, -2.5f, 3.75f, -4.0f, 0.5f, 6.25f, -7.5f, 8.125f);
    __m256 fb = _mm256_set_ps(2.0f,  1.5f, -1.25f, 0.5f, -3.0f, 2.25f,  4.5f, -0.75f);

    for (uint32_t i = 0; i < rounds; ++i) {
        __m256i s1 = _mm256_adds_epu8(a, b);
        __m256i s2 = _mm256_subs_epi8(a, b);
        __m256i mn = _mm256_min_epi16(s1, s2);
        __m256i mx = _mm256_max_epu16(s1, b);
        __m256i av = _mm256_avg_epu8(_mm256_abs_epi8(s2), p);
        __m256i sh = _mm256_shuffle_epi8(mx, p);
        __m256i gt = _mm256_cmpgt_epi32(mn, sh);
        __m256i bl = _mm256_blendv_epi8(av, sh, gt);
        a = _mm256_permute4x64_epi64(_mm256_add_epi32(a, bl), 0x39);
        b = _mm256_xor_si256(b, _mm256_mullo_epi32(a, _mm256_cvtepu16_epi32(_mm256_castsi256_si128(av))));

        __m256 fm = _mm256_cmp_ps(fa, fb, 1);
        __m256 fn = _mm256_blendv_ps(_mm256_max_ps(fa, fb), _mm256_min_ps(fa, fb), fm);
        fa = _mm256_add_ps(_mm256_mul_ps(fn, _mm256_set1_ps(0.5f)), _mm256_cvtepi32_ps(_mm256_and_si256(a, _mm256_set1_epi32(7))));
    }
    _Alignas(32) uint64_t q[4], fq[4];
    _mm256_store_si256((__m256i *)q, _mm256_xor_si256(a, b));
    _mm256_store_si256((__m256i *)fq, _mm256_castps_si256(fa));
    return q[0] ^ q[1] ^ q[2] ^ q[3] ^ fq[0] ^ fq[1] ^ fq[2] ^ fq[3];
}

int main(void) {
    static const VmOpFn vtbl[4] = {op_a, op_b, op_c, op_d};
    uint64_t r = UINT64_C(0x9e3779b97f4a7c15);
    for (uint32_t i = 0; i < 40000; ++i) {
        r ^= eval_tree(12u, r + i, vtbl);
    }
    uint64_t v = avx2_kernel(150000);
    printf("AVX2_RAS_OK ras=%016llx vec=%016llx\n", (unsigned long long)r, (unsigned long long)v);
    return 0;
}
EOF
"$zig" cc -target x86_64-linux-musl -O2 -mavx2 -fno-sanitize=undefined -fPIE -static-pie \
    "$out/avx2_ras.c" -o "$out/root/avx2_ras.elf"

# ---- 7. FMA3 + AES-NI + PCLMULQDQ + CRC32C + AVX2 Media & V128 RA Benchmark ----
cat >"$out/fma_crypto_media.c" <<'EOF'
#include <immintrin.h>
#include <stdint.h>
#include <stdio.h>

__attribute__((noinline)) static uint64_t fma_media_crypto_kernel(uint32_t rounds) {
    _Alignas(16) static const uint8_t rk0[16] = {0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f};
    _Alignas(16) static const uint8_t rk1[16] = {0xd6,0xaa,0x74,0xfd,0xd2,0xaf,0x72,0xfa,0xda,0xa6,0x78,0xf1,0xd6,0xab,0x76,0xfe};
    _Alignas(16) static const uint8_t rk2[16] = {0xb6,0x92,0xcf,0x0b,0x64,0x3d,0xbd,0xf1,0xbe,0x9b,0xc5,0x00,0x68,0x30,0xb3,0xfe};

    __m128i aes_s = _mm_set_epi64x((long long)UINT64_C(0x0011223344556677), (long long)UINT64_C(0x8899aabbccddeeff));
    __m128i k0 = _mm_load_si128((const __m128i *)rk0);
    __m128i k1 = _mm_load_si128((const __m128i *)rk1);
    __m128i k2 = _mm_load_si128((const __m128i *)rk2);
    __m128i dk1 = _mm_aesimc_si128(k1);

    __m256 fa = _mm256_set_ps(1.125f, -2.25f, 3.375f, -0.5f, 0.75f, 4.5f, -1.75f, 2.5f);
    __m256 fb = _mm256_set_ps(0.5f,   -0.25f, 0.75f,  1.25f, -0.5f, 0.25f, -0.5f, 0.875f);
    __m256 fc = _mm256_set_ps(0.25f,   1.5f, -2.0f,   0.125f, 3.0f, -1.25f, 0.5f, -0.75f);
    __m256 scale = _mm256_set1_ps(0.5f);

    __m256i va = _mm256_set_epi16(-32000, -129, 127, 255, -1024, 2048, -77, 30000,
                                  15, -256, 512, -16384, 8192, -33, 199, -4096);
    __m256i vb = _mm256_set_epi16(123, -456, 789, -321, 654, -987, 111, -222,
                                  333, -444, 555, -666, 777, -888, 999, -1001);
    __m256i sh = _mm256_set_epi32(7, 0, 13, 3, 19, 1, 5, 11);
    __m256i pm = _mm256_set_epi32(2, 7, 0, 5, 6, 1, 4, 3);
    uint64_t crc = 0xffffffffULL;

    for (uint32_t i = 0; i < rounds; ++i) {
        // Multi-instruction FMA3 chain (stays in host vector regs across block via V128 PUT->GET forwarding + RA):
        __m256 t0 = _mm256_fmadd_ps(fa, fb, fc);
        __m256 t1 = _mm256_fmsub_ps(t0, scale, fb);
        __m256 t2 = _mm256_fnmadd_ps(t1, scale, fc);
        fa = _mm256_fmaddsub_ps(t2, scale, fb);
        fc = _mm256_permutevar8x32_ps(t1, pm);

        // AVX2 media narrowing / multiply-add / high-multiply / SAD / variable shift chain:
        __m256i m0 = _mm256_madd_epi16(va, vb);
        __m256i m1 = _mm256_maddubs_epi16(va, vb);
        __m256i h0 = _mm256_mulhi_epi16(m1, vb);
        __m256i s0 = _mm256_srav_epi32(m0, sh);
        __m256i s1 = _mm256_sllv_epi32(s0, sh);
        __m256i pk = _mm256_packus_epi16(_mm256_packs_epi32(m0, s1), h0);
        __m256i sd = _mm256_sad_epu8(pk, vb);
        va = _mm256_permutevar8x32_epi32(_mm256_xor_si256(pk, sd), pm);
        vb = _mm256_add_epi16(vb, h0);

        // AES-NI + PCLMULQDQ + CRC32C hardware crypto/checksum chain:
        aes_s = _mm_aesenc_si128(aes_s, k1);
        aes_s = _mm_aesenclast_si128(aes_s, k2);
        aes_s = _mm_aesdec_si128(aes_s, dk1);
        aes_s = _mm_xor_si128(_mm_aesdeclast_si128(aes_s, k0), _mm_clmulepi64_si128(aes_s, k1, 0x01));
        crc = _mm_crc32_u64(crc, (uint64_t)i ^ UINT64_C(0x9e3779b97f4a7c15));
    }

    _Alignas(32) uint64_t fq[4], iq[4];
    _Alignas(16) uint64_t aq[2];
    _mm256_store_si256((__m256i *)fq, _mm256_castps_si256(_mm256_xor_ps(fa, fc)));
    _mm256_store_si256((__m256i *)iq, _mm256_xor_si256(va, vb));
    _mm_store_si128((__m128i *)aq, aes_s);
    return fq[0] ^ fq[1] ^ fq[2] ^ fq[3] ^ iq[0] ^ iq[1] ^ iq[2] ^ iq[3] ^ aq[0] ^ aq[1] ^ crc;
}

int main(void) {
    uint64_t h = fma_media_crypto_kernel(200000);
    printf("FMA_CRYPTO_MEDIA_OK hash=%016llx\n", (unsigned long long)h);
    return 0;
}
EOF
"$zig" cc -target x86_64-linux-musl -O2 -mavx2 -mfma -maes -mpclmul -msse4.2 -fno-sanitize=undefined -fPIE -static-pie \
    "$out/fma_crypto_media.c" -o "$out/root/fma_crypto_media.elf"

cat >"$out/pure_compute.c" <<'EOF'
#include <immintrin.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

__attribute__((noinline)) static uint64_t bench_scalar_crc(uint32_t iters) {
    uint64_t a = UINT64_C(0x123456789abcdef1);
    uint64_t b = UINT64_C(0xfedcba9876543210);
    uint64_t crc = UINT64_C(0xffffffff);
    for (uint32_t i = 0; i < iters; ++i) {
        crc = _mm_crc32_u64(crc, a ^ (uint64_t)i);
        uint64_t t = a + b;
        a = b ^ (crc & 0xffffu);
        b = t + UINT64_C(0x9e3779b97f4a7c15);
    }
    return a ^ b ^ crc;
}

__attribute__((noinline)) static uint64_t bench_fma256(uint32_t iters) {
    __m256 fa = _mm256_set_ps(1.125f, -2.25f, 3.375f, -0.5f, 0.75f, 4.5f, -1.75f, 2.5f);
    __m256 fb = _mm256_set_ps(0.5f,   -0.25f, 0.375f, 0.625f, -0.5f, 0.25f, -0.375f, 0.5f);
    __m256 fc = _mm256_set_ps(0.25f,   1.5f, -2.0f,   0.125f, 3.0f, -1.25f, 0.5f, -0.75f);
    __m256 scale = _mm256_set1_ps(0.5f);
    for (uint32_t i = 0; i < iters; ++i) {
        fa = _mm256_fmadd_ps(fa, fb, fc);
        fc = _mm256_fmsub_ps(fa, scale, fb);
        fa = _mm256_fnmadd_ps(fc, scale, fa);
        fc = _mm256_fmaddsub_ps(fa, scale, fb);
    }
    _Alignas(32) uint64_t out[4];
    _mm256_store_si256((__m256i *)out, _mm256_castps_si256(_mm256_xor_ps(fa, fc)));
    return out[0] ^ out[1] ^ out[2] ^ out[3];
}

__attribute__((noinline)) static uint64_t bench_aes_clmul(uint32_t iters) {
    _Alignas(16) static const uint8_t rk1[16] = {0xa0,0xfa,0xfe,0x17,0x88,0x54,0x2c,0xb1,0x23,0xa3,0x39,0x39,0x2a,0x6c,0x76,0x05};
    _Alignas(16) static const uint8_t rk2[16] = {0xf2,0xc2,0x95,0xf2,0x7a,0x96,0xb9,0x43,0x59,0x35,0x80,0x7a,0x73,0x59,0xf6,0x7f};
    __m128i s = _mm_set_epi64x((long long)UINT64_C(0x0011223344556677), (long long)UINT64_C(0x8899aabbccddeeff));
    __m128i k1 = _mm_load_si128((const __m128i *)rk1);
    __m128i k2 = _mm_load_si128((const __m128i *)rk2);
    __m128i dk1 = _mm_aesimc_si128(k1);
    for (uint32_t i = 0; i < iters; ++i) {
        s = _mm_aesenc_si128(s, k1);
        s = _mm_aesenclast_si128(s, k2);
        s = _mm_aesdec_si128(s, dk1);
        s = _mm_xor_si128(s, _mm_clmulepi64_si128(s, k1, 0x01));
    }
    _Alignas(16) uint64_t out[2];
    _mm_store_si128((__m128i *)out, s);
    return out[0] ^ out[1];
}

__attribute__((noinline)) static uint64_t bench_mem_stream(uint8_t *buf, size_t nbytes, uint32_t passes) {
    // Unaligned + cross-4K-page 256-bit AVX2 array streaming (exercises Envelope CSE + rw_ext superpage).
    // Offset by 19 bytes so every 4 KiB page boundary is straddled by unaligned vmovdqu loads/stores!
    uint8_t *p = buf + 19;
    size_t len = (nbytes - 64) & ~(size_t)63u;
    __m256i k = _mm256_set1_epi32(0x13579bdf);
    __m256i acc = _mm256_setzero_si256();
    for (uint32_t pass = 0; pass < passes; ++pass) {
        for (size_t off = 0; off < len; off += 64) {
            __m256i v0 = _mm256_loadu_si256((const __m256i *)(p + off));
            __m256i v1 = _mm256_loadu_si256((const __m256i *)(p + off + 32));
            v0 = _mm256_add_epi32(v0, k);
            v1 = _mm256_xor_si256(v1, v0);
            _mm256_storeu_si256((__m256i *)(p + off), v0);
            _mm256_storeu_si256((__m256i *)(p + off + 32), v1);
            acc = _mm256_xor_si256(acc, v1);
        }
    }
    _Alignas(32) uint64_t out[4];
    _mm256_store_si256((__m256i *)out, acc);
    return out[0] ^ out[1] ^ out[2] ^ out[3];
}

__attribute__((noinline)) static uint64_t stack_churn_rec(uint32_t depth, uint64_t seed) {
    // Local stack frame array + callee-saved push/pop spills (exercises chained SUB Envelope CSE + stk_ext).
    volatile uint64_t frame[8];
    frame[0] = seed ^ UINT64_C(0x1111111111111111);
    frame[1] = seed + 0x22222222ULL;
    frame[2] = (seed << 7) ^ frame[0];
    frame[3] = (seed >> 5) + frame[1];
    frame[4] = frame[2] + frame[3];
    frame[5] = frame[4] ^ UINT64_C(0x9e3779b97f4a7c15);
    frame[6] = frame[5] * 3ULL + depth;
    frame[7] = frame[6] ^ frame[0];
    uint64_t r = frame[7];
    if (depth > 0) {
        r ^= stack_churn_rec(depth - 1u, r + 1u);
    }
    return r + frame[1] + frame[3] + frame[5];
}

__attribute__((noinline)) static uint64_t bench_stack_churn(uint32_t iters) {
    uint64_t acc = UINT64_C(0x243f6a8885a308d3);
    for (uint32_t i = 0; i < iters; ++i) {
        acc ^= stack_churn_rec(16u, acc + i);
    }
    return acc;
}

int main(void) {
    static uint8_t stream_buf[2u * 1024u * 1024u + 128u];
    for (size_t i = 0; i < sizeof(stream_buf); ++i) stream_buf[i] = (uint8_t)(i * 37u + 13u);

    // Warm up JIT / Rosetta translation & direct block-chaining tables before timing pure compute:
    volatile uint64_t warm = bench_scalar_crc(2048) ^ bench_fma256(2048) ^ bench_aes_clmul(2048) ^
                             bench_mem_stream(stream_buf, 65536u, 2u) ^ bench_stack_churn(64u);
    (void)warm;

    uint64_t t0 = now_ns();
    uint64_t h1 = bench_scalar_crc(5000000u);
    uint64_t t1 = now_ns();
    uint64_t h2 = bench_fma256(1000000u);
    uint64_t t2 = now_ns();
    uint64_t h3 = bench_aes_clmul(2000000u);
    uint64_t t3 = now_ns();
    uint64_t h4 = bench_mem_stream(stream_buf, 2u * 1024u * 1024u, 32u); // 64 MB read + 64 MB write = 128 MB
    uint64_t t4 = now_ns();
    uint64_t h5 = bench_stack_churn(40000u); // 40k * 17 = 680k stack frames
    uint64_t t5 = now_ns();

    printf("PURE_COMPUTE_OK hash=%016llx scalar_ms=%.2f fma_ms=%.2f aes_ms=%.2f stream_ms=%.2f stack_ms=%.2f\n",
           (unsigned long long)(h1 ^ h2 ^ h3 ^ h4 ^ h5),
           (double)(t1 - t0) / 1e6,
           (double)(t2 - t1) / 1e6,
           (double)(t3 - t2) / 1e6,
           (double)(t4 - t3) / 1e6,
           (double)(t5 - t4) / 1e6);
    return 0;
}
EOF
"$zig" cc -target x86_64-linux-musl -O2 -mavx2 -mfma -maes -mpclmul -msse4.2 -fno-sanitize=undefined -fPIE -static-pie \
    "$out/pure_compute.c" -o "$out/root/pure_compute.elf"

python3 - "$vmia_arm64" "$vmia_rosetta" "$out/root" "$out" <<'PY'
import glob, os, re, subprocess, sys, time

vmia_arm64, vmia_rosetta, root, out_dir = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]
base_env = dict(os.environ)
base_env["VMIA_HOME"] = os.path.join(out_dir, "vmia-home")
base_env.pop("ELFRUN_CACHE_DIR", None)

def run(label, cmd, env=None):
    t0 = time.perf_counter()
    p = subprocess.run(cmd, capture_output=True, text=True, env=env or base_env)
    dt = (time.perf_counter() - t0) * 1000.0
    print(f"  {label:32s} | rc={p.returncode:2d} | {dt:7.1f} ms | {p.stdout.strip()}")
    if p.stderr.strip():
        print(f"    stderr: {p.stderr.strip()}", file=sys.stderr)
    return p.returncode, p.stdout.strip(), dt

rc_j, out_j, t_j = run("VMIA arm64 (--engine ir-jit)", [vmia_arm64, "run", "--engine", "ir-jit", "--root", root, "/bench.elf"])
assert rc_j == 42, f"ir-jit rc={rc_j}"
assert "X64_ON_MACOS_OK machine=x86_64 " in out_j, f"ir-jit bad out={out_j}"

# Default `--engine auto` Rosetta-free automatic takeover on thin arm64 vmia (no `--engine` flag):
rc_auto, out_auto, _ = run("VMIA arm64 (--engine auto)", [vmia_arm64, "run", "--root", root, "/bench.elf"])
assert rc_auto == 42 and out_auto == out_j, f"auto fallback rc={rc_auto} out={out_auto!r}"

# Explicit `--engine shadow` on thin arm64 vmia still exits 125 with a clear message:
p_sh = subprocess.run([vmia_arm64, "run", "--engine", "shadow", "--root", root, "/bench.elf"],
                      capture_output=True, text=True, env=base_env)
assert p_sh.returncode == 125 and ("no x86_64 part" in p_sh.stderr or "install-rosetta" in p_sh.stderr), f"expected 125 on thin arm64 --engine shadow: rc={p_sh.returncode} err={p_sh.stderr!r}"

rc_c, out_c, _ = run("VMIA arm64 closure (fork/thr/sig)", [vmia_arm64, "run", "--engine", "ir-jit", "--root", root, "/closure.elf"])
assert rc_c == 0, f"ir-jit closure rc={rc_c}"
assert "CLOSURE_X64_OK segv=1 alt=1 ticks=36 total=11215130464 dyn=LD_INTERP_OK" in out_c, f"bad closure out={out_c!r}"

rc_rt, out_rt, _ = run("VMIA arm64 red-team torture", [vmia_arm64, "run", "--engine", "ir-jit", "--root", root, "/redteam.elf"])
assert rc_rt == 0, f"ir-jit redteam rc={rc_rt}"
assert "REDTEAM_X64_OK df=1 nested_alt=1 xom_wx=1 vfork_err=1 nonleader_exec=1 robust=1 mt_fork=6 atomics=24000" in out_rt, f"bad redteam out={out_rt!r}"

rc_v2, out_v2, _ = run("VMIA arm64 (--cpu x86-64-v2)", [vmia_arm64, "run", "--engine", "ir-jit", "--cpu", "x86-64-v2", "--root", root, "/redteam.elf", "--check-v2-sigill"])
assert rc_v2 == 0 and "V2_SIGILL_OK" in out_v2, f"v2 sigill rc={rc_v2} out={out_v2!r}"

t0_st = time.perf_counter()
p_st = subprocess.run([vmia_arm64, "run", "--engine", "ir-jit", "--debug", "shadow-stats", "--root", root, "/storm.elf"],
                      capture_output=True, text=True, env=base_env)
dt_st = (time.perf_counter() - t0_st) * 1000.0
m_st = re.search(r"\[ir-jit-share\] enabled=(\d+) published=(\d+) hits=(\d+).*?loaded=(\d+)", p_st.stderr)
assert p_st.returncode == 0 and "STORM_30X_OK" in p_st.stdout, f"storm rc={p_st.returncode} out={p_st.stdout!r} err={p_st.stderr!r}"
assert m_st is not None, f"missing [ir-jit-share] stats in stderr: {p_st.stderr!r}"
en_v, pub_v, hits_v, ld_v = int(m_st.group(1)), int(m_st.group(2)), int(m_st.group(3)), int(m_st.group(4))
print(f"  {'VMIA arm64 30x dyn exec storm':32s} | rc={p_st.returncode:2d} | {dt_st:7.1f} ms | STORM_30X_OK (loaded={ld_v} published={pub_v} shared_hits={hits_v})")
assert en_v == 1 and ld_v == 0 and pub_v > 50 and hits_v >= pub_v * 5, f"unexpected share stats: enabled={en_v} loaded={ld_v} published={pub_v} hits={hits_v}"

# Warm run of /storm.elf in a brand-new OS process: must load 100% of compiled blocks from $VMIA_HOME/cache/ir-jit/*.ijc!
t0_st2 = time.perf_counter()
p_st2 = subprocess.run([vmia_arm64, "run", "--debug", "shadow-stats", "--root", root, "/storm.elf"],
                       capture_output=True, text=True, env=base_env)
dt_st2 = (time.perf_counter() - t0_st2) * 1000.0
m_st2 = re.search(r"\[ir-jit-share\] enabled=(\d+) published=(\d+) hits=(\d+).*?loaded=(\d+)", p_st2.stderr)
assert p_st2.returncode == 0 and "STORM_30X_OK" in p_st2.stdout and m_st2 is not None, f"warm storm failed: rc={p_st2.returncode} err={p_st2.stderr!r}"
pub_w, hits_w, ld_w = int(m_st2.group(2)), int(m_st2.group(3)), int(m_st2.group(4))
ijc_files = glob.glob(os.path.join(base_env["VMIA_HOME"], "cache", "ir-jit", "*.ijc"))
print(f"  {'VMIA arm64 warm disk cache':32s} | rc={p_st2.returncode:2d} | {dt_st2:7.1f} ms | STORM_30X_OK (loaded={ld_w} new_compiled={pub_w - ld_w} files={len(ijc_files)})")
assert ld_w == pub_v and pub_w == ld_w and len(ijc_files) >= 1, f"warm disk cache miss: cold_pub={pub_v} loaded={ld_w} warm_pub={pub_w} files={ijc_files}"

# `--debug no-translation-cache` must bypass disk cache cleanly (`loaded=0`):
p_nc = subprocess.run([vmia_arm64, "run", "--debug", "no-translation-cache", "--debug", "shadow-stats", "--root", root, "/storm.elf"],
                      capture_output=True, text=True, env=base_env)
m_nc = re.search(r"loaded=(\d+)", p_nc.stderr)
assert p_nc.returncode == 0 and m_nc is not None and int(m_nc.group(1)) == 0, f"no-translation-cache did not bypass disk cache: {p_nc.stderr!r}"

t0_dl = time.perf_counter()
p_dl = subprocess.run([vmia_arm64, "run", "--engine", "ir-jit", "--debug", "shadow-stats", "--root", root, "/dlopen_order.elf"],
                      capture_output=True, text=True, env=base_env)
dt_dl = (time.perf_counter() - t0_dl) * 1000.0
m_dl = re.search(r"\[ir-jit-share\] enabled=(\d+) published=(\d+) hits=(\d+).*?loaded=(\d+)", p_dl.stderr)
assert p_dl.returncode == 0 and "DLOPEN_ORDER_OK " in p_dl.stdout, f"dlopen_order rc={p_dl.returncode} out={p_dl.stdout!r} err={p_dl.stderr!r}"
assert m_dl is not None, f"missing [ir-jit-share] stats in dlopen_order stderr: {p_dl.stderr!r}"
dl_en, dl_pub, dl_hits, dl_ld = int(m_dl.group(1)), int(m_dl.group(2)), int(m_dl.group(3)), int(m_dl.group(4))
print(f"  {'VMIA arm64 out-of-order dlopen':32s} | rc={p_dl.returncode:2d} | {dt_dl:7.1f} ms | {p_dl.stdout.strip()} (published={dl_pub} shared_hits={dl_hits})")
assert dl_en == 1 and dl_ld == 0 and dl_hits >= dl_pub * 4, f"unexpected dlopen share stats: enabled={dl_en} loaded={dl_ld} published={dl_pub} hits={dl_hits}"

# Warm run of /dlopen_order.elf across OS processes: dynamically dlopen'd libalpha.so + libbeta.so hit 100% from disk!
p_dl2 = subprocess.run([vmia_arm64, "run", "--debug", "shadow-stats", "--root", root, "/dlopen_order.elf"],
                       capture_output=True, text=True, env=base_env)
m_dl2 = re.search(r"\[ir-jit-share\] enabled=(\d+) published=(\d+) hits=(\d+).*?loaded=(\d+)", p_dl2.stderr)
assert p_dl2.returncode == 0 and p_dl2.stdout == p_dl.stdout and m_dl2 is not None, f"warm dlopen failed: {p_dl2.stderr!r}"
assert int(m_dl2.group(4)) == dl_pub and int(m_dl2.group(2)) == dl_pub, f"warm dlopen .so cache miss: {p_dl2.stderr!r}"

rc_avc, out_avc, t_avc = run("VMIA arm64 AVX2+RAS (cold)", [vmia_arm64, "run", "--root", root, "/avx2_ras.elf"])
assert rc_avc == 0 and "AVX2_RAS_OK " in out_avc, f"avx2_ras cold rc={rc_avc} out={out_avc!r}"
rc_avw, out_avw, t_avw = run("VMIA arm64 AVX2+RAS (warm)", [vmia_arm64, "run", "--root", root, "/avx2_ras.elf"])
assert rc_avw == 0 and out_avw == out_avc, f"avx2_ras warm rc={rc_avw} out={out_avw!r}"

rc_fmc, out_fmc, t_fmc = run("VMIA arm64 FMA+AES+Media (cold)", [vmia_arm64, "run", "--root", root, "/fma_crypto_media.elf"])
assert rc_fmc == 0 and "FMA_CRYPTO_MEDIA_OK " in out_fmc, f"fma_crypto_media cold rc={rc_fmc} out={out_fmc!r}"
rc_fmw, out_fmw, t_fmw = run("VMIA arm64 FMA+AES+Media (warm)", [vmia_arm64, "run", "--root", root, "/fma_crypto_media.elf"])
assert rc_fmw == 0 and out_fmw == out_fmc, f"fma_crypto_media warm rc={rc_fmw} out={out_fmw!r}"

rc_pcc, out_pcc, t_pcc = run("VMIA arm64 PureCompute (cold)", [vmia_arm64, "run", "--root", root, "/pure_compute.elf"])
assert rc_pcc == 0 and "PURE_COMPUTE_OK " in out_pcc, f"pure_compute cold rc={rc_pcc} out={out_pcc!r}"
rc_pcw, out_pcw, t_pcw = run("VMIA arm64 PureCompute (warm)", [vmia_arm64, "run", "--root", root, "/pure_compute.elf"])
assert rc_pcw == 0 and "PURE_COMPUTE_OK " in out_pcw, f"pure_compute warm rc={rc_pcw} out={out_pcw!r}"
m_pcj = re.search(r"hash=([0-9a-f]+) scalar_ms=([0-9.]+) fma_ms=([0-9.]+) aes_ms=([0-9.]+) stream_ms=([0-9.]+) stack_ms=([0-9.]+)", out_pcw)
assert m_pcj is not None, f"bad pure_compute out={out_pcw!r}"

if vmia_rosetta:
    rc_r, out_r, t_r = run("VMIA Rosetta 2 (x86_64)", [vmia_rosetta, "run", "--root", root, "/bench.elf"])
    assert rc_r == 42, f"rosetta rc={rc_r}"
    assert out_j == out_r, f"parity mismatch: {out_j!r} != {out_r!r}"
    print(f"  Parity (bench): EXACT MATCH | Ratio (IR-JIT / Rosetta2): {t_j / t_r:.2f}x")
    rc_avr, out_avr, t_avr = run("VMIA Rosetta 2 AVX2+RAS", [vmia_rosetta, "run", "--root", root, "/avx2_ras.elf"])
    assert rc_avr == 0 and out_avr == out_avc, f"avx2_ras rosetta mismatch: {out_avc!r} != {out_avr!r}"
    print(f"  Parity (AVX2+RAS): EXACT MATCH | Cold {t_avc:.1f}ms / Warm {t_avw:.1f}ms vs Rosetta2 {t_avr:.1f}ms ({t_avw / t_avr:.2f}x)")
    rc_fmr, out_fmr, t_fmr = run("VMIA Rosetta 2 FMA+AES+Media", [vmia_rosetta, "run", "--root", root, "/fma_crypto_media.elf"])
    assert rc_fmr == 0 and out_fmr == out_fmc, f"fma_crypto_media rosetta mismatch: {out_fmc!r} != {out_fmr!r}"
    print(f"  Parity (FMA+AES+Media): EXACT MATCH | Cold {t_fmc:.1f}ms / Warm {t_fmw:.1f}ms vs Rosetta2 {t_fmr:.1f}ms ({t_fmw / t_fmr:.2f}x)")
    rc_pcr, out_pcr, t_pcr = run("VMIA Rosetta 2 PureCompute", [vmia_rosetta, "run", "--root", root, "/pure_compute.elf"])
    assert rc_pcr == 0 and "PURE_COMPUTE_OK " in out_pcr, f"pure_compute rosetta rc={rc_pcr} out={out_pcr!r}"
    m_pcr = re.search(r"hash=([0-9a-f]+) scalar_ms=([0-9.]+) fma_ms=([0-9.]+) aes_ms=([0-9.]+) stream_ms=([0-9.]+) stack_ms=([0-9.]+)", out_pcr)
    assert m_pcr is not None and m_pcr.group(1) == m_pcj.group(1), f"pure_compute hash mismatch: {out_pcw!r} != {out_pcr!r}"
    js, jf, ja, jm, jk = (float(m_pcj.group(i)) for i in range(2, 7))
    rs, rf, ra, rm, rk = (float(m_pcr.group(i)) for i in range(2, 7))
    j_tot, r_tot = js + jf + ja + jm + jk, rs + rf + ra + rm + rk
    print(f"  Pure-Compute & Memory Kernel Head-to-Head (in-guest CLOCK_MONOTONIC, 0ms spawn floor, hash={m_pcj.group(1)}):")
    print(f"    scalar_crc  ( 5M iters): IR-JIT {js:6.2f}ms ({5.0/(js/1000.0):6.1f} Miter/s) vs Rosetta2 {rs:6.2f}ms ({5.0/(rs/1000.0):6.1f} Miter/s) -> {js/max(rs,0.01):.2f}x")
    print(f"    fma256      (64 MFLOPs): IR-JIT {jf:6.2f}ms ({0.064/(jf/1000.0):6.2f} GFLOPS ) vs Rosetta2 {rf:6.2f}ms ({0.064/(rf/1000.0):6.2f} GFLOPS ) -> {jf/max(rf,0.01):.2f}x")
    print(f"    aes_clmul   (32 MB    ): IR-JIT {ja:6.2f}ms ({32.0/(ja/1000.0):6.1f} MB/s   ) vs Rosetta2 {ra:6.2f}ms ({32.0/(ra/1000.0):6.1f} MB/s   ) -> {ja/max(ra,0.01):.2f}x")
    print(f"    avx2_stream (128 MB   ): IR-JIT {jm:6.2f}ms ({0.128/(jm/1000.0):6.2f} GB/s   ) vs Rosetta2 {rm:6.2f}ms ({0.128/(rm/1000.0):6.2f} GB/s   ) -> {jm/max(rm,0.01):.2f}x")
    print(f"    stack_churn (680k frm ): IR-JIT {jk:6.2f}ms ({0.680/(jk/1000.0):6.2f} Mfrm/s ) vs Rosetta2 {rk:6.2f}ms ({0.680/(rk/1000.0):6.2f} Mfrm/s ) -> {jk/max(rk,0.01):.2f}x")
    print(f"    TOTAL PURE KERNEL TIME : IR-JIT {j_tot:6.2f}ms vs Rosetta2 {r_tot:6.2f}ms ({j_tot/max(r_tot,0.01):.2f}x)")
PY

printf 'MACOS_X86_64_IR_JIT_OK\n'
