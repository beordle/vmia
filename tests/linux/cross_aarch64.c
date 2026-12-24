// Cross-architecture AArch64 Linux ELF guest test for the x86-64 Linux worker (Path B2:
// runtime/worker/cross_aarch64_elf.c + runtime/worker/linux_x86_64.c).
// Exercises fork, vfork+execve, pthreads + TLS + LSE/LL-SC atomics, sigaltstack SIGSEGV recovery
// with NEON V0..V31 preservation, and out-of-order ET_DYN .so deterministic base-hinting + IrJitShare.

#ifdef DSO_SEED
#include <stdint.h>

static const uint64_t k_tab[4] = {
    0x9e3779b97f4a7c15ULL ^ DSO_SEED,
    0xbf58476d1ce4e5b9ULL ^ DSO_SEED,
    0x94d049bb133111ebULL ^ DSO_SEED,
    0x517cc1b727220a95ULL ^ DSO_SEED,
};

__attribute__((used, section(".rodata.pad")))
static const unsigned char k_pad[DSO_PAD] = {1};

__attribute__((noinline))
static uint64_t dso_step(uint64_t acc, unsigned i) {
    uint64_t k = k_tab[i & 3u] + k_pad[0];
    acc ^= k + (acc << 7) + (acc >> 3);
    return acc * 0x9e3779b97f4a7c15ULL + DSO_SEED;
}

__attribute__((visibility("default")))
uint64_t dso_entry(uint64_t x) {
    uint64_t acc = x ^ DSO_SEED;
    for (unsigned i = 0; i < 32; ++i) acc = dso_step(acc, i);
    return acc;
}

#else

#define _GNU_SOURCE
#include <arm_neon.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

static _Thread_local uint64_t g_tls_magic = 0x1122334455667788ULL;
static _Atomic uint64_t g_atomic_sum = 0;
static uint8_t *g_fault_page = NULL;
static volatile int g_segv_caught = 0;

static void *worker_fn(void *arg) {
    uint64_t id = (uint64_t)(uintptr_t)arg;
    g_tls_magic ^= (id * 0x9e3779b97f4a7c15ULL);
    for (unsigned i = 0; i < 2000; ++i) {
        atomic_fetch_add_explicit(&g_atomic_sum, id + 1, memory_order_acq_rel);
    }
    return (void *)(uintptr_t)(g_tls_magic & 0xffffULL);
}

static void segv_handler(int sig, siginfo_t *si, void *uap) {
    (void)uap;
    if (sig == SIGSEGV && si && si->si_addr == g_fault_page) {
        if (mprotect(g_fault_page, 4096, PROT_READ | PROT_WRITE) == 0) {
            g_segv_caught = 1;
            return;
        }
    }
    _exit(91);
}

typedef struct {
    uint8_t *base;
    uint64_t (*entry)(uint64_t);
} LoadedDso;

static int mini_dlopen(const char *path, LoadedDso *out) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    uint8_t hdr[1024];
    ssize_t n = pread(fd, hdr, sizeof(hdr), 0);
    if (n < (ssize_t)sizeof(Elf64_Ehdr)) { close(fd); return -2; }
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)hdr;
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 || eh->e_type != ET_DYN) { close(fd); return -3; }
    if (eh->e_phoff + (size_t)eh->e_phnum * sizeof(Elf64_Phdr) > (size_t)n) { close(fd); return -4; }
    const Elf64_Phdr *ph = (const Elf64_Phdr *)(hdr + eh->e_phoff);

    uint64_t max_v = 0;
    int first_prot = PROT_READ, seen = 0;
    for (unsigned i = 0; i < eh->e_phnum; ++i) {
        if (ph[i].p_type != PT_LOAD) continue;
        uint64_t hi = (ph[i].p_vaddr + ph[i].p_memsz + 0xfffULL) & ~UINT64_C(0xfff);
        if (!seen) {
            first_prot = ((ph[i].p_flags & PF_R) ? PROT_READ : 0) |
                         ((ph[i].p_flags & PF_W) ? PROT_WRITE : 0) |
                         ((ph[i].p_flags & PF_X) ? PROT_EXEC : 0);
            seen = 1;
        }
        if (hi > max_v) max_v = hi;
    }
    if (!seen || !max_v) { close(fd); return -5; }
    uint8_t *base = (uint8_t *)mmap(NULL, (size_t)max_v, first_prot, MAP_PRIVATE, fd, 0);
    if (base == MAP_FAILED) { close(fd); return -6; }
    for (unsigned i = 1; i < eh->e_phnum; ++i) {
        if (ph[i].p_type != PT_LOAD) continue;
        uint64_t seg_lo = ph[i].p_vaddr & ~UINT64_C(0xfff);
        uint64_t seg_off = ph[i].p_offset & ~UINT64_C(0xfff);
        uint64_t file_hi = (ph[i].p_vaddr + ph[i].p_filesz + 0xfffULL) & ~UINT64_C(0xfff);
        int prot = ((ph[i].p_flags & PF_R) ? PROT_READ : 0) |
                   ((ph[i].p_flags & PF_W) ? PROT_WRITE : 0) |
                   ((ph[i].p_flags & PF_X) ? PROT_EXEC : 0);
        if (file_hi > seg_lo &&
            mmap(base + seg_lo, (size_t)(file_hi - seg_lo), prot,
                 MAP_PRIVATE | MAP_FIXED, fd, (off_t)seg_off) == MAP_FAILED) {
            close(fd);
            return -7;
        }
    }
    close(fd);
    out->base = base;
    out->entry = (uint64_t (*)(uint64_t))(uintptr_t)(base + eh->e_entry);
    return 0;
}

