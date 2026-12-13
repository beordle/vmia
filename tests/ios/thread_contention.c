// Linux AArch64 guest. Build with -mcpu=baseline -mno-outline-atomics so all
// four widths exercise the exclusive monitor even when the CPU supports LSE.
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <string.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

enum { THREADS = 4, STEPS = 20003 };
static pthread_barrier_t start;
static _Atomic uint8_t bytes;
static _Atomic uint16_t halves;
static _Atomic uint32_t words;
static _Atomic uint64_t doubles;
static long pid;
static struct result {
    const char *path;
    long tid;
    uint64_t tickets;
    int failed;
} results[THREADS];

static void *worker(void *arg) {
    struct result *out = arg;
    out->tid = syscall(SYS_gettid);
    pthread_barrier_wait(&start);
    // Concurrent first opens exercise the service while channels attach.
    int fd = open(out->path, O_RDONLY);
    char header[4];
    if (fd < 0 || read(fd, header, sizeof(header)) != 4 || memcmp(header, "\177ELF", 4)) out->failed = 1;
    if (fd >= 0 && close(fd)) out->failed = 1;
    pthread_barrier_wait(&start);
    for (int i = 0; i < STEPS; i++) {
        if (syscall(SYS_getpid) != pid || syscall(SYS_gettid) != out->tid) out->failed = 1;
        atomic_fetch_add_explicit(&bytes, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&halves, 1, memory_order_acquire);
        atomic_fetch_add_explicit(&words, 1, memory_order_release);
        out->tickets += atomic_fetch_add_explicit(&doubles, 1, memory_order_acq_rel);
    }
    return NULL;
}

// The second access of a specialized sequence can still fault. Check the
// guest instruction and the two distinct registers exposed to its handler.
extern void subtract(uint64_t *word);
extern char load_pc[], store_pc[], done_pc[];
__asm__(".text\n"
        ".p2align 4\n"
        "subtract:\n"
        "load_pc: ldxr x9, [x0]\n"
        "sub x10, x9, #3\n"
        "store_pc: stxr w11, x10, [x0]\n"
        "cbnz w11, load_pc\n"
        "done_pc: ret\n");

static volatile sig_atomic_t fault;
static void on_fault(int sig, siginfo_t *info, void *context) {
    (void)sig;
    mcontext_t *m = &((ucontext_t *)context)->uc_mcontext;
    if ((uintptr_t)info->si_addr != m->regs[0]) _exit(9);
    if (m->pc == (uintptr_t)load_pc) fault = 1;
    else if (m->pc == (uintptr_t)store_pc && m->regs[9] == 17 && m->regs[10] == 14) fault = 2;
    else _exit(10);
    m->pc = (uintptr_t)done_pc;
}

static int check_faults(void) {
    size_t size = (size_t)sysconf(_SC_PAGESIZE);
    struct sigaction action = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGSEGV, &action, NULL)) return 11;
    uint64_t *word = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (word == MAP_FAILED) return 12;
    *word = 20;
    subtract(word);
    if (*word != 17 || mprotect(word, size, PROT_READ)) return 13;
    subtract(word);
    if (fault != 2 || *word != 17 || mprotect(word, size, PROT_NONE)) return 14;
    subtract(word);
    if (fault != 1 || munmap(word, size)) return 15;
    return 0;
}

// Every taken branch in the steady loop crosses a translation unit. Even
// with both targets hot, a directed signal must interrupt the running thread.
static volatile sig_atomic_t caught;
static _Atomic int ready;
extern int spin_across_units(volatile sig_atomic_t *flag, _Atomic int *ready, long limit);
__asm__(".text\n"
        ".p2align 12\n"
        "spin_across_units: mov w3, #1; stlr w3, [x1]\n"
        "1: b 2f\n"
        ".p2align 12\n"
        "2: ldr w3, [x0]; cbnz w3, 3f; subs x2, x2, #1; b.ne 1b\n"
        "3: mov w0, w3; ret\n");

static void interrupt_loop(int sig) {
    caught = sig;
}

static void *kick(void *arg) {
    long tid = *(long *)arg;
    while (!atomic_load(&ready)) {}
    usleep(5000);
    return syscall(SYS_tgkill, pid, tid, SIGUSR1) ? arg : NULL;
}

static int check_interrupt(void) {
    struct sigaction action = {.sa_handler = interrupt_loop};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGUSR1, &action, NULL)) return 16;
    long tid = syscall(SYS_gettid);
    pthread_t sender;
    if (pthread_create(&sender, NULL, kick, &tid)) return 17;
    int seen = spin_across_units(&caught, &ready, 100000000);
    void *error;
    if (pthread_join(sender, &error) || error || seen != SIGUSR1) return 18;
    return 0;
}

int main(int argc, char **argv) {
    if (!argc) return 1;
    pthread_t threads[THREADS];
    pid = syscall(SYS_getpid);
    if (pid <= 0 || pthread_barrier_init(&start, NULL, THREADS)) return 1;
    for (int i = 0; i < THREADS; i++) {
        results[i].path = argv[0];
        if (pthread_create(&threads[i], NULL, worker, &results[i])) return 2;
    }
    uint64_t sum = 0, count = THREADS * STEPS;
    for (int i = 0; i < THREADS; i++) {
        if (pthread_join(threads[i], NULL)) return 3;
        if (results[i].failed || results[i].tid <= 0 || results[i].tid == pid) return 4;
        for (int j = 0; j < i; j++)
            if (results[j].tid == results[i].tid) return 5;
        sum += results[i].tickets;
    }
    pthread_barrier_destroy(&start);
    if (bytes != (uint8_t)count || halves != (uint16_t)count || words != count || doubles != count) return 6;
    if (sum != count * (count - 1) / 2) return 7;
    int error = check_faults();
    if (error) return error;
    error = check_interrupt();
    if (error) return error;
    puts("thread IDs, shared 8/16/32/64-bit atomics, fault PCs and cross-unit interrupt OK");
    return 0;
}
