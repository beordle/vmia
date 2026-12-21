// MOV r/m, CS and MOV r/m, SS in 64-bit code (8C /1, 8C /2): what each operand size writes, to a
// register and to memory, through every kind of address (RIP-relative, SIB, an FS override), and
// the fault of a store to an unmapped address. Wine's system call dispatcher stores CS and SS into
// a context frame on every call, so these run often.
//
// segment_read            checks, prints "segment_read ok"
// segment_read bench N    N iterations of two stores (CS and SS to memory), the time of one
#define _GNU_SOURCE
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ucontext.h>

static int failures;

static void check(const char *what, uint64_t got, uint64_t want) {
    if (got == want) return;
    printf("%s: %#llx, not %#llx\n", what, (unsigned long long)got, (unsigned long long)want);
    ++failures;
}

static uint16_t rip_target[4];
static __thread uint64_t tls_word;

static sigjmp_buf back;
static volatile uint64_t fault_rip, fault_addr;

static void on_segv(int signal, siginfo_t *info, void *context) {
    (void)signal;
    fault_addr = (uint64_t)(uintptr_t)info->si_addr;
    fault_rip = (uint64_t)((ucontext_t *)context)->uc_mcontext.gregs[REG_RIP];
    siglongjmp(back, 1);
}

extern const char store_cs_fault[];

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "bench")) {
        long count = atol(argv[2]);
        uint16_t frame[8];
        double start = now();
        for (long i = 0; i < count; ++i)
            __asm__ volatile("mov %%cs, 2(%0)\n\tmov %%ss, 6(%0)" : : "r"(frame) : "memory");
        double took = now() - start;
        printf("segment_read bench: %ld iterations, %.2f ns each (cs %#x ss %#x)\n", count, took * 1e9 / (double)count,
               frame[1], frame[3]);
        return 0;
    }
    uint16_t cs = 0, ss = 0;
    __asm__ volatile("mov %%cs, %0" : "=m"(cs));
    __asm__ volatile("mov %%ss, %0" : "=m"(ss));
    check("CS", cs, 0x33);
    check("SS", ss, 0x2b);

    // Registers: 16 bits keep the rest, 32 bits clear bits 16..63, 64 bits too.
    uint64_t r = 0x1122334455667788ull;
    __asm__ volatile(".byte 0x66, 0x8c, 0xc8" : "+a"(r)); // mov %cs, %ax
    check("mov %cs, %ax", r, 0x1122334455660033ull);
    r = ~0ull;
    __asm__ volatile(".byte 0x8c, 0xd0" : "+a"(r)); // mov %ss, %eax
    check("mov %ss, %eax", r, 0x2b);
    r = ~0ull;
    __asm__ volatile(".byte 0x48, 0x8c, 0xc8" : "+a"(r)); // mov %cs, %rax
    check("mov %cs, %rax", r, 0x33);
    register uint64_t r9 __asm__("r9") = 0x1122334455667788ull;
    __asm__ volatile(".byte 0x66, 0x41, 0x8c, 0xd1" : "+r"(r9)); // mov %ss, %r9w
    check("mov %ss, %r9w", r9, 0x112233445566002bull);
    register uint64_t r10 __asm__("r10") = ~0ull;
    __asm__ volatile(".byte 0x41, 0x8c, 0xca" : "+r"(r10)); // mov %cs, %r10d
    check("mov %cs, %r10d", r10, 0x33);
    register uint64_t r15 __asm__("r15") = ~0ull;
    __asm__ volatile(".byte 0x49, 0x8c, 0xd7" : "+r"(r15)); // mov %ss, %r15
    check("mov %ss, %r15", r15, 0x2b);

    // Memory: always 16 bits, whatever the operand size.
    unsigned char buffer[32];
    memset(buffer, 0xff, sizeof(buffer));
    unsigned char *p = buffer;
    __asm__ volatile(".byte 0x8c, 0x0f" : : "D"(p) : "memory");             // mov %cs, (%rdi)
    __asm__ volatile(".byte 0x48, 0x8c, 0x57, 0x04" : : "D"(p) : "memory"); // rex.w mov %ss, 4(%rdi)
    __asm__ volatile(".byte 0x66, 0x8c, 0x4f, 0x08" : : "D"(p) : "memory"); // mov %cs, 8(%rdi)
    long index = 3;
    __asm__ volatile(".byte 0x8c, 0x54, 0x4f, 0x10" : : "D"(p), "c"(index) : "memory"); // mov %ss, 0x10(%rdi,%rcx,2)
    static const unsigned char want[32] = {
        0x33, 0x00, 0xff, 0xff, 0x2b, 0x00, 0xff, 0xff, 0x33, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x2b, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    };
    for (size_t i = 0; i < sizeof(buffer); ++i) check("memory byte", buffer[i], want[i]);

    // RIP-relative (the displacement counts from the end of the guest's instruction).
    memset(rip_target, 0xff, sizeof(rip_target));
    __asm__ volatile("mov %%ss, rip_target+2(%%rip)\n\tmov %%cs, rip_target+4(%%rip)" : : : "memory");
    check("rip-relative [0]", rip_target[0], 0xffff);
    check("rip-relative [1]", rip_target[1], 0x2b);
    check("rip-relative [2]", rip_target[2], 0x33);
    check("rip-relative [3]", rip_target[3], 0xffff);

    // Through FS: the thread's own variable.
    uint64_t self;
    __asm__ volatile("mov %%fs:0, %0" : "=r"(self));
    tls_word = ~0ull;
    long offset = (long)((uintptr_t)&tls_word - (uintptr_t)self);
    __asm__ volatile(".byte 0x64, 0x8c, 0x11" : : "c"(offset) : "memory"); // mov %ss, %fs:(%rcx)
    check("fs:", tls_word, 0xffffffffffff002bull);

    // A store to an unmapped address faults at the instruction, as SIGSEGV with that address.
    struct sigaction action = {.sa_sigaction = on_segv, .sa_flags = SA_SIGINFO};
    sigaction(SIGSEGV, &action, NULL);
    if (!sigsetjmp(back, 1)) {
        __asm__ volatile("store_cs_fault: mov %%cs, 0x10(%0)" : : "r"((uintptr_t)8) : "memory");
        printf("no fault\n");
        ++failures;
    } else {
        check("fault rip", fault_rip, (uint64_t)(uintptr_t)store_cs_fault);
        check("fault address", fault_addr, 0x18);
    }

    if (failures) return 1;
    printf("segment_read ok\n");
    return 0;
}
