// Code the guest writes and runs above the worker's arena (MM_ARENA_END, 0x5000_0000_0000), where a
// program may map memory at an address of its own, as Wine maps a Windows program's image at
// 0x7ff7xxxxxxxx. The hybrid engine (refactor/44-hybrid-native.md) runs read-write-execute pages
// natively, and its signal shells, its system call filter and its fault handler told native guest
// code from the worker's own by the address alone: a call from native code into a page there not
// yet run ended the worker with SIGSEGV. Three parts, each a read-write-execute page's code:
//
//   above    a page above the arena calls into its next page;
//   cross    a page in the arena (where mmap puts it) calls into code above the arena;
//   fault    a page in the arena calls into memory above the arena that is not executable: the
//            guest's SIGSEGV (SEGV_ACCERR, si_addr the target), which its handler leaves.
//
// Self-checking; the native kernel is its oracle: it exits 0 and prints "hybrid_high ok" when
// every call returned what the code computes and the fault was the kernel's.
#define _GNU_SOURCE
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

enum { PAGE = 4096, CALLS = 1000 };

// `pages` pages of `prot` at the first place above the arena that is free (the host may have memory
// of its own there), or MAP_FAILED.
static unsigned char *map_high(size_t pages, int prot) {
    static const uint64_t places[] = {UINT64_C(0x7ff700000000), UINT64_C(0x6f0000000000), UINT64_C(0x580000000000)};
    for (size_t i = 0; i < sizeof places / sizeof places[0]; ++i)
        for (uint64_t at = places[i]; at < places[i] + 64 * PAGE; at += 16 * PAGE) {
            void *got = mmap((void *)(uintptr_t)at, pages * PAGE, prot,
                             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
            if (got == (void *)(uintptr_t)at) return got;
            if (got != MAP_FAILED) munmap(got, pages * PAGE); // a kernel that took the address as a hint
        }
    return MAP_FAILED;
}

// movabs $target, %rax; call *%rax; add $1, %eax; ret
static void put_call(unsigned char *at, const void *target) {
    uint64_t address = (uintptr_t)target;
    at[0] = 0x48;
    at[1] = 0xb8;
    memcpy(at + 2, &address, 8);
    static const unsigned char rest[] = {0xff, 0xd0, 0x83, 0xc0, 0x01, 0xc3};
    memcpy(at + 10, rest, sizeof rest);
}

static int calls(const char *part, const unsigned char *code) {
    int (*function)(void) = (int (*)(void))(const void *)code;
    for (int i = 0; i < CALLS; ++i) {
        int value = function();
        if (value != 42) {
            printf("FAIL hybrid_high %s: call %d at %p returned %d\n", part, i, (const void *)code, value);
            return 1;
        }
    }
    return 0;
}

static sigjmp_buf back;
static volatile sig_atomic_t fault_code;
static void *volatile fault_address;

static void on_segv(int signal, siginfo_t *info, void *context) {
    (void)signal;
    (void)context;
    fault_code = info->si_code;
    fault_address = info->si_addr;
    siglongjmp(back, 1);
}

int main(void) {
    // above: the first page calls the second (at 0x10: mov $41, %eax; ret), int3 everywhere else
    // (the engine's scan skips it as padding).
    unsigned char *high = map_high(2, PROT_READ | PROT_WRITE | PROT_EXEC);
    unsigned char *data = map_high(1, PROT_READ);
    unsigned char *low = mmap(NULL, 2 * PAGE, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (high == MAP_FAILED || data == MAP_FAILED || low == MAP_FAILED) {
        printf("FAIL hybrid_high: no room above 0x500000000000\n");
        return 1;
    }
    memset(high, 0xcc, 2 * PAGE);
    static const unsigned char leaf[] = {0xb8, 0x29, 0x00, 0x00, 0x00, 0xc3}; // mov $41, %eax; ret
    memcpy(high + PAGE + 0x10, leaf, sizeof leaf);
    put_call(high, high + PAGE + 0x10);
    if (calls("above", high)) return 1;

    // cross: from the arena into the leaf above it; fault, from a page of its own (each page runs
    // natively until it has called out of itself often): into the page above it that is not
    // executable.
    memset(low, 0xcc, 2 * PAGE);
    put_call(low, high + PAGE + 0x10);
    put_call(low + PAGE, data + 0x20);
    if (calls("cross", low)) return 1;

    struct sigaction action = {.sa_sigaction = on_segv, .sa_flags = SA_SIGINFO};
    sigemptyset(&action.sa_mask);
    sigaction(SIGSEGV, &action, NULL);
    for (int i = 0; i < 100; ++i) {
        fault_code = 0;
        fault_address = NULL;
        if (!sigsetjmp(back, 1)) {
            ((int (*)(void))(void *)(low + PAGE))();
            printf("FAIL hybrid_high fault: the call into %p returned\n", (void *)(data + 0x20));
            return 1;
        }
        if (fault_code != SEGV_ACCERR || fault_address != data + 0x20) {
            printf("FAIL hybrid_high fault: si_code %d si_addr %p, not SEGV_ACCERR %p\n", (int)fault_code,
                   fault_address, (void *)(data + 0x20));
            return 1;
        }
    }
    printf("hybrid_high ok\n");
    return 0;
}
