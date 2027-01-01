// The reading form as a program of its own (runtime/refactor/63-recompiler.md, section 0.79): what
// `rc_guest emit` writes, DIR/reading_run.c and the guest's data DIR/alone_data.c, compiled and
// linked with this file, is the guest without its machine code, without a translator and without
// VMIA. This file is what the machine was: the state nobody's variable holds (vector and x87
// state the helpers work on, the thread pointer), the first stack, and the system calls, which
// are the host's. What the text names that nobody would have ends the program and says so.
//
// Not there: signal handlers (rt_sigaction with one fails as not supported) and threads.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define RC_ALONE
#include "recompiler/reading.h"

#include "arch/x86_64/cpu_state.h"

#include <alloca.h>
#include <elf.h>
#include <errno.h>
#include <inttypes.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

// The reading form's table (reading_run.c) and the program's data (alone_data.c).
extern const RcReadingProgram rc_reading_program;
extern const uint64_t rc_alone_entry, rc_alone_headers, rc_alone_nheaders;

enum { STATE = 4096, HEAP = 1 << 30, ARCH_SET_FS = 0x1002 };
static _Alignas(64) unsigned char state[STATE];
static RcEnv machine;
unsigned char *const st = state;
RcEnv *const env = &machine;
static uint64_t first_sp; // the stack pointer the program starts with
static uint64_t back_at;  // where the function called last returns to, as rc_again says it

static _Noreturn void stop(const char *what, uint64_t at) {
    fprintf(stderr, "rc_alone: the program came to %s (%#" PRIx64 ")\n", what, at);
    abort();
}

// What the text reads of the machine. Only the program's entry has a stack pointer as entered.
uint64_t rc_frame(int64_t plus) { return first_sp + (uint64_t)plus; }
uint64_t rc_entry_u64(uint32_t offset) { return rc_run_u64(state, offset); }
IrV128 rc_entry_v128(uint32_t offset) { return rc_run_v128(state, offset); }
uint64_t rc_alone_stack(void) {
    static int had;
    return had++ ? 0 : first_sp;
}
// A register a call left something in that nobody says: read, and then not used.
uint64_t rc_left_u64(const char *name) {
    (void)name;
    return 0;
}
IrV128 rc_left_v128(const char *name) {
    (void)name;
    return (IrV128){0, 0};
}
uint64_t rc_stack(unsigned n) { stop("a word of the stack at a call that nobody says", n); }
uint64_t rc_jump(uint64_t pc) { stop("a jump by address", pc); }
IrV128 rc_jump_vector(uint64_t pc) { stop("a jump by address", pc); }
_Noreturn void rc_never(void) { stop("the return of a function that never returns", 0); }
_Noreturn void rc_trap(unsigned trap, uint64_t pc) {
    (void)trap;
    stop("a trap", pc);
}

// A function's results after its first, by register.
static struct Given {
    const char *name;
    uint64_t value;
    IrV128 vector;
} given[32];
static struct Given *given_at(const char *name) {
    for (size_t k = 0; k < sizeof given / sizeof *given; ++k) {
        if (!given[k].name) given[k].name = name;
        if (!strcmp(given[k].name, name)) return &given[k];
    }
    stop("more registers given than there are", 0);
}
void rc_give_u64(const char *name, uint64_t value) { given_at(name)->value = value; }
void rc_give_v128(const char *name, IrV128 value) { given_at(name)->vector = value; }
uint64_t rc_given_u64(const char *name) { return given_at(name)->value; }
IrV128 rc_given_v128(const char *name) { return given_at(name)->vector; }

// A call by address: the function at that address, its arguments by position.
static IrV128 handed[8];
static unsigned nhanded;
void rc_hand_vectors(unsigned n, const IrV128 *vectors) {
    nhanded = n < 8 ? n : 8;
    memcpy(handed, vectors, nhanded * sizeof *handed);
}
uint64_t rc_call_n(uint64_t pc, unsigned n, ...) {
    const RcReadingProgram *p = &rc_reading_program;
    size_t lo = 0, hi = p->nrun;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (p->run[mid].entry < pc) lo = mid + 1;
        else hi = mid;
    }
    if (lo == p->nrun || p->run[lo].entry != pc) stop("a call of no function", pc);
    _Alignas(16) unsigned char entered[STATE], results[16] = {0};
    memcpy(entered, state, sizeof entered);
    va_list args;
    va_start(args, n);
    for (unsigned k = 0; k < n; ++k) {
        uint64_t x = va_arg(args, uint64_t);
        if (k < p->npassing) memcpy(entered + p->passing[k], &x, sizeof x);
    }
    va_end(args);
    for (unsigned k = 0; k < nhanded && k < p->nvectors; ++k) memcpy(entered + p->vectors[k], &handed[k], sizeof handed[k]);
    nhanded = 0;
    p->run[lo].run(entered, results);
    for (size_t k = 0; k < p->nvectors; ++k) // a result in a vector register is said as rc_given_vector() asks for it
        if (p->vectors[k] == p->run[lo].result) rc_give_v128(p->vector_names[k], rc_run_v128(results, 0));
    return rc_run_u64(results, 0);
}