static int run_dso_child(const char *dir, const char *mode) {
    char pa[512], pb[512];
    snprintf(pa, sizeof(pa), "%s/liba64_alpha.so", dir);
    snprintf(pb, sizeof(pb), "%s/liba64_beta.so", dir);
    LoadedDso a, b;
    if (strcmp(mode, "AB") == 0) {
        if (mini_dlopen(pa, &a) != 0) return 21;
        (void)mmap(NULL, 131072, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mini_dlopen(pb, &b) != 0) return 22;
    } else {
        (void)mmap(NULL, 262144, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mini_dlopen(pb, &b) != 0) return 23;
        if (mini_dlopen(pa, &a) != 0) return 24;
    }
    printf("%s alpha=0x%llx beta=0x%llx va=0x%llx vb=0x%llx\n",
           mode,
           (unsigned long long)(uintptr_t)a.base,
           (unsigned long long)(uintptr_t)b.base,
           (unsigned long long)a.entry(0x1234ULL),
           (unsigned long long)b.entry(0x5678ULL));
    return 0;
}

static int spawn_mode(const char *self, const char *dir, const char *mode, char *buf, size_t cap) {
    int pfd[2];
    if (pipe(pfd) != 0) return -1;
    pid_t pid = vfork();
    if (pid < 0) return -1;
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        close(pfd[1]);
        char *argv[] = {(char *)self, (char *)dir, (char *)mode, NULL};
        char *envp[] = {"PATH=/bin:/usr/bin", NULL};
        execve(self, argv, envp);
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

// CRC32 and CRC32C, byte by byte and eight bytes at once, against the check values of "123456789"
// (CRC-32 0xCBF43926, CRC-32C 0xE3069283; scudo's allocator checksums its headers with CRC32CX).
__attribute__((target("crc"))) static int crc_checks(void) {
    static const char text[] = "123456789";
    uint32_t c32 = 0xffffffffu, c32c = 0xffffffffu;
    for (int i = 0; i < 9; ++i) {
        uint32_t byte = (unsigned char)text[i];
        __asm__("crc32b %w0, %w0, %w1" : "+r"(c32) : "r"(byte));
        __asm__("crc32cb %w0, %w0, %w1" : "+r"(c32c) : "r"(byte));
    }
    if ((c32 ^ 0xffffffffu) != 0xCBF43926u || (c32c ^ 0xffffffffu) != 0xE3069283u) return 1;
    uint64_t word;
    memcpy(&word, text, 8);
    uint32_t x = 0xffffffffu, cx = 0xffffffffu, bx = 0xffffffffu, bcx = 0xffffffffu;
    __asm__("crc32x %w0, %w0, %1" : "+r"(x) : "r"(word));
    __asm__("crc32cx %w0, %w0, %1" : "+r"(cx) : "r"(word));
    uint32_t half = (uint32_t)word, h = 0xffffffffu, hc = 0xffffffffu;
    __asm__("crc32w %w0, %w0, %w1\n\tcrc32cw %w2, %w2, %w1" : "+r"(h), "+r"(half), "+r"(hc));
    for (int i = 0; i < 8; ++i) {
        uint32_t byte = (unsigned char)text[i];
        __asm__("crc32b %w0, %w0, %w1" : "+r"(bx) : "r"(byte));
        __asm__("crc32cb %w0, %w0, %w1" : "+r"(bcx) : "r"(byte));
        if (i == 3 && (h != bx || hc != bcx)) return 1;
    }
    return x != bx || cx != bcx;
}

// Code changed after it ran, and memory changed that holds no code (code_views): "mov w0, #imm;
// ret", run, then rewritten through another view or in place. A view of a memfd as a JIT keeps
// one (both shared, ART's code cache), a private executable view the shared one writes under, and
// a page made writable and back. Between the runs the heap's pages are unmapped and given back
// (munmap, madvise), as a Java heap does all the time: none of that holds code, and the code must
// still be what was last written.
static uint32_t mov_w0(unsigned imm) { return 0x52800000u | ((imm & 0xffffu) << 5); }
static int set_code(volatile uint32_t *at, unsigned imm, void *run_at) {
    at[0] = mov_w0(imm);
    at[1] = 0xd65f03c0u; // ret
    __builtin___clear_cache((char *)run_at, (char *)run_at + 8);
    return 0;
}
static void heap_churn(void) {
    for (int i = 0; i < 64; ++i) {
        char *p = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) return;
        memset(p, i, 65536);
        madvise(p, 32768, MADV_DONTNEED);
        mprotect(p + 32768, 4096, PROT_READ);
        munmap(p, 65536);
    }
}
typedef struct {
    volatile uint32_t *at;
    void *run_at;
    unsigned want, done;
} CodeWriter;
static void *code_writer(void *arg) {
    CodeWriter *c = arg;
    for (unsigned round = 1; round <= 4; ++round) {
        while (__atomic_load_n(&c->want, __ATOMIC_ACQUIRE) != round) sched_yield();
        set_code(c->at, 60 + round, c->run_at);
        __atomic_store_n(&c->done, round, __ATOMIC_RELEASE);
    }
    return NULL;
}
static int private_copies; // -private-copies: the host's private views of a file are copies of it
static int code_views(void) {
    int fd = memfd_create("code", 0);
    if (fd < 0 || ftruncate(fd, 4096) != 0) return 1;
    uint32_t *w = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    uint32_t *x = mmap(NULL, 4096, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
    if (w == MAP_FAILED || x == MAP_FAILED) return 2;
    int (*shared_fn)(void) = (int (*)(void))(void *)x;
    for (unsigned round = 1; round <= 4; ++round) {
        set_code(w, round, x);
        heap_churn();
        if (shared_fn() != (int)round) return 10 + (int)round;
    }
    // Hot: each version runs many times (kept, chained to by the caller's loop) before it is
    // rewritten; and another thread rewrites it and names it (IC IVAU), this one only waits and ISBs.
    for (unsigned round = 1; round <= 4; ++round) {
        set_code(w, 40 + round, x);
        for (int i = 0; i < 2000; ++i)
            if (shared_fn() != 40 + (int)round) return 40 + (int)round;
    }
    CodeWriter writer = {.at = w, .run_at = x};
    pthread_t other;
    if (pthread_create(&other, NULL, code_writer, &writer) != 0) return 8;
    for (unsigned round = 1; round <= 4; ++round) {
        for (int i = 0; i < 500; ++i)
            if (shared_fn() != 60 + (int)round - 1 && round > 1) return 50 + (int)round;
        __atomic_store_n(&writer.want, round, __ATOMIC_RELEASE);
        while (__atomic_load_n(&writer.done, __ATOMIC_ACQUIRE) != round) sched_yield();
        __asm__ volatile("isb" ::: "memory");
        if (shared_fn() != 60 + (int)round) return 55 + (int)round;
    }
    pthread_join(other, NULL);
    // A private executable view of a file a shared view writes: its pages are the file's until
    // the process writes them.
    uint32_t *p = mmap(NULL, 4096, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 0);
    if (p == MAP_FAILED) return 3;
    int (*private_fn)(void) = (int (*)(void))(void *)p;
    set_code(w, 7, p);
    if (!private_copies && private_fn() != 7) return 20;
    uint32_t *w2 = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (w2 == MAP_FAILED) return 4;
    set_code(w2, 8, p);
    heap_churn();
    if (!private_copies && private_fn() != 8) return 21;
    // Code in a page of its own, made writable, rewritten and executable again.
    uint32_t *own = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (own == MAP_FAILED) return 5;
    int (*own_fn)(void) = (int (*)(void))(void *)own;
    for (unsigned round = 1; round <= 3; ++round) {
        if (mprotect(own, 4096, PROT_READ | PROT_WRITE) != 0) return 6;
        set_code(own, 100 + round, own);
        if (mprotect(own, 4096, PROT_READ | PROT_EXEC) != 0) return 7;
        heap_churn();
        if (own_fn() != 100 + (int)round) return 30 + (int)round;
    }
    munmap(own, 4096);
    munmap(w2, 4096);
    munmap(p, 4096);
    munmap(x, 4096);
    munmap(w, 4096);
    close(fd);
    return 0;
}

// Code that moves (moved_code): one file's code mapped at several addresses, in this process and
// in a child, each mapping run after the one before is unmapped. Its blocks are translated once and
// kept by file and offset (refactor/30-persistent-translations.md, section 13), so every address it
// computes from the PC (ADR, ADRP, a literal, a call's return address, a system call's, a branch's,
// a loop's, a fault's) must be the running mapping's: an address of an earlier mapping is unmapped.
__asm__(".text\n"
        ".p2align 12\n"
        ".globl moved_blob\n"
        "moved_blob:\n"
        "  mov x7, x0\n"
        "  mov x8, #172\n" // getpid
        "  svc #0\n"
        "  mov x6, #0\n"
        "5: add x6, x6, #1\n"
        "  cmp x6, #3\n"
        "  b.ne 5b\n"
        "  cbnz x7, 7f\n"
        "  brk #0\n"
        "7: adr x1, moved_blob_data\n"
        "  adrp x2, moved_blob_data\n"
        "  ldr x3, moved_blob_lit\n"
        "  ldr x4, [x1]\n"
        "  mov x9, x30\n"
        "  bl 3f\n"
        ".globl moved_blob_ret\n"
        "moved_blob_ret:\n"
        "  mov x5, x30\n"
        "  mov x30, x9\n"
        "  stp x1, x2, [x7]\n"
        "  stp x3, x4, [x7, #16]\n"
        "  stp x5, x6, [x7, #32]\n"
        "  ret\n"
        "3: ret\n"
        ".globl moved_blob_fault\n"
        "moved_blob_fault:\n"
        "  ldr x0, [x0]\n"
        "  ret\n"
        ".p2align 3\n"
        ".globl moved_blob_data\n"
        "moved_blob_data: .quad 0x1122334455667788\n"
        ".globl moved_blob_lit\n"
        "moved_blob_lit: .quad 0x0badc0dedeadbeef\n"
        ".globl moved_blob_end\n"
        "moved_blob_end:\n");
extern const char moved_blob[], moved_blob_ret[], moved_blob_fault[], moved_blob_data[], moved_blob_lit[],
    moved_blob_end[];

static volatile uint64_t g_moved_fault_pc;
static void moved_segv(int sig, siginfo_t *si, void *ctx) {
    (void)sig, (void)si;
    ucontext_t *uc = (ucontext_t *)ctx;
    g_moved_fault_pc = uc->uc_mcontext.pc;
    uc->uc_mcontext.pc += 4; // past the load: x0 stays the address, returned
}

static int run_moved(const char *base) {
    uint64_t out[6] = {0};
    void (*fn)(uint64_t *) = (void (*)(uint64_t *))(void *)base;
    uint64_t data = (uint64_t)(uintptr_t)base + (uint64_t)(moved_blob_data - moved_blob);
    for (int round = 0; round < 3; ++round) {
        memset(out, 0, sizeof out);
        fn(out);
        if (out[0] != data) return 1;
        if (out[1] != (data & ~UINT64_C(0xfff))) return 2;
        if (out[2] != UINT64_C(0x0badc0dedeadbeef) || out[3] != UINT64_C(0x1122334455667788)) return 3;
        if (out[4] != (uint64_t)(uintptr_t)base + (uint64_t)(moved_blob_ret - moved_blob)) return 4;
        if (out[5] != 3) return 5;
    }
    struct sigaction sa, old;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = moved_segv;
    sa.sa_flags = SA_SIGINFO;
    if (sigaction(SIGSEGV, &sa, &old) != 0) return 6;
    uint64_t (*fault)(uint64_t) = (uint64_t (*)(uint64_t))(void *)(base + (moved_blob_fault - moved_blob));
    g_moved_fault_pc = 0;
    uint64_t r = fault(16);
    sigaction(SIGSEGV, &old, NULL);
    if (r != 16 || g_moved_fault_pc != (uint64_t)(uintptr_t)base + (uint64_t)(moved_blob_fault - moved_blob)) return 7;
    return 0;
}

static int moved_code(void) {
    size_t len = (size_t)(moved_blob_end - moved_blob);
    size_t size = (len + 4095u) & ~(size_t)4095u;
    int fd = memfd_create("moved", 0);
    if (fd < 0 || write(fd, moved_blob, len) != (ssize_t)len || ftruncate(fd, (off_t)size) != 0) return 1;
    // Each mapping is made before the one before it goes, so the addresses differ.
    char *prev = NULL;
    for (int i = 0; i < 3; ++i) {
        char *at = mmap(NULL, size, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 0);
        if (at == MAP_FAILED) return 2;
        if (prev) munmap(prev, size);
        int rc = run_moved(at);
        if (rc) return 10 * (i + 1) + rc;
        prev = at;
    }
    pid_t pid = fork();
    if (pid < 0) return 3;
    if (pid == 0) {
        // Somewhere this process never had it, then where the parent has it.
        char *pad = mmap(NULL, 3 * size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        char *at = mmap(NULL, size, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 0);
        if (pad == MAP_FAILED || at == MAP_FAILED) _exit(2);
        int rc = run_moved(at);
        if (rc == 0) rc = run_moved(prev) ? 1 : 0;
        _exit(rc);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) return 50 + (WIFEXITED(st) ? WEXITSTATUS(st) : 0);
    munmap(prev, size);
    close(fd);
    return 0;
}

// Code and memory the guest's kernel changed, not a store of the guest's (code_events,
// memory_events): the translator keeps what it made from memory no kernel event touched without
// reading it again, so each event must reach it (refactor/56-host-emit.md, section 7, IrJitSpace). Each code is
// "mov w0, #imm; ret" run until it is kept and linked to, then changed by one event.
static int code_file(unsigned imm) {
    int fd = memfd_create("code", 0);
    uint32_t code[2] = {mov_w0(imm), 0xd65f03c0u};
    if (fd < 0 || ftruncate(fd, 4096) != 0 || pwrite(fd, code, sizeof(code), 0) != (ssize_t)sizeof(code)) return -1;
    return fd;
}
__attribute__((noinline)) static int hot(void *code, int want) {
    int (*fn)(void) = (int (*)(void))code;
    for (int i = 0; i < 3000; ++i)
        if (fn() != want) return 1;
    return 0;
}
static int code_events(void) {
    int fd7 = code_file(7), fd8 = code_file(8), fd30 = code_file(30), fd40 = code_file(40);
    if (fd7 < 0 || fd8 < 0 || fd30 < 0 || fd40 < 0) return 90;
    // Unmapped, and another file's code mapped at the same address; then mapped over in one call.
    uint32_t *p = mmap(NULL, 4096, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd7, 0);
    if (p == MAP_FAILED || hot(p, 7)) return 91;
    munmap(p, 4096);
    if (mmap(p, 4096, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_FIXED, fd8, 0) != (void *)p) return 92;
    if (hot(p, 8)) return 1;
    if (mmap(p, 4096, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_FIXED, fd7, 0) != (void *)p) return 92;
    if (hot(p, 7)) return 2;
    // A shared view of the file mapped after its private code ran, and written: once, and again.
    uint32_t *w = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd7, 0);
    if (w == MAP_FAILED) return 93;
    set_code(w, 9, p);
    if (hot(p, 9)) return 3;
    set_code(w, 10, p);
    if (hot(p, 10)) return 4;
    // The same with the shared view put over memory that was there (MAP_FIXED).
    uint32_t *p8 = mmap(NULL, 4096, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd8, 0);
    uint32_t *w8 = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p8 == MAP_FAILED || w8 == MAP_FAILED || hot(p8, 8)) return 94;
    if (mmap(w8, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd8, 0) != (void *)w8) return 94;
    set_code(w8, 11, p8);
    if (hot(p8, 11)) return 5;
    // Executable memory made writable as well, written, written again, and read-only again.
    uint32_t *own = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (own == MAP_FAILED) return 95;
    set_code(own, 20, own);
    if (mprotect(own, 4096, PROT_READ | PROT_EXEC) != 0 || hot(own, 20)) return 95;
    if (mprotect(own, 4096, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) return 95;
    set_code(own, 21, own);
    if (hot(own, 21)) return 6;
    set_code(own, 22, own);
    if (hot(own, 22)) return 7;
    if (mprotect(own, 4096, PROT_READ | PROT_EXEC) != 0 || hot(own, 22)) return 8;
    // Read-only code written through /proc/self/mem, as a debugger pokes it.
    int mem = open("/proc/self/mem", O_RDWR);
    uint32_t poke = mov_w0(23);
    if (mem < 0 || pwrite(mem, &poke, sizeof(poke), (off_t)(uintptr_t)own) != (ssize_t)sizeof(poke)) return 96;
    close(mem);
    __builtin___clear_cache((char *)own, (char *)own + 8);
    if (hot(own, 23)) return 9;
    // A private page of a file given back (MADV_DONTNEED): the file's code is there again.
    uint32_t *priv = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd40, 0);
    if (priv == MAP_FAILED) return 97;
    set_code(priv, 41, priv);
    if (mprotect(priv, 4096, PROT_READ | PROT_EXEC) != 0 || hot(priv, 41)) return 97;
    if (madvise(priv, 4096, MADV_DONTNEED) != 0) return 97;
    __builtin___clear_cache((char *)priv, (char *)priv + 8);
    if (hot(priv, 40)) return 10;
    // A forked child has what its parent translated: its own changes are its own.
    pid_t pid = fork();
    if (pid < 0) return 98;
    if (pid == 0) {
        if (hot(p, 10) || hot(own, 23)) _exit(11);
        munmap(p, 4096);
        if (mmap(p, 4096, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_FIXED, fd30, 0) != (void *)p) _exit(98);
        if (hot(p, 30)) _exit(12);
        if (mprotect(own, 4096, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) _exit(98);
        set_code(own, 31, own);
        if (hot(own, 31)) _exit(13);
        _exit(0);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) return 98;
    if (WEXITSTATUS(status)) return WEXITSTATUS(status);
    if (hot(p, 10) || hot(own, 23)) return 14;
    munmap(priv, 4096);
    munmap(own, 4096);
    munmap(w8, 4096);
    munmap(p8, 4096);
    munmap(w, 4096);
    munmap(p, 4096);
    close(fd7), close(fd8), close(fd30), close(fd40);
    return 0;
}

static sigjmp_buf g_event_jmp;
static void event_segv(int sig) {
    (void)sig;
    siglongjmp(g_event_jmp, 1);
}
// 1 when the access faulted, 0 when it went through.
__attribute__((noinline)) static int faults(volatile unsigned char *at, int write) {
    if (sigsetjmp(g_event_jmp, 1)) return 1;
    if (write) {
        *at = 0x5a;
    } else {
        volatile unsigned char sink = *at;
        (void)sink;
    }
    return 0;
}
__attribute__((noinline)) static unsigned long touch(volatile unsigned char *at, size_t bytes, int write) {
    unsigned long sum = 0;
    for (int round = 0; round < 64; ++round)
        for (size_t i = 0; i < bytes; i += 512) {
            if (write) at[i] = (unsigned char)(i >> 9);
            sum += at[i];
        }
    return sum;
}
static int memory_events(void) {
    struct sigaction sa, old;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = event_segv;
    if (sigaction(SIGSEGV, &sa, &old) != 0) return 90;
    int result = 0;
    const size_t big = 4u << 20;
    unsigned char *a = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    unsigned char *b = mmap(NULL, big, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (a == MAP_FAILED || b == MAP_FAILED) return 91;
    // A page written, then read-only: the next store faults, a load does not.
    touch(a, 3 * 4096, 1);
    if (mprotect(a + 4096, 4096, PROT_READ) != 0) return 92;
    if (!faults(a + 4096 + 8, 1)) result = 1;
    else if (faults(a + 4096 + 8, 0) || faults(a + 8, 1) || faults(a + 2 * 4096 + 8, 1)) result = 2;
    // Without access: a load faults too.
    touch(a, 4096, 0);
    if (!result && (mprotect(a, 4096, PROT_NONE) != 0 || !faults(a + 16, 0))) result = 3;
    // Unmapped.
    touch(a + 2 * 4096, 4096, 1);
    if (!result && (munmap(a + 2 * 4096, 4096) != 0 || !faults(a + 2 * 4096 + 24, 0) || !faults(a + 2 * 4096 + 24, 1)))
        result = 4;
    // Unmapped and mapped again at the same address: the new memory's zeroes, not the old bytes.
    touch(a + 4096, 4096, 0);
    if (!result) {
        munmap(a + 4096, 4096);
        unsigned char *again = mmap(a + 4096, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        if (again != a + 4096 || touch(again, 4096, 0) != 0) result = 5;
    }
    // A large mapping, known whole after its first accesses: one page of it read-only, one given
    // back (zeroes again), one unmapped.
    touch(b, big, 1);
    if (!result && (mprotect(b + 64 * 4096, 4096, PROT_READ) != 0 || !faults(b + 64 * 4096 + 32, 1))) result = 6;
    if (!result && (madvise(b + 128 * 4096, 4096, MADV_DONTNEED) != 0 || touch(b + 128 * 4096, 4096, 0) != 0)) result = 7;
    if (!result && (munmap(b + 256 * 4096, 4096) != 0 || !faults(b + 256 * 4096 + 40, 1))) result = 8;
    if (!result && (faults(b + 63 * 4096, 1) || faults(b + 257 * 4096, 1))) result = 9;
    munmap(a, 3 * 4096);
    munmap(b, big);
    sigaction(SIGSEGV, &old, NULL);
    return result;
}

// A comparison's flags read after a vector register was written in between (flags_kept): the
// conditions of the CSEL, the CSET and the branch are the comparison's, whatever the write of the
// register does on the host. The registers written are zeroed, in each way the compilers do it, or
// take a general register's value.
__asm__(".text\n"
        ".globl flags_kept_movi\n"
        "flags_kept_movi:\n"
        "  cmp w0, #0x45\n"
        "  movi v0.2d, #0\n"
        "  csel w0, w0, w1, lo\n"
        "  ret\n"
        ".globl flags_kept_fmov64\n"
        "flags_kept_fmov64:\n"
        "  cmp x0, #0x45\n"
        "  fmov d1, xzr\n"
        "  csel x0, x0, x1, hi\n"
        "  ret\n"
        ".globl flags_kept_fmov32\n"
        "flags_kept_fmov32:\n"
        "  cmp w0, #0x45\n"
        "  fmov s2, wzr\n"
        "  cset w0, ge\n"
        "  ret\n"
        ".globl flags_kept_branch\n"
        "flags_kept_branch:\n"
        "  cmp w0, w1\n"
        "  movi d3, #0\n"
        "  b.lo 1f\n"
        "  mov w0, #7\n"
        "  ret\n"
        "1: mov w0, #9\n"
        "  ret\n"
        ".globl flags_kept_value\n"
        "flags_kept_value:\n"
        "  cmp x0, x1\n"
        "  fmov d4, x2\n"
        "  csel x0, x0, x1, ne\n"
        "  fmov x3, d4\n"
        "  add x0, x0, x3\n"
        "  ret\n");
uint32_t flags_kept_movi(uint32_t a, uint32_t b);
uint64_t flags_kept_fmov64(uint64_t a, uint64_t b);
uint32_t flags_kept_fmov32(int32_t a);
uint32_t flags_kept_branch(uint32_t a, uint32_t b);
uint64_t flags_kept_value(uint64_t a, uint64_t b, uint64_t c);

static int flags_kept(void) {
    static const uint64_t vals[] = {0, 1, 0x44, 0x45, 0x46, 0x7fffffffu, 0x80000000u, 0xffffffffu};
    for (unsigned i = 0; i < sizeof(vals) / sizeof(vals[0]); ++i) {
        volatile uint64_t v = vals[i];
        uint32_t w = (uint32_t)v;
        if (flags_kept_movi(w, 0x1000) != (w < 0x45 ? w : 0x1000)) return 1 + (int)i * 10;
        if (flags_kept_fmov64(v, 0x1000) != (v > 0x45 ? v : 0x1000)) return 2 + (int)i * 10;
        if (flags_kept_fmov32((int32_t)w) != ((int32_t)w >= 0x45)) return 3 + (int)i * 10;
        if (flags_kept_branch(w, 0x45) != (w < 0x45 ? 9u : 7u)) return 4 + (int)i * 10;
        if (flags_kept_value(v, 0x45, 0) != v || flags_kept_value(v, v, 5) != v + 5) return 5 + (int)i * 10;
    }
    return 0;
}

int main(int argc, char **argv) {
    // A private mapping that no copy-on-write view fits is a copy of the file on Windows, which later
    // writes to the file do not change (host/win32/memory.c, map_private_copy).
    if (argc > 1 && !strcmp(argv[1], "-private-copies")) private_copies = 1, --argc, ++argv;
    if (argc == 3) return run_dso_child(argv[1], argv[2]);
    if (argc == 2 && strcmp(argv[1], "code-events") == 0) {
        int events = code_events();
        printf("code_events: %d\n", events);
        return events != 0;
    }
    if (argc == 2 && strcmp(argv[1], "memory-events") == 0) {
        int events = memory_events();
        printf("memory_events: %d\n", events);
        return events != 0;
    }
    if (argc < 2) return 2;
    const char *dir = argv[1];
    char self_path[512];
    snprintf(self_path, sizeof(self_path), "%s/cross_aarch64", dir);

    struct utsname uts;
    if (uname(&uts) != 0 || strcmp(uts.machine, "aarch64") != 0) return 3;
    if (crc_checks()) return 22;
    int kept = flags_kept();
    if (kept) {
        printf("flags_kept: %d\n", kept);
        return 25;
    }
    int views = code_views();
    if (views) {
        printf("code_views: %d\n", views);
        return 23;
    }
    int moved = moved_code();
    if (moved) {
        printf("moved_code: %d\n", moved);
        return 24;
    }

    // 1. Pthreads + TLS + atomics:
    pthread_t th[4];
    for (uintptr_t i = 0; i < 4; ++i) {
        if (pthread_create(&th[i], NULL, worker_fn, (void *)i) != 0) return 4;
    }
    for (int i = 0; i < 4; ++i) pthread_join(th[i], NULL);
    if (atomic_load(&g_atomic_sum) != 2000ULL * (1 + 2 + 3 + 4)) return 5;
    if (g_tls_magic != 0x1122334455667788ULL) return 6;

    // The shifts by an immediate of one D register, which clear its upper half:
    uint64x2_t shifted[3];
    const uint64x2_t wide = {0x8123456789abcdefULL, ~0ULL};
    __asm__("shl %d0, %d3, #52\n ushr %d1, %d3, #4\n sshr %d2, %d3, #60"
            : "=&w"(shifted[0]), "=&w"(shifted[1]), "=&w"(shifted[2]) : "w"(wide));
    if (shifted[0][0] != 0xdefULL << 52 || shifted[1][0] != 0x08123456789abcdeULL ||
        shifted[2][0] != 0xfffffffffffffff8ULL || shifted[0][1] | shifted[1][1] | shifted[2][1]) return 40;
    // The conversions of a scalar that stays in an FP register:
    double truncated = -3.75, converted;
    __asm__("fcvtzs %d0, %d0\n scvtf %d1, %d0" : "+w"(truncated), "=w"(converted));
    int64_t whole;
    memcpy(&whole, &truncated, sizeof(whole));
    if (whole != -3 || converted != -3.0) return 41;

    // 2. sigaltstack + SIGSEGV mprotect recovery preserving NEON registers:
    static uint8_t alt_buf[65536];
    stack_t ss = {.ss_sp = alt_buf, .ss_size = sizeof(alt_buf), .ss_flags = 0};
    if (sigaltstack(&ss, NULL) != 0) return 7;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = segv_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    if (sigaction(SIGSEGV, &sa, NULL) != 0) return 8;

    g_fault_page = (uint8_t *)mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (g_fault_page == MAP_FAILED) return 9;
    uint32x4_t v_before = {0x11112222u, 0x33334444u, 0x55556666u, 0x77778888u};
    register uint32x4_t v_live __asm__("v16") = v_before;
    __asm__ volatile("" : "+w"(v_live));
    g_fault_page[0] = 0x5a;
    __asm__ volatile("" : "+w"(v_live));
    uint32_t lanes[4];
    vst1q_u32(lanes, v_live);
    munmap(g_fault_page, 4096);
    if (!g_segv_caught || lanes[0] != 0x11112222u || lanes[3] != 0x77778888u) return 10;

    // 3. fork() CoW isolation:
    volatile int cow = 42;
    pid_t fpid = fork();
    if (fpid < 0) return 11;
    if (fpid == 0) {
        cow = 99;
        _exit(0);
    }
    int fst = 0;
    if (waitpid(fpid, &fst, 0) != fpid || !WIFEXITED(fst) || WEXITSTATUS(fst) != 0 || cow != 42)
        return 12;

    // 4. vfork + execve out-of-order .so deterministic base-hinting + IrJitShare:
    char out_ab[256], out_ba[256];
    if (spawn_mode(self_path, dir, "AB", out_ab, sizeof(out_ab)) != 0) return 13;
    if (spawn_mode(self_path, dir, "BA", out_ba, sizeof(out_ba)) != 0) return 14;
    unsigned long long a1 = 0, b1 = 0, va1 = 0, vb1 = 0;
    unsigned long long a2 = 0, b2 = 0, va2 = 0, vb2 = 0;
    if (sscanf(out_ab, "AB alpha=0x%llx beta=0x%llx va=0x%llx vb=0x%llx", &a1, &b1, &va1, &vb1) != 4)
        return 15;
    if (sscanf(out_ba, "BA alpha=0x%llx beta=0x%llx va=0x%llx vb=0x%llx", &a2, &b2, &va2, &vb2) != 4)
        return 16;
    if (va1 != va2 || vb1 != vb2) return 17;
    if ((uintptr_t)&uts >= 0x100000000000ULL) {
        if (a1 != a2 || b1 != b2) return 18;
        if (a1 < 0x180000000000ULL || a1 >= 0x380000000000ULL || (a1 & 0x1fffffULL) != 0) return 19;
        if (b1 < 0x180000000000ULL || b1 >= 0x380000000000ULL || (b1 & 0x1fffffULL) != 0) return 20;
    }

    puts("AARCH64_ON_X86_64_LINUX_OK");
    return 0;
}
#endif
