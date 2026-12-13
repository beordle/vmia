// Real libc calls, plus deterministic AArch64 PC-relative data and PLT tests.
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef __APPLE__
#include <signal.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>
#ifdef VMIA_SCAN_DYNAMIC
#include <dlfcn.h>
#endif
#endif

static size_t (*volatile length_fn)(const char *) = strlen;
static void *(*volatile find_fn)(const void *, int, size_t) = memchr;
static int (*volatile compare_fn)(const char *, const char *) = strcmp;

static uint64_t now(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts)) exit(1);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

#ifndef __APPLE__
typedef uint64_t (*Entry)(uint64_t);
static uint64_t plus_one(uint64_t n) { return n + 1; }
static uint64_t plus_two(uint64_t n) { return n + 2; }
static volatile sig_atomic_t faults;
static uintptr_t code_base, data_base;
static void fault(int sig, siginfo_t *info, void *context) {
    (void)sig;
    mcontext_t *m = &((ucontext_t *)context)->uc_mcontext;
    if (m->pc == code_base && (uintptr_t)info->si_addr == data_base) {
        faults |= 1;
        m->pc = code_base + 16;
    } else if (m->pc == code_base + 68 && (uintptr_t)info->si_addr == data_base + 8 &&
               m->regs[16] == data_base) {
        faults |= 2;
        m->pc = code_base + 16;
    } else if (m->pc == code_base + 100 && (uintptr_t)info->si_addr == data_base &&
               m->regs[0] == code_base + 1 && m->regs[1] == data_base && m->regs[2] == 1) {
        faults |= 4;
        m->pc = code_base + 16;
    } else _exit(10);
}

