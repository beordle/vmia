// RDFSBASE, WRFSBASE, RDGSBASE and WRGSBASE, which Linux lets user code use since 5.9 and says so with
// bit 1 of AT_HWCAP2 (Wine changes FS with them around each call into Unix code): what they read and
// write is what arch_prctl and memory accesses through FS and GS see, 32-bit forms take the low half,
// and a base that is not canonical is a general protection fault that changes nothing. Self-checking;
// the native kernel is its oracle. Prints "fsgsbase ok", or that the kernel does not allow them.
#define _GNU_SOURCE
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/auxv.h>
#include <sys/syscall.h>
#include <unistd.h>

enum { SET_GS = 0x1001, GET_FS = 0x1003, GET_GS = 0x1004 }; // arch_prctl

static int failures;
static void expect(const char *what, uint64_t got, uint64_t want) {
    if (got == want) return;
    printf("%s: %#llx, not %#llx\n", what, (unsigned long long)got, (unsigned long long)want);
    ++failures;
}

static uint64_t fs_base(void) { uint64_t v; __asm__ volatile("rdfsbase %0" : "=r"(v)); return v; }
static uint64_t gs_base(void) { uint64_t v; __asm__ volatile("rdgsbase %0" : "=r"(v)); return v; }
static uint32_t gs_base32(void) { uint32_t v; __asm__ volatile("rdgsbase %0" : "=r"(v)); return v; }
static void set_fs(uint64_t v) { __asm__ volatile("wrfsbase %0" : : "r"(v) : "memory"); }
static void set_gs(uint64_t v) { __asm__ volatile("wrgsbase %0" : : "r"(v) : "memory"); }
static void set_gs32(uint32_t v) { __asm__ volatile("wrgsbase %0" : : "r"(v) : "memory"); }
static uint64_t asked(int which) {
    uint64_t v = 0;
    syscall(SYS_arch_prctl, which, &v);
    return v;
}

static sigjmp_buf back;
static volatile sig_atomic_t came, code;
static void handler(int signal, siginfo_t *info, void *context) {
    (void)context;
    came = signal, code = info->si_code;
    siglongjmp(back, 1);
}

int main(void) {
    if (!(getauxval(AT_HWCAP2) & 2)) {
        puts("fsgsbase: not allowed by this kernel");
        return 0;
    }
    uint64_t self, cell = 42, other[2] = {0, 7};
    __asm__ volatile("mov %%fs:0, %0" : "=r"(self));
    expect("FS is the thread's", fs_base(), self);
    expect("arch_prctl's FS", asked(GET_FS), self);

    set_gs(UINT64_C(0x123456789000));
    expect("GS written", gs_base(), UINT64_C(0x123456789000));
    expect("arch_prctl's GS", asked(GET_GS), UINT64_C(0x123456789000));
    expect("its low half", gs_base32(), 0x56789000);
    set_gs32(0x89abcdef);
    expect("GS written by its low half", gs_base(), 0x89abcdef);
    syscall(SYS_arch_prctl, SET_GS, &cell);
    expect("GS set by arch_prctl", gs_base(), (uintptr_t)&cell);
    uint64_t loaded;
    set_gs((uintptr_t)other);
    __asm__ volatile("mov %%gs:8, %0" : "=r"(loaded));
    expect("a load through GS", loaded, 7);

    // FS away and back, as Wine's calls do it, with nothing of the C library between.
    uint64_t through, kept;
    __asm__ volatile("rdfsbase %1; wrfsbase %2; mov %%fs:8, %0; wrfsbase %1" : "=&r"(through), "=&r"(kept)
                     : "r"(other) : "memory");
    expect("a load through FS", through, 7);
    expect("FS is back", fs_base(), self);

    struct sigaction action = {.sa_sigaction = handler, .sa_flags = SA_SIGINFO};
    sigaction(SIGSEGV, &action, NULL);
    for (int which = 0; which < 2; ++which) {
        came = 0;
        if (!sigsetjmp(back, 1)) (which ? set_gs : set_fs)(UINT64_C(0x8000000000000000));
        expect(which ? "GS not canonical" : "FS not canonical", (uint64_t)came, SIGSEGV);
        expect("its si_code", (uint64_t)code, SI_KERNEL);
    }
    expect("FS as it was", fs_base(), self);
    expect("GS as it was", gs_base(), (uintptr_t)other);

    // Kept over a system call.
    getppid();
    expect("GS after a call", gs_base(), (uintptr_t)other);
    if (!failures) puts("fsgsbase ok");
    return failures != 0;
}