void rc_back_is(uint64_t back) { back_at = back; }
uint64_t rc_back(void) { return back_at; }
_Noreturn void rc_go_back(uint64_t back, uint64_t value) {
    rc_mark *mark = (rc_mark *)(uintptr_t)back;
    mark->value = value;
    longjmp(mark->there, 1);
}

// The host's system calls are the guest's, but for what says something of the process the guest is
// not: its heap (the host program has its own), its thread pointer, its handlers and its threads.
uint64_t rc_syscall_n(unsigned n, ...) {
    static uint64_t heap, top;
    uint64_t v[7] = {0};
    va_list args;
    va_start(args, n);
    for (unsigned k = 0; k < n && k < 7; ++k) v[k] = va_arg(args, uint64_t);
    va_end(args);
    switch (v[0]) {
    case SYS_brk:
        if (!heap) {
            void *at = mmap(NULL, HEAP, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
            if (at == MAP_FAILED) return 0;
            heap = top = (uint64_t)(uintptr_t)at;
        }
        if (v[1] >= heap && v[1] <= heap + HEAP) top = v[1];
        return top;
    case SYS_arch_prctl:
        if (v[1] != ARCH_SET_FS) return (uint64_t)-EINVAL;
        memcpy(state + X86_SLOT_FS_BASE, &v[2], sizeof v[2]);
        return 0;
    case SYS_set_tid_address: return (uint64_t)getpid();
    case SYS_rt_sigaction: // the kernel's structure: the handler first, 0 the default and 1 ignored
        if (v[2] && mem64(v[2]) > 1) return (uint64_t)-ENOSYS;
        break;
    case SYS_clone:
        if (v[1] & CLONE_VM) return (uint64_t)-ENOSYS;
        break;
    }
    long r = syscall((long)v[0], v[1], v[2], v[3], v[4], v[5], v[6]);
    return r == -1 ? (uint64_t)-errno : (uint64_t)r;
}

uint64_t rc_helper(const char *name, uint64_t a, uint64_t b, uint64_t c) {
    for (unsigned i = 0; i < X86_HELPER_COUNT; ++i)
        if (x86_ir_helpers[i] && !strcmp(x86_ir_helpers[i]->name, name)) return x86_ir_helpers[i]->fn(state, a, b, c);
    stop("a helper there is not", 0);
}

// The first stack, as the kernel lays it out: argc, argv, the environment, the auxiliary vector.
int main(int argc, char **argv, char **envp) {
    size_t nenv = 0;
    while (envp[nenv]) nenv++;
    const uint64_t aux[] = {AT_PHDR,   rc_alone_headers,     AT_PHENT, sizeof(Elf64_Phdr), AT_PHNUM, rc_alone_nheaders, AT_PAGESZ, 4096,
                            AT_RANDOM, getauxval(AT_RANDOM), AT_ENTRY, rc_alone_entry,     AT_NULL,  0};
    unsigned char *room = alloca(RC_ALONE_ROOM + ((size_t)argc + nenv + 3) * sizeof(uint64_t) + sizeof aux + 16); // and its frame, below
    uint64_t *sp = (uint64_t *)(((uintptr_t)room + RC_ALONE_ROOM + 15) & ~(uintptr_t)15);
    uint64_t *at = sp;
    *at++ = (uint64_t)argc;
    for (int i = 0; i < argc; ++i) *at++ = (uint64_t)(uintptr_t)argv[i];
    *at++ = 0;
    for (size_t i = 0; i < nenv; ++i) *at++ = (uint64_t)(uintptr_t)envp[i];
    *at++ = 0;
    memcpy(at, aux, sizeof aux);

    const uint16_t fcw = 0x37f;
    const uint32_t mxcsr = 0x1f80;
    memcpy(state + X86_SLOT_FCW, &fcw, sizeof fcw);
    memcpy(state + X86_SLOT_MXCSR, &mxcsr, sizeof mxcsr);
    first_sp = (uint64_t)(uintptr_t)sp;
    memcpy(state + X86_RSP * 8, &first_sp, sizeof first_sp);
    rc_call_n(rc_alone_entry, 0);
    stop("the return of its entry", rc_alone_entry);
}