static int check_reads(void) {
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    int rw = PROT_READ | PROT_WRITE, flags = MAP_PRIVATE | MAP_ANONYMOUS;
    struct sigaction action = {.sa_sigaction = fault, .sa_flags = SA_SIGINFO};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGSEGV, &action, NULL)) return 11;
    uint32_t *text = mmap(NULL, page * 2, rw, flags, -1, 0);
    if (text == MAP_FAILED) return 12;
    code_base = (uintptr_t)text;
    data_base = code_base + page;
    volatile uint64_t *data = (uint64_t *)data_base;
    Entry read_value = (Entry)text, call = (Entry)(text + 16);
    text[0] = 0x58000001u | (uint32_t)(page / 4) << 5; // ldr x1, literal
    text[1] = 0xf1000400; // subs x0, x0, #1
    text[2] = 0x54ffffc1; // b.ne start
    text[3] = 0xaa0103e0; // mov x0, x1
    text[4] = 0xd65f03c0; // ret
    uint32_t pages = (uint32_t)(page >> 12);
    text[16] = 0x90000010u | ((pages & 3) << 29) | ((pages >> 2) << 5); // adrp x16, data
    text[17] = 0xf9400611; // ldr x17, [x16,#8]
    text[18] = 0x91002210; // add x16, x16, #8
    text[19] = 0xd61f0220; // br x17
    Entry word = (Entry)(text + 20), signed_word = (Entry)(text + 22);
    text[20] = 0x18000000u | ((uint32_t)(page / 4) - 20) << 5; // ldr w0, literal
    text[21] = 0xd65f03c0;
    text[22] = 0x98000000u | ((uint32_t)(page / 4) - 22) << 5; // ldrsw x0, literal
    text[23] = 0xd65f03c0;
    typedef void (*Pair)(uintptr_t, uintptr_t);
    Pair pair = (Pair)(text + 24);
    text[24] = 0x38401402; // ldrb w2, [x0], #1
    text[25] = 0x38401423; // ldrb w3, [x1], #1
    text[26] = 0xd65f03c0;
    __builtin___clear_cache((char *)text, (char *)(text + 27));
    data[0] = UINT64_C(0xabcdef1287654321);
    data[1] = (uintptr_t)plus_one;
    if (mprotect(text, page, PROT_READ | PROT_EXEC) || mprotect((void *)data, page, PROT_READ)) return 13;
    if (read_value(1) != data[0] || call(8) != 9) return 14;
    uint64_t t0 = now();
    if (read_value(500000) != data[0]) return 15;
    uint64_t t1 = now(), sum = 0;
    for (uint64_t i = 0; i < 100000; ++i) sum += call(i);
    if (sum != UINT64_C(5000050000)) return 16;
    printf("reads cpu_us literal=%llu plt=%llu\n", (unsigned long long)((t1 - t0) / 1000),
           (unsigned long long)((now() - t1) / 1000));
    for (int i = 0; i < 2; ++i)
        if (word(0) != 0x87654321u || signed_word(0) != UINT64_C(0xffffffff87654321)) return 24;
    if (mprotect((void *)data, page, PROT_NONE)) return 17;
    read_value(1);
    call(1);
    pair(code_base, data_base);
    if (faults != 7 || mprotect((void *)data, page, rw)) return 18;
    for (int i = 0; i < 16; ++i) {
        data[0] = i;
        data[1] = (uintptr_t)((i & 1) ? plus_one : plus_two);
        if (word(0) != (unsigned)i || signed_word(0) != (unsigned)i) return 25;
        if (read_value(2) != (unsigned)i || call(40) != ((i & 1) ? 41u : 42u)) return 19;
    }
    if (mmap((void *)data, page, rw, flags | MAP_FIXED, -1, 0) != (void *)data) return 20;
    data[1] = (uintptr_t)plus_two;
    if (mprotect((void *)data, page, PROT_READ) || read_value(2) != 0 || call(40) != 42) return 21;
    if (mprotect((void *)data, page, PROT_NONE) || mprotect(text, page, rw)) return 22;
    char *end = (char *)data;
    for (int len = 0; len <= 63; ++len) {
        char *s = end - len - 1;
        memset(s, 'A', len);
        s[len] = 0;
        char local[64];
        memcpy(local, s, len + 1);
        if (length_fn(s) != (unsigned)len || find_fn(s, 'Z', len + 1) ||
            find_fn(s, 0, len + 1) != end - 1 || compare_fn(s, local) || compare_fn(local, s)) return 23;
    }
    return munmap(text, 2 * page);
}
#endif

int main(void) {
#ifdef VMIA_SCAN_DYNAMIC
    length_fn = dlsym(RTLD_DEFAULT, "strlen");
    find_fn = dlsym(RTLD_DEFAULT, "memchr");
    compare_fn = dlsym(RTLD_DEFAULT, "strcmp");
    if (!length_fn || !find_fn || !compare_fn) return 2;
#endif
#ifndef __APPLE__
    int rc = check_reads();
    if (rc) return rc;
#endif
    enum { n = 4096, reps = 256 };
    static char a[n + 1], b[n + 1];
    memset(a, 65, n);
    memset(b, 65, n);
    for (unsigned i = 0; i < n; i += 37) {
        b[i] = (char)255;
        if (compare_fn(a, b) >= 0 || compare_fn(b, a) <= 0 || find_fn(b, 255, n) != b + i) return 3;
        b[i] = 65;
    }
    uint64_t t0 = now();
    for (int i = 0; i < reps; ++i) if (length_fn(a) != n) return 4;
    uint64_t t1 = now();
    for (int i = 0; i < reps; ++i) if (find_fn(a, 'z', n)) return 5;
    uint64_t t2 = now();
    for (int i = 0; i < reps; ++i) if (compare_fn(a, b)) return 6;
    printf("scan cpu_us strlen=%llu memchr=%llu strcmp=%llu\n", (unsigned long long)((t1 - t0) / 1000),
           (unsigned long long)((t2 - t1) / 1000), (unsigned long long)((now() - t2) / 1000));
    return 0;
}
