// Runs a static, fixed-address x86-64 Linux program on the IR's interpreter, writes the functions
// it called as level-0 C (runtime/recompiler), and runs it again with that C compiled, each run of
// compiled code first checked against the interpreter (refactor/63-recompiler.md, section 0.4).
//
//   rc_guest emit LEVEL DIR ELF [ARG...]     run interpreted; write the called functions' C at
//                                            LEVEL (0 registers in the state, 1 in variables, 2 and
//                                            the flags where they are needed, 3 from the
//                                            function's values: only what is needed, 4 a
//                                            value written where it is used, 5 loops and
//                                            conditionals), a
//                                            function a file DIR/f_ENTRY.c, and their names in
//                                            DIR/functions.txt, of the called functions and every
//                                            function their direct calls reach; the program they
//                                            make (who calls whom, what each does to the state) in
//                                            DIR/program.txt. A file whose text would not change
//                                            is left as it is, so that only what changed compiles
//                                            again (a library a function: DIR/f_ENTRY.so)
//                                            With a reading form, also the guest's data and the
//                                            linker's options for it, DIR/alone_data.c and
//                                            DIR/alone.flags: what rc_alone.c needs to make
//                                            the text a program of its own
//   rc_guest run DIR COMPARE ELF [ARG...]    run with the compiled functions DIR/functions.txt
//                                            names; compare the first COMPARE runs that start at
//                                            each block
//   rc_guest run-nocalls DIR COMPARE ELF…    the same, every call of the guest's through this runner
//   rc_guest interp ELF [ARG...]             run interpreted
//   rc_guest read DIR COMPARE ELF [ARG...]   run interpreted, and with the reading form compiled
//                                            (DIR/reading.so, of DIR/reading_run.c and
//                                            DIR/reading.ld; and DIR/reading_unset.so when
//                                            there: see reading_unset): the first COMPARE calls of each
//                                            function that leaves only by returning are also
//                                            made of its reading form, by itself, and what it
//                                            gives and stores is held against the interpreter's
//   rc_guest read-I/N DIR COMPARE ELF…       the same of every Nth function, from the Ith on: N such
//                                            runs at once try every function once. Outcomes go to
//                                            DIR/reading_run.I.txt
//
// The guest's memory is the host's at the same addresses and its system calls are the host's, but
// for memory, which it gets from regions set aside here. A test's tool: one thread, no signals.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "arch/ir/ir_interp.h"
#include "arch/x86_64/cpu_state.h"
#include "arch/x86_64/lift.h"
#include "arch/x86_64/sse.h"
#include "recompiler/entries.h"
#include "recompiler/unwind.h"
#include "recompiler/globals.h"
#include "recompiler/records.h"
#include "recompiler/skips.h"
#include "recompiler/emit_c.h"
#include "recompiler/emitted.h"
#include "recompiler/program.h"
#include "recompiler/frame.h"
#include "recompiler/stack.h"
#include "recompiler/types.h"
#include "recompiler/values.h"
#include "rc_pages.h"
#include "rc_reading.h"
#include "../arch/helper_touch.h"

#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <inttypes.h>
#include <setjmp.h>
#include <signal.h>
#include <ucontext.h>
#include <stdio.h>
#include <sys/time.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define STACK UINT64_C(0x20000000)
#define STACK_SIZE (UINT64_C(8) << 20)
#define HEAP UINT64_C(0x40000000)
#define HEAP_SIZE (UINT64_C(64) << 20)
#define MAPS UINT64_C(0x50000000)
#define MAPS_SIZE (UINT64_C(256) << 20)
#define STACK_SLACK (UINT64_C(256) << 10) // how far below the stack pointer a comparison looks

typedef struct Block {
    IrBlock b;
    IrInterpCode code;
} Block;

static X86CpuState cpu;
static X86CpuEnv cpu_env;
static IrInterp interp;
static IrMemory memory;
static uint64_t image0, image1; // the program's segments, read-only data included
static uint64_t text0, text1, data0, data1, brk_top = HEAP, map_top = MAPS;
static Block **blocks;     // by address in the text
static uint8_t *called;    // addresses a call went to
static uint32_t *entry_of; // by address: 1 + the emitted function entered there
static uint32_t run_compare; // each block's first runs that are compared
static int direct_calls;   // emitted code calls emitted code (emitted.h, resolve)
static uint64_t n_direct;
static uint64_t n_checks, n_checks_failed, check_failed_pc;
static uint64_t n_helper_calls, n_helper_wrong;
static const char *helper_wrong;
// The stores to the stack compiled code did not make (RC_LEVEL_FRAME): how many, and, in a compared
// run, where and what, the last of each address.
#define ELIDED (1u << 20)
static uint64_t n_elided, n_elided_seen;
// RC_LEVEL_SIGNATURES: compared runs that gave some register the poison, and the bytes of state and
// memory that then differed between two poisons (what nobody is said to read) and were not compared.
static uint64_t n_poisoned_runs, n_poison_bytes;
static uint64_t poison_now = RC_POISON;
static struct {
    uint64_t addr;
    unsigned char value, other; // the byte it would have stored, and with the other poison
} *elided;
static uint32_t *elided_used, n_elided_used; // the entries in use: a trial clears and reads only these
static int elided_on, elided_full; // elided_on: 2 in the run with the other poison

static void elided_store(RcEnv *env, uint64_t addr, uint64_t value, unsigned bytes) {
    (void)env;
    n_elided++;
    if (!elided_on) return;
    for (unsigned b = 0; b < bytes; ++b) { // by the byte: cells of several sizes come and go at an address
        uint64_t at = addr + b;
        uint32_t i = (uint32_t)(at * 0x9e3779b1u) & (ELIDED - 1), n = 0;
        for (; n < ELIDED && elided[i].addr && elided[i].addr != at; i = (i + 1) & (ELIDED - 1)) n++;
        if (n == ELIDED) {
            elided_full = 1;
            return;
        }
        if (!elided[i].addr) elided_used[n_elided_used++] = i;
        unsigned char byte = (unsigned char)(value >> (8 * b));
        if (elided_on != 2) elided[i].value = byte;
        elided[i].addr = at, elided[i].other = byte;
    }
}
static uint32_t *owner;    // by address: 1 + the emitted function a block there belongs to
static uint32_t *compared; // by address: comparisons that started there
static const char *emit_path;
static int emit_failed; // the program does not hold what the run did
static RcLevel emit_level;
static uint32_t *interpreted; // by address: times the block there was interpreted
static const RcEmitted **emitted; // every library's functions
static size_t emitted_count;
static uint8_t *disabled;
static uint64_t n_compiled, n_interpreted, n_compared, n_faulted, n_differ;
static uint64_t n_unflagged; // compared runs that left saying the flags are not kept (RcEnv.flags_unspecified)

// The reading form's functions run by themselves (the `read` mode; below).
static const RcReadingRun *reading; // DIR/reading.so's table
// DIR/reading_unset.so's, or NULL: the same text built so that a variable no statement gave a value
// holds other bytes than in reading.so. Where the two then do different things, what the text
// does there depends on what it never set (in the guest: on what the stack happened to hold).
static const RcReadingRun *reading_unset;
static const RcReadingProgram *reading_program, *reading_unset_program;
static size_t reading_count;
static uint32_t *reading_of;        // by address: 1 + the function of the table entered there
static uint32_t *read_times;        // by function: calls compared
static uint64_t n_read, n_read_differ, n_read_needs, n_read_functions, n_read_calling, n_read_long, n_read_addresses;
static uint64_t n_read_twice; // compared calls run twice, with two values where a called function reads a register as entered
static uint64_t n_read_syscalls; // system calls a reading form's function asked for and was given
static uint64_t n_read_other, n_read_refuted; // the interpreter did not return from the call; and of a function said to
static const char **read_why; // by function: why its last call tried was not compared, or how it differed
static uint32_t *read_compared, *read_differed; // by function: calls compared, and those that differed
static unsigned share, shares = 1; // this run tries the functions i % shares == share only (read-I/N)
static const char *read_dir;  // where the reading form is: its outcomes are written there (reading_run.txt)
static uint8_t *read_same, *read_gave_up;   // by function: a call compared the same; no longer tried
static struct { const char *what; uint64_t n; } read_needed_of[16]; // by what was needed

static void die(const char *what, uint64_t x) {
    fprintf(stderr, "rc_guest: %s (%#" PRIx64 ")\n", what, x);
    _exit(125);
}

static size_t fetch(void *ctx, uint64_t pc, unsigned char *buf, size_t max) {
    (void)ctx;
    if (pc < text0 || pc >= text1) return 0;
    if (max > text1 - pc) max = (size_t)(text1 - pc);
    memcpy(buf, (void *)(uintptr_t)pc, max);
    return max;
}

static int no_read(void *ctx, uint64_t addr, void *out, size_t size) {
    (void)ctx, (void)addr, (void)out, (void)size;
    return IR_FAULT_MAPERR;
}

static int no_write(void *ctx, uint64_t addr, const void *in, size_t size) {
    (void)ctx, (void)addr, (void)in, (void)size;
    return IR_FAULT_MAPERR;
}

static int lift(void *ctx, IrBlock *b, uint64_t pc) {
    (void)ctx;
    X86LiftSource src = {NULL, fetch};
    X86LiftOptions options = {0};
    if (pc < text0 || pc >= text1) return -1;
    return x86_lift_block(b, pc, &src, &options);
}

// What a run saw: for a block's address, the addresses it went on to. `from` ascending.
typedef struct SeenFrom {
    uint64_t from, *to;
    size_t n;
} SeenFrom;

typedef struct Seen {
    SeenFrom *at;
    size_t n;
} Seen;

static Seen jumps; // of a block's indirect jump that is neither a call nor a return
static Seen calls; // of its indirect call
static Seen syscalls; // of a block that ends in a system call: the numbers it asked for
static uint64_t image0, image1; // the file's addresses
// The program as loaded, before it ran: its segments' bytes, and where its unwind tables' header is.
static struct { uint64_t at, size, reserved; int writable; unsigned char *bytes; } loaded[32];
static uint64_t entry, headers, nheaders; // of the guest's file
static size_t nloaded;
static uint64_t unwind_header;
static uint32_t *times;         // by address: calls that entered there
static Seen flows; // of every block: where it went, with the jump's hint in the top bits
#define FLOW_HINT 62

// How far the stack pointer moved between the start of a block and the start of the block that ran
// next in the same activation (after a call: when the callee had returned): from is the two
// addresses, the first in the low half; to, the distances seen.
static Seen moves;
#define KEPT 512 // bytes of the stack above the callee's return address that are held over a call
typedef struct Pending {
    uint64_t from, ret, sp_from, sp_called, target;
    uint32_t kept;
    unsigned char above[KEPT]; // what was at sp_called + 8 when the call was made
} Pending;
// The 8 bytes of the stack a call was seen to change above its return address: from is the call's
// block, to how far above where the stack pointer was when the callee was entered.
static Seen changed_above;
static Pending *pending; // the calls that have not returned
static size_t npending, pending_cap;

// What the run reaches of each frame (emit): every access of the stack the interpreter makes, by
// the block that is running in the frame it lands in and the function that frame's call entered
// (code may belong to several functions), as the distance from where the stack pointer was when the
// frame's function was entered, the bytes, and whether a callee made it. The frame an address lies
// in is the innermost one not below it: a callee reading its arguments on the stack reaches its
// caller's frame. The frame of whoever made the first call is not known, and is left out.
typedef struct Reached {
    uint64_t code;  // the block's pc, and above it the call's target
    uint64_t place; // 0: none; else 1, the distance (biased), the bytes, by a callee
} Reached;
static Reached *reached, reached_last[4096];
static size_t nreached, reached_cap;
static uint64_t access_pc; // the block the interpreter is running
#define REACH_PLUS_BIAS (INT64_C(1) << 31)
#define REACH_BYTES_MOST 127
static size_t reach_hash(Reached r) { return (size_t)((r.code * UINT64_C(0x9E3779B97F4A7C15) ^ r.place * UINT64_C(0xC2B2AE3D27D4EB4F)) >> 20); }
static void reach_add(Reached r) {
    if (2 * (nreached + 1) > reached_cap) {
        size_t cap = reached_cap ? 2 * reached_cap : 1 << 16;
        Reached *more = calloc(cap, sizeof *more);
        if (!more) _exit(125);
        for (size_t i = 0; i < reached_cap; ++i)
            if (reached[i].place) {
                size_t at = reach_hash(reached[i]) & (cap - 1);
                while (more[at].place) at = (at + 1) & (cap - 1);
                more[at] = reached[i];
            }
        free(reached);
        reached = more, reached_cap = cap;
    }
    size_t at = reach_hash(r) & (reached_cap - 1);
    while (reached[at].place && (reached[at].code != r.code || reached[at].place != r.place)) at = (at + 1) & (reached_cap - 1);
    if (!reached[at].place) reached[at] = r, nreached++;
}
static void reach(uint64_t addr, size_t bytes) {
    if (addr < STACK || addr >= STACK + STACK_SIZE || !npending) return;
    size_t i = npending - 1;
    uint64_t pc = access_pc;
    int callee = addr > pending[i].sp_called;
    if (callee) { // above the running function's return address: a caller's frame
        while (i > 0 && addr > pending[i - 1].sp_called) i--;
        if (!i) return;
        pc = pending[i--].from;
    }
    int64_t plus = (int64_t)(addr - pending[i].sp_called);
    if (plus < -REACH_PLUS_BIAS || pc >> 32 || pending[i].target >> 32) return;
    Reached r = {pc | pending[i].target << 32,
                 1 | (uint64_t)(plus + REACH_PLUS_BIAS) << 1 | (uint64_t)(bytes > REACH_BYTES_MOST ? REACH_BYTES_MOST : bytes) << 40 | (uint64_t)callee << 48};
    Reached *last = &reached_last[reach_hash(r) & 4095];
    if (last->code == r.code && last->place == r.place) return;
    *last = r;
    reach_add(r);
}
static int traced_read(void *ctx, uint64_t addr, void *out, size_t size) {
    (void)ctx;
    reach(addr, size);
    memcpy(out, (const void *)(uintptr_t)addr, size);
    return 0;
}
static int traced_write(void *ctx, uint64_t addr, const void *in, size_t size) {
    (void)ctx;
    reach(addr, size);
    memcpy((void *)(uintptr_t)addr, in, size);
    return 0;
}

static size_t seen_find(const Seen *s, uint64_t from) {
    size_t lo = 0, hi = s->n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (s->at[mid].from < from) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static void saw(Seen *s, uint64_t from, uint64_t to) {
    size_t i = seen_find(s, from);
    if (i == s->n || s->at[i].from != from) {
        s->at = realloc(s->at, (s->n + 1) * sizeof *s->at);
        if (!s->at) _exit(125);
        memmove(s->at + i + 1, s->at + i, (s->n - i) * sizeof *s->at);
        s->at[i] = (SeenFrom){from, NULL, 0};
        s->n++;
    }
    for (size_t k = 0; k < s->at[i].n; ++k)
        if (s->at[i].to[k] == to) return;
    s->at[i].to = realloc(s->at[i].to, (s->at[i].n + 1) * sizeof(uint64_t));
    if (!s->at[i].to) _exit(125);
    s->at[i].to[s->at[i].n++] = to;
}

static size_t seen_targets(const Seen *s, uint64_t pc, const uint64_t **targets) {
    size_t i = seen_find(s, pc);
    if (i == s->n || s->at[i].from != pc) return 0;
    *targets = s->at[i].to;
    return s->at[i].n;
}

static size_t jump_targets(void *ctx, uint64_t pc, const uint64_t **targets) {
    (void)ctx;
    return seen_targets(&jumps, pc, targets);
}

static size_t call_targets(void *ctx, uint64_t pc, const uint64_t **targets) {
    (void)ctx;
    return seen_targets(&calls, pc, targets);
}

static Block *block_at(uint64_t pc) {
    if (pc < text0 || pc >= text1) die("the guest runs what is not its text", pc);
    Block **slot = &blocks[pc - text0];
    if (!*slot) {
        Block *k = calloc(1, sizeof *k);
        if (!k) die("out of memory", pc);
        ir_block_init(&k->b, &x86_ir_guest);
        if (lift(NULL, &k->b, pc) || ir_interp_prepare(&k->code, &k->b)) die("a block does not lift", pc);
        *slot = k;
    }
    return *slot;
}

static void emit_functions(const char *path);

static void guest_exit(int status) {
    fflush(stdout);
    if (emit_path) emit_functions(emit_path);
    if (emitted)
        fprintf(stderr,
                "rc_guest: %zu functions; %" PRIu64 " runs of compiled code and %" PRIu64 " direct calls, %" PRIu64
                " blocks interpreted; %" PRIu64 " runs compared (%" PRIu64 " left by a failed access; %" PRIu64
                " without the flags), %" PRIu64 " differ\n",
                emitted_count, n_compiled, n_direct, n_interpreted, n_compared, n_faulted, n_unflagged, n_differ);
    if (emitted && n_elided)
        fprintf(stderr, "rc_guest: %" PRIu64 " stores to the stack not made; in the compared runs %" PRIu64
                        " bytes of them were all that differed where they would have been\n", n_elided, n_elided_seen);
    if (emitted && n_poisoned_runs)
        fprintf(stderr, "rc_guest: %" PRIu64 " compared runs gave registers nobody is said to read a value, and ran again with another: %"
                        PRIu64 " bytes differed between the two and were not compared\n", n_poisoned_runs, n_poison_bytes);
    if (emitted && n_checks) {
        fprintf(stderr, "rc_guest: %" PRIu64 " checks of calls and returns, %" PRIu64 " failed", n_checks, n_checks_failed);
        if (n_checks_failed) fprintf(stderr, " (the first at %#" PRIx64 ")", check_failed_pc);
        fputs("\n", stderr);
    }
    if (emitted && n_helper_calls) {
        fprintf(stderr, "rc_guest: %" PRIu64 " calls of helpers tested against what they say they touch of the state, %" PRIu64 " failed",
                n_helper_calls, n_helper_wrong);
        if (n_helper_wrong) fprintf(stderr, " (the first of %s)", helper_wrong);
        fputs("\n", stderr);
    }
    if (reading) {
        // Function by function: how many of its calls were compared and differed, and why its last
        // call tried was not compared.
        char path[4096];
        if (shares == 1) snprintf(path, sizeof path, "%s/reading_run.txt", read_dir);
        else snprintf(path, sizeof path, "%s/reading_run.%u.txt", read_dir, share);
        FILE *by = fopen(path, "w");
        for (size_t i = 0; by && i < reading_count; ++i)
            fprintf(by, "function %" PRIx64 ": %" PRIu32 " calls compared, %" PRIu32 " differ%s%s\n", reading[i].entry, read_compared[i], read_differed[i],
                    read_why[i] ? "; not compared: " : "", read_why[i] ? read_why[i] : "");
        if (by) fclose(by);
        size_t alone = 0;
        for (size_t i = 0; i < reading_count; ++i) alone += reading[i].alone != 0;
        fprintf(stderr, "rc_guest: reading form run: %" PRIu64 " of %zu functions compared (%" PRIu64 " of them with calls or what the model does not "
                        "say runs by itself; it says so of %zu); %" PRIu64 " calls compared, %" PRIu64 " differ; %" PRIu64
                        " addresses of a frame were the other's; %" PRIu64 " run with two values for what nobody keeps (a register as a called function was entered with it, or as a call left it); not compared: %" PRIu64 " need what is not there, %" PRIu64
                        " ran too long, %" PRIu64 " did not return; %" PRIu64 " against what the model says; %" PRIu64 " system calls given what the interpreter's gave\n",
                n_read_functions, reading_count, n_read_calling, alone, n_read, n_read_differ, n_read_addresses, n_read_twice, n_read_needs, n_read_long,
                n_read_other, n_read_refuted, n_read_syscalls);
        for (size_t k = 0; k < sizeof read_needed_of / sizeof *read_needed_of && read_needed_of[k].what; ++k)
            fprintf(stderr, "rc_guest:   needed %" PRIu64 " times: %s\n", read_needed_of[k].n, read_needed_of[k].what);
    }
    for (int top = 0; emitted && top < 5; ++top) { // what was interpreted most: code no function holds
        uint64_t best = 0;
        for (uint64_t pc = text0; pc < text1; ++pc)
            if (interpreted[pc - text0] > interpreted[best ? best - text0 : pc - text0] || (!best && interpreted[pc - text0]))
                best = pc;
        if (!best) break;
        fprintf(stderr, "rc_guest:   interpreted %" PRIu32 " times: %#" PRIx64 "\n", interpreted[best - text0], best);
        interpreted[best - text0] = 0;
    }
    _exit(n_differ || n_helper_wrong || emit_failed || n_read_differ || n_read_refuted ? 70 : status);
}

static uint64_t system_call(void) {
    uint64_t n = cpu.gpr[X86_RAX], a = cpu.gpr[X86_RDI], b = cpu.gpr[X86_RSI], c = cpu.gpr[X86_RDX];
    uint64_t d = cpu.gpr[10], e = cpu.gpr[8], f = cpu.gpr[9];
    switch (n) {
    case SYS_brk:
        if (a >= HEAP && a <= HEAP + HEAP_SIZE) brk_top = a;
        return brk_top;
    case SYS_mmap: {
        if (!(d & MAP_ANONYMOUS)) return (uint64_t)-ENOSYS;
        uint64_t len = (b + 4095) & ~UINT64_C(4095), at = map_top;
        if (len > MAPS + MAPS_SIZE - map_top) return (uint64_t)-ENOMEM;
        map_top += len;
        return at;
    }
    case SYS_munmap: // its addresses are not given again; its pages go back to the host (not in a run that is gone back from)
        if (!pages_begun() && a >= MAPS && a + b > a && a + b <= map_top) madvise((void *)(uintptr_t)a, (b + 4095) & ~UINT64_C(4095), MADV_DONTNEED);
        return 0;
    case SYS_mprotect: case SYS_rt_sigaction: case SYS_rt_sigprocmask: case SYS_madvise: return 0;
    case SYS_mremap: return (uint64_t)-ENOMEM;
    case SYS_arch_prctl:
        if (a != 0x1002) return (uint64_t)-EINVAL; // ARCH_SET_FS
        cpu.fs_base = b;
        return 0;
    case SYS_set_tid_address: case SYS_getpid: case SYS_gettid: return 1000;
    case SYS_exit: case SYS_exit_group: guest_exit((int)a); return 0;
    default: break;
    }
    long r = syscall((long)n, a, b, c, d, e, f);
    return r < 0 ? (uint64_t)-errno : (uint64_t)r;
}

// ---- comparing a run of compiled code with the interpreter -------------------------------------

typedef struct Region {
    uint64_t at, size;
} Region;

static size_t regions(Region r[4]) {
    uint64_t sp = cpu.gpr[X86_RSP], low = sp > STACK + STACK_SLACK ? sp - STACK_SLACK : STACK;
    r[0] = (Region){data0, data1 - data0};
    r[1] = (Region){HEAP, brk_top - HEAP};
    r[2] = (Region){MAPS, map_top - MAPS};
    r[3] = (Region){low, STACK + STACK_SIZE - low};
    return 4;
}

// The lowest address of the stack a comparison looks at.
static uint64_t stack_low(uint64_t sp) { return sp > STACK + STACK_SLACK ? sp - STACK_SLACK : STACK; }

static void keep(PagesImage *image) {
    if (pages_keep(image)) die("out of memory", pages_written());
}
static void complete(PagesImage *image) {
    if (pages_complete(image)) die("out of memory", pages_written());
}

static int in_function(const RcEmitted *f, uint64_t pc) {
    size_t lo = 0, hi = f->nblocks;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (f->blocks[mid] < pc) lo = mid + 1;
        else hi = mid;
    }
    return lo < f->nblocks && f->blocks[lo] == pc;
}

enum {
    CALL_DEPTH = 64, // direct calls open at once: bounds the host's stack
    TRIAL_CALLS = 4, // direct calls a compared run makes: bounds how far a comparison goes
};

// emitted.h, resolve: the code a direct call to `target` runs, or NULL for the call to leave. A
// compared run (its budget is not UINT32_MAX) makes TRIAL_CALLS of them; the guest's own run makes
// one once the callee's entry and the block the call returns to have had their comparisons, so
// that going through calls takes no comparison away.
static RcCode resolve(RcEnv *env, uint64_t target, uint64_t ret) {
    if (!direct_calls || target < text0 || target >= text1 || env->depth >= CALL_DEPTH) return NULL;
    uint32_t fi = entry_of[target - text0];
    if (!fi || disabled[fi - 1]) return NULL;
    if (env->budget != UINT32_MAX) {
        if (!env->budget) return NULL;
        env->budget--;
    } else {
        if (compared[target - text0] < run_compare) return NULL;
        if (ret >= text0 && ret < text1 && compared[ret - text0] < run_compare) return NULL;
        n_direct++;
    }
    return emitted[fi - 1]->code;
}

// Whether the block was left by its indirect jump: not by an EXIT_IF, which leaves with a jump too.
static int left_by_indirect(const IrBlock *b, const IrExit *exit) {
    if (b->term.kind != IR_TERM_JUMP_IND) return 0;
    if (exit->hint || exit->insn != b->term.insn) return exit->hint != 0;
    for (uint32_t i = 0; i < b->nops; ++i)
        if (b->ops[i].op == IR_EXIT_IF && b->ops[i].aux == IR_TRAP_NONE && b->ops[i].insn == b->term.insn)
            die("a block's indirect jump and an exit of the same instruction cannot be told apart", b->pc);
    return 1;
}

// Interprets from the state's pc until the guest leaves the function as its compiled code would:
// direct calls included, asked of resolve as the compiled code asks (env: the interpreter's own
// depth and budget).
static void interpret_run(const RcEmitted *f, RcEnv *env, IrExit *exit) {
    for (;;) {
        Block *k = block_at(cpu.rip);
        if (ir_interp_exec(&interp, &k->code, &cpu, &memory, exit)) die("the interpreter failed", cpu.rip);
        if (exit->kind != IR_EXIT_JUMP) return;
        // As the emitted C has it (emit_c.c): an indirect jump leaves, wherever it goes; a direct
        // call is a call, of the function itself too; any other jump stays while it is to a block
        // of the function.
        if (left_by_indirect(&k->b, exit)) return;
        if (exit->hint != IR_HINT_CALL) {
            if (in_function(f, exit->pc)) continue;
            return;
        }
        uint64_t ret = rc_block_end(&k->b);
        if (!resolve(env, exit->pc, ret)) return;
        env->depth++;
        interpret_run(emitted[entry_of[exit->pc - text0] - 1], env, exit);
        env->depth--;
        if (exit->kind != IR_EXIT_JUMP || exit->pc != ret || !in_function(f, ret)) return;
    }
}

#define WINDOW (UINT64_C(1) << 40)

// What a helper says it touches of the state (of the call, IrHelper.touch, or of any call,
// IrHelper.reads and IrHelper.writes), tested at each call the compiled code makes: run twice as
// tests/arch/helper_touch.h runs it, every register of the guest the call is not said to read
// being another the second time.

static uint64_t helper_checked(RcEnv *env, const IrHelper *h, uint64_t a, uint64_t b, uint64_t c) {
    static const uint64_t registers[] = {IR_STATE_SPAN(0, offsetof(X86CpuState, exit_kind)), 0};
    static unsigned char room[2 * sizeof(X86CpuState)];
    uint64_t value;
    size_t at = 0;
    const char *wrong = helper_touch_check(h, a, b, c, env->state, sizeof(X86CpuState), registers, room, &value, &at);
    n_helper_calls++;
    if (wrong && !n_helper_wrong++) {
        helper_wrong = h->name;
        fprintf(stderr, "rc_guest: the helper %s(%#" PRIx64 ", %#" PRIx64 ", %#" PRIx64 "): %s (byte %zu of the state)\n", h->name, a, b, c, wrong, at);
    }
    return value;
}

static void run_compiled(const RcEmitted *f, RcEnv *env, uint64_t limit, uint32_t budget) {
    memset(env, 0, sizeof *env);
    env->state = (unsigned char *)&cpu;
    env->guest = &x86_ir_guest;
    env->limit = limit;
    env->resolve = resolve;
    env->budget = budget;
    env->elided = elided_store;
    env->poison = poison_now;
    env->helper = helper_checked;
    f->code(env, cpu.rip);
    n_compiled++;
    n_checks += env->checks;
    if (env->checks_failed && !n_checks_failed) check_failed_pc = env->check_failed_pc;
    n_checks_failed += env->checks_failed;
}

// A compared run of compiled code is left through here when it fails in the host or does not end.
#define TRIAL_SECONDS 20
static sigjmp_buf trial_out;
static volatile sig_atomic_t trial_armed;

static volatile int trial_signal;
static void *volatile trial_address; // of the failed access, or of the instruction
static void *volatile trial_pc;      // where the host was
static void trial_broke(int sig, siginfo_t *info, void *context) {
    if (sig == SIGSEGV && info && pages_fault(info->si_addr)) return;
    trial_signal = sig, trial_address = info ? info->si_addr : NULL;
    trial_pc = context ? (void *)(uintptr_t)((ucontext_t *)context)->uc_mcontext.gregs[REG_RIP] : NULL;
    if (trial_armed) siglongjmp(trial_out, 1);
    signal(sig, SIG_DFL);
    raise(sig);
}

static void trial_watch(void) {
    static char stack[1 << 16];
    stack_t alt = {.ss_sp = stack, .ss_size = sizeof stack};
    struct sigaction sa = {.sa_sigaction = trial_broke, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER};
    const int signals[] = {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGALRM, SIGABRT}; // SIGABRT: the compiler's check of a frame it overran
    sigaltstack(&alt, NULL);
    for (size_t i = 0; i < sizeof signals / sizeof *signals; ++i) sigaction(signals[i], &sa, NULL);
}

// Runs the function's compiled code from the state `cpu0` and memory as pages_begin found it, and the
// interpreter from the same, both with guest memory ending at `limit`: an access at or above it fails. 0 when they left
// the same way with the same state and memory. Either way the interpreter's are left.
static int trial(const RcEmitted *f, const X86CpuState *cpu0, uint64_t limit, IrExit *exit) {
    X86CpuState cpu1;
    uint64_t pc = cpu0->rip;
    RcEnv env;
    if (!elided && (!(elided = calloc(ELIDED, sizeof *elided)) || !(elided_used = calloc(ELIDED, sizeof *elided_used)))) die("out of memory", 0);
    while (n_elided_used) elided[elided_used[--n_elided_used]].addr = 0;
    elided_on = 1, elided_full = 0;
    pages_restore();
    cpu = *cpu0;
    // Compiled code that is wrong may never end, or fail in the host: both are a difference, not
    // the end of this process.
    volatile int broke = 0;
    struct itimerval watch = {.it_value = {.tv_sec = TRIAL_SECONDS}}, off = {0};
    trial_armed = 1;
    if (sigsetjmp(trial_out, 1)) {
        broke = 1;
        memset(&env, 0, sizeof env);
    } else {
        setitimer(ITIMER_REAL, &watch, NULL);
        run_compiled(f, &env, limit, TRIAL_CALLS);
    }
    trial_armed = 0;
    elided_on = 0;
    setitimer(ITIMER_REAL, &off, NULL);
    cpu1 = cpu;
    PagesImage after, other = {0, NULL};
    keep(&after);
    // With what nobody is said to read made something else: what then differs is not compared, and
    // nothing else may differ, how it left included.
    X86CpuState cpu2 = cpu1;
    RcEnv env2;
    volatile int depends = 0;
    if (!broke && env.poisoned) {
        n_poisoned_runs++;
        pages_restore();
        cpu = *cpu0;
        poison_now = ~RC_POISON;
        elided_on = 2;
        trial_armed = 1;
        if (sigsetjmp(trial_out, 1)) {
            depends = 1;
        } else {
            setitimer(ITIMER_REAL, &watch, NULL);
            run_compiled(f, &env2, limit, TRIAL_CALLS);
        }
        trial_armed = 0;
        elided_on = 0;
        setitimer(ITIMER_REAL, &off, NULL);
        poison_now = RC_POISON;
        cpu2 = cpu;
        keep(&other);
        if (!depends && (env2.exit.kind != env.exit.kind || env2.exit.pc != env.exit.pc || env2.exit.trap != env.exit.trap ||
                         env2.exit.fault != env.exit.fault || env2.exit.info != env.exit.info))
            depends = 1;
    }
    pages_restore();
    cpu = *cpu0;
    memory.limit = limit;
    RcEnv mirror = {.budget = TRIAL_CALLS};
    interpret_run(f, &mirror, exit);
    memory.limit = WINDOW;
    complete(&after);
    const uint64_t low = stack_low(cpu0->gpr[X86_RSP]);
    if (!broke && env.poisoned && !depends) { // what differed between the two poisons is the interpreter's
        complete(&other);
        for (size_t i = 0; i < sizeof cpu; ++i)
            if (((unsigned char *)&cpu1)[i] != ((unsigned char *)&cpu2)[i]) ((unsigned char *)&cpu1)[i] = ((unsigned char *)&cpu)[i], n_poison_bytes++;
        for (size_t o = 0; o < after.n * PAGE_BYTES; ++o) {
            if (!(o % PAGE_BYTES) && !memcmp(after.bytes + o, other.bytes + o, PAGE_BYTES)) o += PAGE_BYTES - 1;
            else if (after.bytes[o] != other.bytes[o]) {
                uint64_t at = pages_at(o / PAGE_BYTES) + o % PAGE_BYTES;
                after.bytes[o] = *(const unsigned char *)(uintptr_t)at, n_poison_bytes += at < STACK || at >= STACK + STACK_SIZE || at >= low;
            }
        }
    }
    free(other.bytes);
    const char *what = NULL;
    size_t where = 0;
    uint64_t ours = 0, theirs = 0; // the 8 bytes around the first difference
    if (broke) {
        what = "ending at all: it failed in the host or ran too long";
    } else if (depends) {
        what = "what nobody is said to read: with another value there it left another way";
    } else if (env.exit.kind != exit->kind || env.exit.pc != exit->pc || env.exit.trap != exit->trap ||
        env.exit.hint != exit->hint) {
        what = "how it left";
    } else if (exit->kind == IR_EXIT_FAULT && (env.exit.fault != exit->fault || env.exit.write != exit->write ||
                                               env.exit.stack != exit->stack || env.exit.info != exit->info)) {
        what = "the fault";
    } else if (env.flags_unspecified &&
               (memcpy((unsigned char *)&cpu1 + x86_ir_guest.flags_offset, (unsigned char *)&cpu + x86_ir_guest.flags_offset,
                       x86_ir_guest.flags_size),
                n_unflagged++, 0)) {
    } else if (memcmp(&cpu1, &cpu, sizeof cpu)) {
        what = "the state";
        while (((const unsigned char *)&cpu1)[where] == ((const unsigned char *)&cpu)[where]) where++;
        memcpy(&ours, (const unsigned char *)&cpu1 + (where & ~(size_t)7), 8);
        memcpy(&theirs, (const unsigned char *)&cpu + (where & ~(size_t)7), 8);
    } else {
        // A store the compiled code did not make: where the interpreter's memory holds what it
        // would have stored, that is the whole difference there.
        for (uint32_t u = 0; u < n_elided_used; ++u) {
            uint32_t k = elided_used[u];
            uint64_t addr = elided[k].addr;
            size_t i = addr ? pages_find(addr) : SIZE_MAX;
            if (i == SIZE_MAX) continue;
            // By the byte: a later store both runs made may lie over part of it.
            const unsigned char *theirs = (const unsigned char *)(uintptr_t)addr;
            unsigned char *ours = after.bytes + i * PAGE_BYTES + addr % PAGE_BYTES;
            int was = *ours != *theirs && *theirs == (unsigned char)elided[k].value;
            // What it would have stored is in part what nobody is said to read, as what a store that
            // was made has of it (the two poisons, above).
            int nobodys = *ours != *theirs && !was && elided[k].value != elided[k].other;
            if (was || nobodys) *ours = *theirs;
            n_elided_seen += (uint64_t)was, n_poison_bytes += (uint64_t)nobodys;
        }
        if (elided_full) what = "the stores it did not make: too many to hold";
        for (size_t i = 0; i < after.n && !what; ++i) {
            const unsigned char *p = after.bytes + i * PAGE_BYTES, *now = (const unsigned char *)(uintptr_t)pages_at(i);
            if (!memcmp(p, now, PAGE_BYTES)) continue;
            uint64_t at = pages_at(i);
            size_t o = at >= STACK && at < low ? (low - at < PAGE_BYTES ? (size_t)(low - at) : PAGE_BYTES) : 0; // too far below the stack pointer
            while (o < PAGE_BYTES && p[o] == now[o]) o++;
            if (o == PAGE_BYTES) continue;
            what = "memory", where = at + o;
            memcpy(&ours, p + (o & ~(size_t)7), 8);
            memcpy(&theirs, now + (o & ~(size_t)7), 8);
        }
    }
    free(after.bytes);
    n_compared++;
    if (exit->kind == IR_EXIT_FAULT) n_faulted++;
    if (!what) return 0;
    n_differ++;
    fprintf(stderr, "rc_guest: function %#" PRIx64 " from %#" PRIx64 " with memory to %#" PRIx64 " differs in %s (%#zx",
            f->entry, pc, limit, what, where);
    if (!strcmp(what, "the state") && x86_ir_guest.slot_name && x86_ir_guest.slot_name((uint32_t)where))
        fprintf(stderr, ", %s", x86_ir_guest.slot_name((uint32_t)where));
    fprintf(stderr, "; %#" PRIx64 " against %#" PRIx64 "): compiled left as %u to %#" PRIx64 " (fault %u at %#" PRIx64 "), the interpreter as %u to %#" PRIx64
                    " (fault %u at %#" PRIx64 ")\n",
            ours, theirs, env.exit.kind, env.exit.pc, env.exit.fault, env.exit.info, exit->kind, exit->pc, exit->fault, exit->info);
    return -1;
}

// Compares a run of the function from the state's pc (trial), first with memory that ends early,
// in several places, so that accesses fail and the function leaves in its middle: at the data, in
// the stack around the stack pointer, at the heap and at the mappings. Then with all of it, which
// is the run the guest goes on from.
static int compare(const RcEmitted *f, IrExit *exit) {
    const X86CpuState cpu0 = cpu;
    uint64_t sp = cpu.gpr[X86_RSP];
    const uint64_t limits[] = {data0, sp & ~UINT64_C(4095), sp, sp + 8, sp + 64, HEAP, MAPS, WINDOW};
    int differs = 0;
    pages_begin();
    for (size_t i = 0; i < sizeof limits / sizeof *limits; ++i) differs |= trial(f, &cpu0, limits[i], exit);
    pages_end();
    return differs;
}

// ---- the reading form, a function by itself ----------------------------------------------------

// The reading form is not the machine: its frame is the host's, it has no stack pointer and no
// flags. What it can be held to is what somebody else sees of a call: the result, and memory
// outside the frame (everything but the stack below where the caller's begins).
static const char *volatile read_needs;
#define READ_BLOCKS 2000000 // of the interpreter, for one call and the calls it makes
#define READ_HOST_STACK (UINT64_C(1) << 20) // how far below the trial the reading form's frames are looked for

// How many arguments Linux reads of each system call a guest here makes (a kernel knows its own:
// this runner's is the few calls of system_call() and the host's for the rest). -1: not said.
static int syscall_arity(uint64_t number) {
    static const struct { uint16_t number; uint8_t arguments; } of[] = {
        {SYS_read, 3}, {SYS_write, 3}, {SYS_open, 3}, {SYS_close, 1}, {SYS_stat, 2}, {SYS_fstat, 2}, {SYS_lstat, 2}, {SYS_lseek, 3},
        {SYS_mmap, 6}, {SYS_mprotect, 3}, {SYS_munmap, 2}, {SYS_brk, 1}, {SYS_rt_sigaction, 4}, {SYS_rt_sigprocmask, 4}, {SYS_ioctl, 3},
        {SYS_readv, 3}, {SYS_writev, 3}, {SYS_uname, 1}, {SYS_access, 2}, {SYS_mremap, 5}, {SYS_madvise, 3}, {SYS_dup, 1}, {SYS_dup2, 2}, {SYS_nanosleep, 2},
        {SYS_getpid, 0}, {SYS_exit, 1}, {SYS_kill, 2}, {SYS_fcntl, 3}, {SYS_getcwd, 2}, {SYS_rename, 2}, {SYS_unlink, 1}, {SYS_readlink, 3},
        {SYS_gettimeofday, 2}, {SYS_arch_prctl, 2}, {SYS_gettid, 0}, {SYS_time, 1}, {SYS_futex, 6}, {SYS_set_tid_address, 1},
        {SYS_clock_gettime, 2}, {SYS_exit_group, 1}, {SYS_tkill, 2}, {SYS_openat, 4}, {SYS_newfstatat, 4}, {SYS_getrandom, 3},
        {SYS_pread64, 4}, {SYS_pwrite64, 4}, {SYS_fsync, 1}, {SYS_fdatasync, 1}, {SYS_ftruncate, 2}, {SYS_geteuid, 0}, {SYS_fchown, 3},
        {SYS_mkdir, 2}, {SYS_rmdir, 1}, {SYS_fchmod, 2}, {SYS_utimes, 2},
        {SYS_chdir, 1}, {SYS_chmod, 2}, {SYS_chown, 3}, {SYS_link, 2}, {SYS_symlink, 2}, {SYS_truncate, 2}, {SYS_umask, 1}, {SYS_utimensat, 4},
        {SYS_getdents64, 3}, {SYS_pipe, 1}, {SYS_pipe2, 2}, {SYS_dup3, 3}, {SYS_poll, 3}, {SYS_select, 5}, {SYS_getuid, 0}, {SYS_getgid, 0},
        {SYS_getegid, 0}, {SYS_getppid, 0}, {SYS_setuid, 1}, {SYS_setgid, 1}, {SYS_wait4, 4}, {SYS_execve, 3}, {SYS_vfork, 0}, {SYS_fork, 0},
        {SYS_times, 1}, {SYS_getrusage, 2}, {SYS_sched_yield, 0}, {SYS_clock_nanosleep, 4}, {SYS_clock_getres, 2}, {SYS_setitimer, 3},
        {SYS_sigaltstack, 2}, {SYS_rt_sigsuspend, 2}, {SYS_rt_sigreturn, 0}, {SYS_tgkill, 3}, {SYS_unlinkat, 3}, {SYS_renameat, 4}, {SYS_mkdirat, 3},
        {SYS_readlinkat, 4}, {SYS_faccessat, 3}, {SYS_prlimit64, 4}, {SYS_statx, 5}, {SYS_socket, 3}, {SYS_connect, 3}, {SYS_statfs, 2}, {SYS_fstatfs, 2},
    };
    for (size_t i = 0; i < sizeof of / sizeof *of; ++i)
        if (of[i].number == number) return of[i].arguments;
    return -1;
}

// The system calls the interpreter made in the call being tried, in order: what each was asked
// and gave, and the bytes of memory it changed. The reading form's function makes none: where it
// asks for one it is given the next of these, if it asks the same.
typedef struct SysEffect {
    uint64_t at;
    uint32_t size;
    // How the kernel was told of it, for bytes on the stack: `off` bytes above argument `arg`
    // (slot -1), or above the address the 8 bytes `slot` above that argument held (an array of
    // buffers, a structure that names one). arg -1: nothing the call was given leads there.
    int8_t arg;
    int16_t slot;
    uint32_t off;
    unsigned char *bytes;
} SysEffect;
enum { SYS_REACH = 1 << 16, SYS_SLOTS = 256 }; // how far above an address the kernel is taken to write; how much of what an argument points at is looked at
static int mapped_address(uint64_t a);
typedef struct SysCall {
    uint64_t number, args[6], result;
    size_t effects, neffects;
} SysCall;
enum { SYS_CALLS = 64 }; // of one call tried; one that makes more is not compared
// A call tried while another is (a function the tried one calls): each has the system calls made
// since it began, so they are kept until the outermost ends. And each keeps what the heap and the
// mappings held above where they ended as it began, before a system call of it made them reach there.
enum { READ_DEPTH = 48 };
static unsigned read_depth;
static uint32_t read_compare; // calls of each function that are tried
static SysCall *sys_calls;
static SysEffect *sys_effects;
static size_t sys_n, sys_calls_room, sys_from, sys_to, sys_at, sys_neffects, sys_room;
static char sys_wrong[160]; // how the reading form's system calls were not the interpreter's
static uint64_t read_host0, read_host1, read_kept0, read_kept1, read_dead; // the reading form's frames; the interpreter's are below read_dead

static void sys_clear(void) {
    for (size_t i = 0; i < sys_neffects; ++i) free(sys_effects[i].bytes);
    sys_n = sys_at = sys_neffects = 0;
}

// What the system calls a guest here makes write: how many bytes at which argument. 0: as many as the
// result says, and no more than argument `most`.
static const struct { uint16_t number; uint8_t arg; uint16_t bytes; uint8_t most; } sys_writes[] = {
    {SYS_stat, 1, sizeof(struct stat), 0}, {SYS_lstat, 1, sizeof(struct stat), 0}, {SYS_fstat, 1, sizeof(struct stat), 0}, {SYS_newfstatat, 2, sizeof(struct stat), 0},
    {SYS_read, 1, 0, 2}, {SYS_pread64, 1, 0, 2}, {SYS_getcwd, 0, 0, 1}, {SYS_readlink, 1, 0, 2}, {SYS_getrandom, 0, 0, 1},
    {SYS_clock_gettime, 1, sizeof(struct timespec), 0}, {SYS_gettimeofday, 0, sizeof(struct timeval), 0},
};

// Lets the system call about to be made write to the guest's memory, which the kernel would not
// (pages_begin): where the call is known to write, else wherever its arguments lead.
static void sys_reach(const SysCall *c) {
    int known = 0;
    for (size_t k = 0; k < sizeof sys_writes / sizeof *sys_writes; ++k) {
        if (sys_writes[k].number != c->number) continue;
        pages_touch(c->args[sys_writes[k].arg], sys_writes[k].bytes ? sys_writes[k].bytes : c->args[sys_writes[k].most]);
        known = 1;
    }
    for (int k = 0; !known && k < 6; ++k) {
        uint64_t a = c->args[k];
        pages_touch(a, SYS_REACH);
        for (int j = 0; j < SYS_SLOTS && mapped_address(a + (uint64_t)j) && mapped_address(a + (uint64_t)j + 7); j += 8) {
            uint64_t w;
            memcpy(&w, (const void *)(uintptr_t)(a + (uint64_t)j), 8);
            pages_touch(w, SYS_REACH);
        }
    }
}

// One more effect of the system call being made: `size` bytes as they are now.
static SysEffect *sys_effect(uint64_t at, uint32_t size) {
    if (sys_neffects == sys_room) {
        sys_room = sys_room ? 2 * sys_room : 64;
        sys_effects = realloc(sys_effects, sys_room * sizeof *sys_effects);
        if (!sys_effects) die("out of memory", sys_room);
    }
    SysEffect *e = &sys_effects[sys_neffects++];
    *e = (SysEffect){.at = at, .size = size, .arg = -1, .slot = -1, .off = SYS_REACH, .bytes = malloc(size)};
    if (!e->bytes) die("out of memory", size);
    memcpy(e->bytes, (const void *)(uintptr_t)at, size);
    return e;
}

// The interpreter's block ended with a system call: makes it, and keeps it.
static void sys_make(void) {
    if (sys_n == sys_calls_room) {
        sys_calls_room = sys_calls_room ? 2 * sys_calls_room : 64;
        sys_calls = realloc(sys_calls, sys_calls_room * sizeof *sys_calls);
        if (!sys_calls) die("out of memory", sys_calls_room);
    }
    SysCall *c = &sys_calls[sys_n++];
    *c = (SysCall){.number = cpu.gpr[X86_RAX], .args = {cpu.gpr[X86_RDI], cpu.gpr[X86_RSI], cpu.gpr[X86_RDX], cpu.gpr[10], cpu.gpr[8], cpu.gpr[9]}, .effects = sys_neffects};
    sys_reach(c);
    PagesImage was;
    keep(&was);
    c->result = system_call();
    if (c->result == (uint64_t)-EFAULT) { // a place nothing told of: with all of memory open
        Region all[4];
        for (size_t i = 0, n = regions(all); i < n; ++i) pages_touch(all[i].at, all[i].size);
        complete(&was);
        c->result = system_call();
    }
    cpu.gpr[X86_RAX] = c->result;
    for (size_t i = 0; i < was.n; ++i)
        for (uint64_t o = 0; o < PAGE_BYTES; ++o) {
            const unsigned char *p = was.bytes + i * PAGE_BYTES, *now = (const unsigned char *)(uintptr_t)pages_at(i);
            if (p[o] == now[o]) continue;
            uint64_t end = o + 1, same = 0;
            for (uint64_t q = end; q < PAGE_BYTES && same < 16; ++q) // one effect across short runs it left as they were
                if (p[q] != now[q]) end = q + 1, same = 0;
                else same++;
            SysEffect *e = sys_effect(pages_at(i) + o, (uint32_t)(end - o));
            for (int k = 0; e->at >= STACK && e->at < STACK + STACK_SIZE && k < 6; ++k) {
                uint64_t a = c->args[k];
                if (a <= e->at && e->at - a < e->off) e->arg = (int8_t)k, e->slot = -1, e->off = (uint32_t)(e->at - a);
                for (int j = 0; j < SYS_SLOTS && mapped_address(a + (uint64_t)j) && mapped_address(a + (uint64_t)j + 7); j += 8) {
                    uint64_t w;
                    memcpy(&w, (const void *)(uintptr_t)(a + (uint64_t)j), 8);
                    if (w <= e->at && e->at - w < e->off) e->arg = (int8_t)k, e->slot = (int16_t)j, e->off = (uint32_t)(e->at - w);
                }
            }
            o = end - 1;
        }
    // And what a call is known to write, whether or not it was there before: the reading form's
    // function has its own frame, which held something else.
    for (size_t k = 0; k < sizeof sys_writes / sizeof *sys_writes; ++k) {
        if (sys_writes[k].number != c->number || (int64_t)c->result < 0) continue;
        uint64_t size = sys_writes[k].bytes ? sys_writes[k].bytes : c->result, at = c->args[sys_writes[k].arg];
        if (!size || !mapped_address(at) || !mapped_address(at + size - 1)) continue;
        SysEffect *e = sys_effect(at, (uint32_t)size);
        e->arg = (int8_t)sys_writes[k].arg, e->off = 0;
    }
    c->neffects = sys_neffects - c->effects;
    free(was.bytes);
}

static int read_frame_ours(uint64_t a) { return (a >= read_host0 && a < read_host1) || (a >= read_kept0 && a < read_kept1); }
// Whether `at` is a word of the function's own beyond its frame: an argument it takes on the stack
// (its text has it in a variable, and what it leaves there is not its caller's to read).
static int read_argument(const RcReadingRun *r, uint64_t at) {
    return at >= read_dead && at < read_dead + 64 * 8 && (r->stack >> (at - read_dead) / 8 & 1);
}
static int read_frame_pair(uint64_t ours, uint64_t theirs) { return read_frame_ours(ours) && theirs >= STACK && theirs < read_dead; }

// The reading form's function asks for a system call: values[0] its number, then the arguments it
// gives. The next the interpreter made, if it is that one (an address of the function's own frame
// where the interpreter gave one of its own is the same said in the other's addresses): what it
// changed of memory is changed (in a frame, where the arguments lead: SysEffect), and its result
// given. What the kernel read through an argument is not looked at.
static void read_needed(const char *what);
static uint64_t read_syscall(unsigned n, const uint64_t *values) {
    if (sys_at == sys_to) {
        snprintf(sys_wrong, sizeof sys_wrong, "system call %" PRIu64 " that the interpreter did not make (it made %zu)", values[0], sys_to - sys_from);
        siglongjmp(trial_out, 3);
    }
    const SysCall *c = &sys_calls[sys_at++];
    if (values[0] != c->number) {
        snprintf(sys_wrong, sizeof sys_wrong, "system call %" PRIu64 " where the interpreter made %" PRIu64, values[0], c->number);
        siglongjmp(trial_out, 3);
    }
    int reads = syscall_arity(c->number);
    for (unsigned k = 1; k < n && k <= (reads < 0 ? 6u : (unsigned)reads); ++k) {
        if (values[k] == c->args[k - 1]) continue;
        if (read_frame_pair(values[k], c->args[k - 1])) {
            n_read_addresses++;
            continue;
        }
        snprintf(sys_wrong, sizeof sys_wrong, "argument %u of system call %" PRIu64 ": %#" PRIx64 " against %#" PRIx64, k, c->number, values[k], c->args[k - 1]);
        siglongjmp(trial_out, 3);
    }
    for (size_t i = 0; i < c->neffects; ++i) {
        const SysEffect *e = &sys_effects[c->effects + i];
        uint64_t at = e->at;
        if (at >= STACK && at < read_dead) {
            // In the interpreter's frames: the function's own are elsewhere, and where is what it
            // gave the call says.
            if (e->arg < 0 || (unsigned)e->arg + 1 >= n) read_needed("a system call that writes a frame where nothing the function gave it says");
            at = values[e->arg + 1];
            if (e->slot >= 0) memcpy(&at, (const void *)(uintptr_t)(at + (uint64_t)e->slot), 8);
            at += e->off;
        }
        memcpy((void *)(uintptr_t)at, e->bytes, e->size);
    }
    n_read_syscalls++;
    return c->result;
}

static void read_needed(const char *what) {
    read_needs = what;
    siglongjmp(trial_out, 2);
}
static const char read_unset[] = "what no statement set: a variable or bytes of a frame read before anything was put there";
enum { READ_TRIES = 3 }; // calls of a function that could not be compared before it is left alone

// One run of the reading form's function from the state `from`: 0, 1 when it failed in the host or
// ran too long, 2 when it needed what is not there (read_needs), 3 when its system calls were not
// the interpreter's (sys_wrong).
// `lower`: how far below their usual place its frames are, the host's and the kept stacks'.
static int read_run(const RcReadingRun *r, const X86CpuState *from, uint64_t other, size_t lower, unsigned char *result) {
    volatile int broke = 0;
    struct itimerval watch = {.it_value = {.tv_sec = TRIAL_SECONDS}}, off = {0};
    trial_armed = 1;
    sys_at = sys_from;
    if ((broke = sigsetjmp(trial_out, 1)) == 0) {
        setitimer(ITIMER_REAL, &watch, NULL);
        rc_reading_enter((const unsigned char *)from, sizeof *from, (uint32_t)(offsetof(X86CpuState, gpr) + 8 * X86_RSP), other, read_needed);
        rc_reading_place(lower);
        // Below the stack pointer the guest's stack is the called function's frame to come: the
        // reading form's frames are elsewhere, so what it reads there (through an address made
        // of the frame's place) is what nobody keeps, as the other value says.
        uint64_t sp = from->gpr[X86_RSP], low = stack_low(sp);
        pages_touch(low, sp - low);
        for (uint64_t at = low & ~UINT64_C(7); at + 8 <= sp; at += 8) memcpy((void *)(uintptr_t)at, &other, 8);
        volatile char *room = alloca(lower + 16);
        room[0] = 0;
        r->run((const unsigned char *)from, result);
    }
    trial_armed = 0;
    setitimer(ITIMER_REAL, &off, NULL);
    return broke;
}

// The state is at the entry of function `r`, just called. Runs the call interpreted, which is
// what the guest goes on from, and where it returned also the reading form's function from the
// same memory. `exit` is how the interpreter's last block left. Any function is tried: what its
// reading form needs that is not there, or a call the interpreter does not return from, is a call
// not compared, and after READ_TRIES of those the function is left alone.
static void read_trial(const RcReadingRun *r, IrExit *exit) {
    size_t ri = (size_t)(r - reading);
    const X86CpuState cpu0 = cpu;
    const uint64_t started = n_interpreted;
    if (!read_depth) sys_clear();
    const size_t sys0 = sys_n;
    uint64_t sp = cpu.gpr[X86_RSP], ret, dead = sp + 8;
    memcpy(&ret, (const void *)(uintptr_t)sp, 8);
    pages_begin();
    read_depth++;
    int returned = 0, after_call = 0;
    while (n_interpreted - started < READ_BLOCKS) {
        uint64_t pc = cpu.rip;
        if (pc < text0 || pc >= text1) die("the guest runs what is not its text", pc);
        // A function it calls is tried as any is, while this call goes on.
        uint32_t inner = after_call && read_depth < READ_DEPTH ? reading_of[pc - text0] : 0;
        if (inner && read_times[inner - 1] < read_compare) {
            read_times[inner - 1]++;
            read_trial(&reading[inner - 1], exit);
        } else {
            if (ir_interp_exec(&interp, &block_at(pc)->code, &cpu, &memory, exit)) die("the interpreter failed", pc);
            n_interpreted++;
        }
        after_call = exit->kind == IR_EXIT_JUMP && exit->hint == IR_HINT_CALL;
        if (exit->kind == IR_EXIT_SYSCALL && sys_n - sys0 < SYS_CALLS) {
            // Made here, once, and kept for the reading form's function. (One that ends the guest
            // does not come back.)
            sys_make();
            continue;
        }
        if (exit->kind != IR_EXIT_JUMP) break; // not by itself after all
        if (cpu.gpr[X86_RSP] > sp) {
            returned = exit->pc == ret ? 1 : -1;
            break;
        }
    }
    read_depth--;
    if (returned != 1) {
        read_why[ri] = !returned && exit->kind == IR_EXIT_JUMP ? "the interpreter ran too long" : "the interpreter did not return from it";
        if (!returned && exit->kind == IR_EXIT_JUMP) n_read_long++; // still running: too long to hold against
        else if (r->alone) {
            n_read_refuted++;
            fprintf(stderr, "rc_guest: function %#" PRIx64 " is said to leave only by returning and left at %#" PRIx64 "\n", r->entry, exit->pc);
        } else n_read_other++; // a system call, or it left some other way
        if (++read_gave_up[ri] < READ_TRIES) read_times[ri]--;
        else read_times[ri] = UINT32_MAX;
        pages_end();
        return;
    }
    sys_from = sys0, sys_to = sys_n;
    const X86CpuState cpu1 = cpu;
    PagesImage after;
    keep(&after);
    pages_restore();
    unsigned char result[16] = {0};
    // The reading form's frames are the host's: an address of one, stored or given where the
    // interpreter has an address of its own frames (below where the caller's begin), is the same
    // thing said in the other's addresses, not a difference.
    volatile char here = 0;
    uint64_t host1 = (uint64_t)(uintptr_t)&here, host0 = host1 - READ_HOST_STACK, kept0, kept1;
    rc_reading_stacks(&kept0, &kept1);
    read_host0 = host0, read_host1 = host1, read_kept0 = kept0, read_kept1 = kept1, read_dead = dead;
    int broke = read_run(r, &cpu0, RC_POISON, 0, result);
    const uint64_t others[] = {~RC_POISON, 0};
    for (size_t again = 0; again < 2 && broke != 2 && rc_reading_poisoned(); ++again) {
        // A function it called read a register as it was entered with it: again with another
        // value there, and what then differs, or fails, depends on what is not there. And again
        // with none: what only asks whether there is something sees no difference between the two.
        PagesImage mine;
        unsigned char result2[16] = {0};
        char wrong1[sizeof sys_wrong];
        snprintf(wrong1, sizeof wrong1, "%s", broke == 3 ? sys_wrong : "");
        keep(&mine);
        pages_restore();
        int broke2 = read_run(r, &cpu0, others[again], 0, result2), depends = broke || broke2 || memcmp(result, result2, r->bytes) != 0;
        // Asking for the same wrong system call with either value is no dependence on the value:
        // it is what the reading form does, and is held against it below.
        int same_failure = broke == 3 && broke2 == 3 && !strcmp(wrong1, sys_wrong);
        if (same_failure) depends = 0;
        const char *in = broke == 3 || broke2 == 3 ? "the system calls it makes"
                         : broke ? "whether it runs at all: with the one value it fails in the host"
                         : broke2 == 2 ? read_needs
                         : broke2 ? "whether it runs at all: with the other value it fails in the host"
                         : depends ? "its result" : "what it stores";
        complete(&mine);
        uint64_t stored = 0;
        for (size_t i = 0; i < mine.n && !depends; ++i) {
            const uint64_t page = pages_at(i);
            if (!memcmp(mine.bytes + i * PAGE_BYTES, (const void *)(uintptr_t)page, PAGE_BYTES)) continue;
            for (uint64_t o = 0; o < PAGE_BYTES && !depends; ++o)
                if (!(page + o >= STACK && page + o < dead) && !read_argument(r, page + o) && mine.bytes[i * PAGE_BYTES + o] != *(const unsigned char *)(uintptr_t)(page + o)) depends = 1, stored = page + o;
        }
        free(mine.bytes);
        n_read_twice++;
        if (same_failure) depends = 0;
        if (depends) broke = 2, read_needs = "a register nobody keeps: as a called function was entered with it, or as a call left it";
        Dl_info where = {0}, at = {0};
        const char *last_name = dladdr(rc_reading_last(), &where) && where.dli_sname ? where.dli_sname : "?";
        const char *failed_in = (broke || broke2 == 1) && dladdr(trial_pc, &at) && at.dli_sname ? at.dli_sname : "";
        if (depends && !read_gave_up[ri])
            fprintf(stderr, "rc_guest: the reading form of %#" PRIx64 " depends on what nobody keeps (%s%s%s%s%s; last in %s; failed in %s; stored at %#" PRIx64 "): %s\n", r->entry, in,
                    broke == 3 ? ": with the one value, " : "", wrong1, broke2 == 3 ? ": with the other, " : "", broke2 == 3 ? sys_wrong : "", last_name, failed_in, stored,
                    rc_reading_first());
    }
    const char *what = NULL;
    uint64_t where = 0, had = 0, wanted = 0; // the 8 bytes around the first difference
    if (broke == 3 || (!broke && sys_at != sys_to)) {
        if (broke != 3) snprintf(sys_wrong, sizeof sys_wrong, "%zu of the %zu system calls the interpreter made", sys_at - sys_from, sys_to - sys_from);
        broke = 3, what = sys_wrong;
    } else if (broke == 1) {
        what = "ending at all: it failed in the host or ran too long";
    } else if (!broke && r->bytes && memcmp(result, (const unsigned char *)&cpu1 + r->result, r->bytes)) {
        uint64_t ours, theirs;
        memcpy(&ours, result, 8), memcpy(&theirs, (const unsigned char *)&cpu1 + r->result, 8);
        if (r->bytes == 8 && ((ours >= host0 && ours < host1) || (ours >= kept0 && ours < kept1)) && theirs >= STACK && theirs < dead) n_read_addresses++;
        else what = "its result", had = ours, wanted = theirs;
    }
    if (!broke && !what) {
        complete(&after);
        for (size_t i = 0; i < after.n && !what; ++i) {
            const unsigned char *p = after.bytes + i * PAGE_BYTES;
            const uint64_t page = pages_at(i);
            if (!memcmp(p, (const void *)(uintptr_t)page, PAGE_BYTES)) continue;
            for (uint64_t o = 0; o < PAGE_BYTES; ++o) {
                uint64_t at = page + o;
                if ((at >= STACK && at < dead) || read_argument(r, at)) continue; // the frame, and what is below it; its arguments
                if (p[o] == *(const unsigned char *)(uintptr_t)at) continue;
                uint64_t ours, theirs, word = at & ~UINT64_C(7);
                memcpy(&ours, (const void *)(uintptr_t)word, 8), memcpy(&theirs, p + (word - page), 8);
                if (((ours >= host0 && ours < host1) || (ours >= kept0 && ours < kept1)) && theirs >= STACK && theirs < dead) {
                    n_read_addresses++;
                    o = word + 7 - page;
                    continue;
                }
                what = "memory", where = at, had = ours, wanted = theirs;
                break;
            }
        }
    }
    if (what && (!broke || broke == 3)) {
        // Before it is held against the function: the same again with its frames elsewhere. What
        // then differs from the first time (an address of a frame aside) is a number made of
        // such an address, which the interpreter's frames, being elsewhere again, cannot give.
        PagesImage mine;
        unsigned char result2[16] = {0};
        keep(&mine);
        pages_restore();
        // (And with the other value in what nobody keeps, which is also what the stacks kept for
        // called functions hold where nobody wrote: bytes read there through an address made of
        // a frame's place are then other bytes. A register that mattered was found above.)
        int broke2 = read_run(r, &cpu0, ~RC_POISON, 256, result2), moved = broke2 != broke;
        uint64_t a = 0, b = 0;
        memcpy(&a, result, r->bytes < 8 ? r->bytes : 8), memcpy(&b, result2, r->bytes < 8 ? r->bytes : 8);
        moved |= a != b && !(read_frame_ours(a) && read_frame_ours(b));
        complete(&mine);
        for (size_t i = 0; i < mine.n && !moved; ++i) {
            const uint64_t page = pages_at(i);
            if (!memcmp(mine.bytes + i * PAGE_BYTES, (const void *)(uintptr_t)page, PAGE_BYTES)) continue;
            for (uint64_t o = 0; o < PAGE_BYTES && !moved; o += 8) {
                if ((page + o >= STACK && page + o < dead) || read_argument(r, page + o)) continue;
                memcpy(&a, mine.bytes + i * PAGE_BYTES + o, 8), memcpy(&b, (const void *)(uintptr_t)(page + o), 8);
                moved = a != b && !(read_frame_ours(a) && read_frame_ours(b));
            }
        }
        // And the same with other bytes in what no statement gave a value.
        int unset = 0;
        if (!moved && reading_unset) {
            unsigned char result3[16] = {0};
            pages_restore();
            rc_reading_functions(reading_unset_program);
            unset = read_run(&reading_unset[ri], &cpu0, RC_POISON, 0, result3) != broke;
            rc_reading_functions(reading_program);
            memcpy(&a, result, r->bytes < 8 ? r->bytes : 8), memcpy(&b, result3, r->bytes < 8 ? r->bytes : 8);
            unset |= a != b && !(read_frame_ours(a) && read_frame_ours(b));
            complete(&mine);
            for (size_t i = 0; i < mine.n && !unset; ++i) {
                const uint64_t page = pages_at(i);
                if (!memcmp(mine.bytes + i * PAGE_BYTES, (const void *)(uintptr_t)page, PAGE_BYTES)) continue;
                for (uint64_t o = 0; o < PAGE_BYTES && !unset; o += 8) {
                    if ((page + o >= STACK && page + o < dead) || read_argument(r, page + o)) continue;
                    memcpy(&a, mine.bytes + i * PAGE_BYTES + o, 8), memcpy(&b, (const void *)(uintptr_t)(page + o), 8);
                    unset = a != b && !(read_frame_ours(a) && read_frame_ours(b));
                }
            }
        }
        free(mine.bytes);
        if (moved) broke = 2, what = NULL, read_needs = "where its frames are: an address of one is used as a number";
        if (unset) broke = 2, what = NULL, read_needs = read_unset;
    }
    if (broke == 2) {
        n_read_needs++;
        read_why[ri] = read_needs;
        size_t k = 0;
        while (k + 1 < sizeof read_needed_of / sizeof *read_needed_of && read_needed_of[k].what && read_needed_of[k].what != read_needs) k++;
        read_needed_of[k].what = read_needs, read_needed_of[k].n++;
        // (That its text names nothing of the machine is what the model says of a function; that
        // the guest read bytes nobody set is nothing a text shows.)
        if (r->alone && read_needs != read_unset) {
            n_read_refuted++;
            fprintf(stderr, "rc_guest: the reading form of %#" PRIx64 " is said to run by itself and needs %s\n", r->entry, read_needs);
        }
        if (++read_gave_up[ri] < READ_TRIES) read_times[ri]--;
        else read_times[ri] = UINT32_MAX;
    }
    if (broke != 2) read_compared[ri]++, read_differed[ri] += what != NULL;
    if (broke != 2) n_read++, n_read_functions += !read_same[ri], n_read_calling += !read_same[ri] && r->alone != 1, read_same[ri] = 1;
    if (what) {
        n_read_differ++;
        fprintf(stderr, "rc_guest: the reading form of %#" PRIx64 " called from %#" PRIx64 " differs in %s (at %#" PRIx64 ": %#" PRIx64 " against %#" PRIx64 ")\n",
                r->entry, ret, what, where, had, wanted);
    }
    // One that keeps running to its watch has shown what it does; each more costs TRIAL_SECONDS.
    if (broke == 1 && ++read_gave_up[ri] >= READ_TRIES) read_times[ri] = UINT32_MAX;
    complete(&after);
    pages_put(&after);
    pages_end();
    free(after.bytes);
    cpu = cpu1;
}

// ---- running -----------------------------------------------------------------------------------

static void entered_with(uint64_t target, uint64_t ret);
static void returned_with(uint64_t target);

static void run(uint32_t compare_runs) {
    int after_call = 1; // the entry counts as called
    for (;;) {
        uint64_t pc = cpu.rip;
        IrExit exit;
        if (pc < text0 || pc >= text1) die("the guest runs what is not its text", pc);
        if (after_call) called[pc - text0] = 1, times[pc - text0]++;
        uint32_t fi = owner ? owner[pc - text0] : 0;
        uint32_t ri = after_call && reading_of ? reading_of[pc - text0] : 0;
        read_compare = compare_runs;
        if (ri && read_times[ri - 1] < compare_runs) {
            read_times[ri - 1]++;
            read_trial(&reading[ri - 1], &exit);
        } else if (fi && !disabled[fi - 1]) {
            const RcEmitted *f = emitted[fi - 1];
            if (compared[pc - text0] < compare_runs) {
                compared[pc - text0]++;
                if (compare(f, &exit)) disabled[fi - 1] = 1;
            } else {
                RcEnv env;
                run_compiled(f, &env, WINDOW, UINT32_MAX);
                exit = env.exit;
            }
        } else {
            Block *k = block_at(pc);
            uint64_t sp = cpu.gpr[X86_RSP];
            // A call returned when the stack pointer is above where the callee was entered with it.
            while (emit_path && npending && sp > pending[npending - 1].sp_called) {
                const Pending *c = &pending[--npending];
                if (c->ret != pc) continue; // left some other way
                for (uint32_t o = 0; o + 8 <= c->kept; o += 8)
                    if (memcmp(c->above + o, (const void *)(uintptr_t)(c->sp_called + 8 + o), 8))
                        for (uint32_t at = o; at < o + 8; ++at) // by bytes: a cell beside the one written did not change
                            if (c->above[at] != *(const unsigned char *)(uintptr_t)(c->sp_called + 8 + at)) saw(&changed_above, c->from, 8 + at);
                saw(&moves, c->from | pc << 32, sp - c->sp_from);
                returned_with(c->target);
                break;
            }
            access_pc = pc;
            if (ir_interp_exec(&interp, &k->code, &cpu, &memory, &exit)) die("the interpreter failed", pc);
            if (emit_path && (exit.kind == IR_EXIT_SYSCALL || (exit.kind == IR_EXIT_JUMP && exit.hint == IR_HINT_NONE)))
                saw(&moves, pc | exit.pc << 32, cpu.gpr[X86_RSP] - sp);
            if (emit_path && exit.kind == IR_EXIT_JUMP && exit.hint == IR_HINT_CALL) {
                if (npending == pending_cap) {
                    pending_cap = pending_cap ? 2 * pending_cap : 64;
                    pending = realloc(pending, pending_cap * sizeof *pending);
                    if (!pending) _exit(125);
                }
                Pending *c = &pending[npending++];
                uint64_t entered = cpu.gpr[X86_RSP], top = STACK + STACK_SIZE;
                *c = (Pending){.from = pc, .ret = rc_block_end(&k->b), .sp_from = sp, .sp_called = entered, .target = exit.pc};
                entered_with(exit.pc, c->ret);
                if (entered >= STACK && entered + 8 < top) {
                    c->kept = top - entered - 8 < KEPT ? (uint32_t)(top - entered - 8) & ~7u : KEPT;
                    memcpy(c->above, (const void *)(uintptr_t)(entered + 8), c->kept);
                }
            }
            n_interpreted++;
            interpreted[pc - text0]++;
            if (emit_path && exit.kind == IR_EXIT_JUMP && exit.pc >= text0 && exit.pc < text1) {
                if (k->b.term.kind == IR_TERM_JUMP_IND && exit.hint != IR_HINT_RETURN)
                    saw(exit.hint == IR_HINT_CALL ? &calls : &jumps, pc, exit.pc);
                saw(&flows, pc, exit.pc | (uint64_t)exit.hint << FLOW_HINT);
            }
        }
        after_call = exit.kind == IR_EXIT_JUMP && exit.hint == IR_HINT_CALL;
        if (exit.kind == IR_EXIT_SYSCALL && emit_path) saw(&syscalls, pc, cpu.gpr[X86_RAX]);
        if (exit.kind == IR_EXIT_SYSCALL) cpu.gpr[X86_RAX] = system_call();
        else if (exit.kind != IR_EXIT_JUMP) die("the guest trapped or faulted", exit.pc);
    }
}

// The guest's data as C (DIR/alone_data.c), each segment in a section of its own, and the linker's
// options that put them at the guest's addresses (DIR/alone.flags): what the reading form as a
// program of its own needs besides its text (rc_alone.c). A segment of code is not among them.
static void alone_data(const char *dir) {
    char name[4096];
    snprintf(name, sizeof name, "%s/alone_data.c", dir);
    FILE *out = fopen(name, "w");
    snprintf(name, sizeof name, "%s/alone.flags", dir);
    FILE *flags = fopen(name, "w");
    if (!out || !flags) die("cannot write the guest's data", 0);
    fputs("// The program's data where its file puts it; none of its code.\n#include <stdint.h>\n", out);
    for (size_t i = 0; i < nloaded; ++i) {
        fprintf(out, "__attribute__((section(\"guest_%" PRIx64 "\"), used, aligned(16))) %sunsigned char data_%" PRIx64 "[%" PRIu64 "] = {", loaded[i].at,
                loaded[i].writable ? "" : "const ", loaded[i].at, loaded[i].reserved);
        for (uint64_t k = 0; k < loaded[i].size; ++k) fprintf(out, "%s%u,", k % 32 ? "" : "\n    ", loaded[i].bytes[k]);
        fputs("\n};\n", out);
        fprintf(flags, "-Wl,--section-start=guest_%" PRIx64 "=0x%" PRIx64 "\n", loaded[i].at, loaded[i].at);
    }
    fprintf(out, "const uint64_t rc_alone_entry = UINT64_C(0x%" PRIx64 "), rc_alone_headers = UINT64_C(0x%" PRIx64 "), rc_alone_nheaders = %" PRIu64 ";\n", entry,
            headers, nheaders);
    if (ferror(out) | ferror(flags) | fclose(out) | fclose(flags)) die("writing the guest's data failed", 0);
}

static void load(const char *path, int argc, char **argv) {
    FILE *elf = fopen(path, "rb");
    Elf64_Ehdr h;
    Elf64_Phdr ph[32];
    if (!elf || fread(&h, 1, sizeof h, elf) != sizeof h || h.e_phnum > 32 || h.e_type != ET_EXEC ||
        fseek(elf, (long)h.e_phoff, SEEK_SET) || fread(ph, sizeof *ph, h.e_phnum, elf) != h.e_phnum)
        die("not a fixed-address ELF executable", 0);
    uint64_t lo = UINT64_MAX, hi = 0;
    for (int i = 0; i < h.e_phnum; ++i) {
        if (ph[i].p_type != PT_LOAD) continue;
        if (ph[i].p_vaddr < lo) lo = ph[i].p_vaddr;
        if (ph[i].p_vaddr + ph[i].p_memsz > hi) hi = ph[i].p_vaddr + ph[i].p_memsz;
    }
    lo &= ~UINT64_C(4095);
    entry = h.e_entry, headers = lo + h.e_phoff, nheaders = h.e_phnum;
    hi = (hi + 4095) & ~UINT64_C(4095);
    image0 = lo, image1 = hi;
    int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, rw = PROT_READ | PROT_WRITE;
    if (mmap((void *)(uintptr_t)lo, hi - lo, rw, flags, -1, 0) != (void *)(uintptr_t)lo ||
        mmap((void *)(uintptr_t)STACK, STACK_SIZE, rw, flags, -1, 0) != (void *)(uintptr_t)STACK ||
        mmap((void *)(uintptr_t)HEAP, HEAP_SIZE, rw, flags | MAP_NORESERVE, -1, 0) != (void *)(uintptr_t)HEAP ||
        mmap((void *)(uintptr_t)MAPS, MAPS_SIZE, rw, flags | MAP_NORESERVE, -1, 0) != (void *)(uintptr_t)MAPS)
        die("the guest's addresses are taken", lo);
    for (int i = 0; i < h.e_phnum; ++i) {
        const Elf64_Phdr *p = &ph[i];
        if (p->p_type == PT_GNU_EH_FRAME) unwind_header = p->p_vaddr;
        if (p->p_type != PT_LOAD) continue;
        if (fseek(elf, (long)p->p_offset, SEEK_SET) ||
            fread((void *)(uintptr_t)p->p_vaddr, 1, p->p_filesz, elf) != p->p_filesz)
            die("the file is short", p->p_offset);
        if (!(p->p_flags & PF_X) && p->p_memsz) { // one of zeros alone has no bytes in the file
            unsigned char *bytes = malloc(p->p_filesz + 1);
            if (!bytes) die("out of memory", p->p_filesz);
            memcpy(bytes, (const void *)(uintptr_t)p->p_vaddr, p->p_filesz);
            loaded[nloaded].at = p->p_vaddr, loaded[nloaded].size = p->p_filesz,
            loaded[nloaded].reserved = p->p_memsz, loaded[nloaded].writable = (p->p_flags & PF_W) != 0, loaded[nloaded++].bytes = bytes;
        }
        if (p->p_flags & PF_X) text0 = p->p_vaddr, text1 = p->p_vaddr + p->p_memsz;
        if (p->p_flags & PF_W) data0 = p->p_vaddr, data1 = p->p_vaddr + p->p_memsz;
    }
    fclose(elf);
    if (!text1) die("no code", 0);
    size_t span = (size_t)(text1 - text0);
    blocks = calloc(span, sizeof *blocks);
    called = calloc(span, 1);
    times = calloc(span, sizeof *times);
    image0 = lo, image1 = hi;
    if (!times) die("out of memory", span);
    compared = calloc(span, sizeof *compared);
    interpreted = calloc(span, sizeof *interpreted);
    if (!blocks || !called || !compared || !interpreted) die("out of memory", span);

    // The initial stack: argc, argv, no environment, the auxiliary vector.
    uint64_t top = STACK + STACK_SIZE - 4096, strings = top + 64, args[64];
    int n = 0;
    for (int i = 0; i < argc && n < 62; ++i) {
        args[n++] = strings;
        strcpy((char *)(uintptr_t)strings, argv[i]);
        strings += strlen(argv[i]) + 1;
    }
    uint64_t *sp = (uint64_t *)(uintptr_t)((top - (uint64_t)(n + 20) * 8) & ~UINT64_C(15)), *q = sp;
    *q++ = (uint64_t)n;
    for (int i = 0; i < n; ++i) *q++ = args[i];
    *q++ = 0;
    *q++ = 0;
    uint64_t aux[] = {AT_PHDR, lo + h.e_phoff, AT_PHENT, sizeof(Elf64_Phdr), AT_PHNUM, h.e_phnum, AT_PAGESZ, 4096,
                      AT_RANDOM, top + 16,     AT_ENTRY, h.e_entry,          AT_NULL,  0};
    memcpy(q, aux, sizeof aux);
    x86_cpu_state_init(&cpu, &cpu_env);
    ir_interp_init(&interp);
    memory = (IrMemory){.limit = WINDOW, .read = no_read, .write = no_write};
    cpu.gpr[X86_RSP] = (uint64_t)(uintptr_t)sp;
    cpu.rip = h.e_entry;
}

// Writes `text` as the file `path` unless that is what the file holds. 1 when it wrote.
static int write_if_changed(const char *path, const char *text, size_t size) {
    FILE *old = fopen(path, "rb");
    if (old) {
        char *have = malloc(size + 1);
        size_t n = have ? fread(have, 1, size + 1, old) : 0;
        int same = have && n == size && !memcmp(have, text, size);
        free(have);
        fclose(old);
        if (same) return 0;
    }
    FILE *out = fopen(path, "wb");
    if (!out || fwrite(text, 1, size, out) != size || fclose(out)) die("cannot write the C", 0);
    return 1;
}

// Whether the program has what the run saw the block at `from` do: go to `to` with `hint`. A block
// may be of several functions: each that holds it must have it.
static int in_model(const RcProgram *p, uint64_t from, uint64_t to, unsigned hint) {
    int held = 0;
    if (hint == IR_HINT_RETURN) return 1; // to whoever called: no function's own edge
    for (size_t i = 0; i < p->nfuncs; ++i) {
        const RcFunc *f = p->funcs[i];
        uint32_t b = rc_func_block_index(f, from);
        if (b == UINT32_MAX) continue;
        int found = 0;
        held = 1;
        if (hint == IR_HINT_CALL) {
            for (uint32_t e = p->calls_of[i]; e < p->calls_of[i + 1] && !found; ++e)
                found = f->calls[p->calls[e].site].block == b && p->funcs[p->calls[e].callee]->entry == to;
        } else {
            const RcJump *jump = rc_func_jump(f, from);
            for (size_t k = 0; jump && jump->back && k < p->nfuncs && !found; ++k) // where a call returns to
                for (size_t c = 0; c < p->funcs[k]->ncalls && !found; ++c) found = p->funcs[k]->calls[c].ret == to;
            for (uint32_t e = f->out[b]; e < f->out[b + 1] && !found; ++e) found = f->blocks[f->edges[e].to]->pc == to;
            for (uint32_t e = p->jumps_of[i]; e < p->jumps_of[i + 1] && !found; ++e) // into another function
                found = p->jumps[e].block == b && p->funcs[p->jumps[e].callee]->entry == to;
        }
        if (!found && !f->truncated) return 0;
    }
    return held;
}

// Whether the run saw the block at `from` go on to `to`.
static int flow_seen(uint64_t from, uint64_t to) {
    const uint64_t *t = NULL;
    size_t n = seen_targets(&flows, from, &t);
    for (size_t i = 0; i < n; ++i)
        if ((t[i] & ((UINT64_C(1) << FLOW_HINT) - 1)) == to) return 1;
    return 0;
}

// RcFacts: the file's read-only bytes, and what this run saw.
static size_t fact_read(void *ctx, uint64_t addr, unsigned char *buf, size_t n) {
    (void)ctx;
    uint64_t end = data0 > image0 && data0 < image1 ? data0 : image1; // what the run may have written is not the file's
    if (addr < image0 || addr >= end) return 0;
    if (n > end - addr) n = (size_t)(end - addr);
    memcpy(buf, (const void *)(uintptr_t)addr, n);
    return n;
}

static uint64_t fact_times(void *ctx, uint64_t entry) {
    (void)ctx;
    return entry >= text0 && entry < text1 ? times[entry - text0] : 0;
}

static size_t fact_syscalls(void *ctx, uint64_t pc, const uint64_t **numbers);
// RcSource.syscall_arguments: the most arguments any system call the run made at the block reads.
static int syscall_reads(void *ctx, uint64_t number, const uint64_t *second) {
    (void)ctx;
    if (number != SYS_futex) return syscall_arity(number);
    int op = second ? (int)(*second & 127) : -1; // FUTEX_WAIT 0, FUTEX_WAKE 1: no address and number after them
    return op == 0 ? 4 : op == 1 ? 3 : op < 0 ? -1 : 6;
}
static int syscall_arguments(void *ctx, uint64_t pc) {
    const uint64_t *numbers;
    size_t n = fact_syscalls(ctx, pc, &numbers);
    int most = -1;
    for (size_t i = 0; i < n; ++i) {
        int reads = syscall_arity(numbers[i]);
        if (reads < 0) return -1;
        most = reads > most ? reads : most;
    }
    return most;
}

static size_t fact_syscalls(void *ctx, uint64_t pc, const uint64_t **numbers) {
    (void)ctx;
    return seen_targets(&syscalls, pc, numbers);
}

// What the general registers held each time the run called a function, against what the types say
// its parameters are (types.h): zero, an address of mapped memory, or neither.
typedef struct Entered {
    uint64_t target, n;
    uint64_t zero[16], mapped[16];
    uint64_t returned, result_zero, result_mapped; // what rax held when it returned
    // RcSource.depends: the calls asked, and by register the function was called with, the
    // registers that then differed as it returned (a bit each), and whether memory or how it left did.
    uint32_t asked, declined;
    uint16_t differs[16], memory_differs, leaving_differs;
} Entered;
static Entered *entered_at;
static size_t entered_n, entered_cap;

static int mapped_address(uint64_t a) {
    Region r[4];
    size_t n = regions(r);
    if (a >= image0 && a <= image1) return 1;
    for (size_t i = 0; i < n; ++i)
        if (a >= r[i].at && a - r[i].at <= r[i].size) return 1; // or one past its end
    return 0;
}

static Entered *entered_find(uint64_t target, int add) {
    if (!entered_cap) return NULL;
    for (size_t h = (size_t)(target * UINT64_C(0x9e3779b97f4a7c15) >> 40);; ++h) {
        Entered *e = &entered_at[h & (entered_cap - 1)];
        if (e->n && e->target == target) return e;
        if (!e->n) return add ? (e->target = target, entered_n++, e) : NULL;
    }
}

// ---- what a function depends on (RcSource.depends) ----------------------------------------------
//
// A call the interpreter is about to make is first made aside: from the same registers and memory
// until it returns, and once more for each register with that register alone another value, and as 0. What
// then differs (a register as it returns, memory that is not the returned function's dead stack,
// how it left) the function computed from that register: it read it and used it. Memory is
// reached through callbacks that keep every access inside the guest's own memory and log every
// store, so a call aside leaves nothing behind, whatever address the other value made.

#define ASK_CALLS 12      // calls of one function that are asked
#define ASK_FIRST 4       // of them, the first ones in a row
#define ASK_BLOCKS 4096   // blocks a call asked may run
#define ASK_LOG (1 << 16) // bytes it may store

typedef struct Stored {
    uint64_t addr;
    uint32_t size, at; // its bytes before the store: ask_old + at
} Stored;
typedef struct AskLog {
    Stored s[ASK_LOG / 8];
    unsigned char old[ASK_LOG], last[ASK_LOG]; // before each store; and after the run
    uint32_t n, bytes;
    int full;
} AskLog;
static AskLog *ask_base, *ask_other, *ask_log;
static int asking;
static uint64_t n_asked, n_ask_declined;

static int ask_inside(uint64_t addr, size_t size, int write) {
    uint64_t end = addr + size;
    if (end < addr) return 0;
    if (addr >= (write ? data0 : image0) && end <= image1) return 1;
    if (addr >= HEAP && end <= brk_top) return 1;
    if (addr >= MAPS && end <= map_top) return 1;
    return addr >= STACK && end <= STACK + STACK_SIZE;
}
static int ask_read(void *ctx, uint64_t addr, void *out, size_t size) {
    (void)ctx;
    if (!ask_inside(addr, size, 0)) return -1;
    memcpy(out, (const void *)(uintptr_t)addr, size);
    return 0;
}
static int ask_write(void *ctx, uint64_t addr, const void *in, size_t size) {
    (void)ctx;
    AskLog *l = ask_log;
    if (!ask_inside(addr, size, 1)) return -1;
    if (l->n == sizeof l->s / sizeof *l->s || size > sizeof l->old - l->bytes) return l->full = 1, -1;
    l->s[l->n++] = (Stored){addr, (uint32_t)size, l->bytes};
    memcpy(l->old + l->bytes, (const void *)(uintptr_t)addr, size);
    l->bytes += (uint32_t)size;
    memcpy((void *)(uintptr_t)addr, in, size);
    return 0;
}
static void ask_undo(const AskLog *l) {
    for (uint32_t i = l->n; i--;) memcpy((void *)(uintptr_t)l->s[i].addr, l->old + l->s[i].at, l->s[i].size);
}
static void ask_redo(const AskLog *l) {
    for (uint32_t i = 0; i < l->n; ++i) memcpy((void *)(uintptr_t)l->s[i].addr, l->last + l->s[i].at, l->s[i].size);
}
// Whether memory as the log's run left it differs, where the log stored and above `dead`, from
// memory as it is now.
static int ask_differs(const AskLog *l, uint64_t dead) {
    for (uint32_t i = 0; i < l->n; ++i) {
        const Stored *e = &l->s[i];
        if (e->addr >= STACK && e->addr + e->size <= dead) continue;
        if (memcmp((const void *)(uintptr_t)e->addr, l->last + e->at, e->size)) return 1;
    }
    return 0;
}

// Runs the call the state is at the entry of, aside, into `log`: 1 when it returned to `ret` in
// at most `budget` blocks without a system call, the state as it returned; memory is as before.
static int ask_run(AskLog *log, uint64_t ret, uint64_t sp_called, uint64_t budget) {
    int returned = 0;
    log->n = log->bytes = 0, log->full = 0;
    ask_log = log;
    while (budget--) {
        uint64_t pc = cpu.rip;
        IrExit exit;
        if (pc < text0 || pc >= text1) break;
        Block **slot = &blocks[pc - text0], *k = *slot;
        if (!k) {
            if (!(k = calloc(1, sizeof *k))) die("out of memory", pc);
            ir_block_init(&k->b, &x86_ir_guest);
            if (lift(NULL, &k->b, pc) || ir_interp_prepare(&k->code, &k->b)) { // no code: the other value led here
                ir_block_destroy(&k->b);
                free(k);
                break;
            }
            *slot = k;
        }
        if (ir_interp_exec(&interp, &k->code, &cpu, &memory, &exit)) die("the interpreter failed", pc);
        if (exit.kind != IR_EXIT_JUMP || log->full) break;
        if (cpu.gpr[X86_RSP] > sp_called) {
            returned = exit.pc == ret && cpu.gpr[X86_RSP] == sp_called + 8;
            break;
        }
    }
    for (uint32_t i = 0; i < log->n; ++i) memcpy(log->last + log->s[i].at, (const void *)(uintptr_t)log->s[i].addr, log->s[i].size);
    ask_undo(log);
    return returned;
}

// The state is at the entry of function `e`, called from a block that goes on at `ret`.
static void ask(Entered *e, uint64_t ret) {
    static const uint64_t other[] = {1, UINT64_C(0xa5a5a5a5a5a5a5a5), 0x100, ~UINT64_C(0)};
    // The first ones, and then one in twice as many each time: what comes late in a run is another case.
    if (asking || e->asked + e->declined >= ASK_CALLS || (e->n > ASK_FIRST && (e->n & (e->n - 1)))) return;
    if (!ask_base && (!(ask_base = malloc(sizeof *ask_base)) || !(ask_other = malloc(sizeof *ask_other)))) die("out of memory", 0);
    const X86CpuState cpu0 = cpu;
    const IrMemory memory0 = memory;
    uint64_t sp_called = cpu.gpr[X86_RSP], dead = sp_called + 8;
    asking = 1;
    memory.limit = 0, memory.read = ask_read, memory.write = ask_write;
    if (!ask_run(ask_base, ret, sp_called, ASK_BLOCKS)) {
        e->declined++, n_ask_declined++;
    } else {
        const X86CpuState base = cpu;
        uint64_t other_bits = other[e->asked++ % (sizeof other / sizeof *other)];
        n_asked++;
        for (int k = 0; k < 2 * 16; ++k) {
            // Once as another value, and once as 0, which is all a check of whether there is one sees.
            const int r = k / 2;
            const uint64_t which = k % 2 ? cpu0.gpr[r] : other_bits;
            if (r == X86_RSP || !which) continue;
            cpu = cpu0;
            cpu.gpr[r] ^= which;
            if (!ask_run(ask_other, ret, sp_called, 4 * ASK_BLOCKS)) {
                e->leaving_differs |= (uint16_t)(1u << r);
                continue;
            }
            for (int g = 0; g < 16; ++g) {
                // The bits of the register itself that come back as they went in, either way, were
                // kept, not used: all of it when the function saves it, the rest of it when the
                // function writes a part (a byte of a scratch register).
                uint64_t differ = cpu.gpr[g] ^ base.gpr[g];
                if (g == r) differ &= (base.gpr[g] ^ cpu0.gpr[g]) | (cpu.gpr[g] ^ cpu0.gpr[g] ^ which);
                if (differ) e->differs[r] |= (uint16_t)(1u << g);
            }
            // Memory as the one run left it against the other's, where either stored.
            ask_redo(ask_base);
            int differs = ask_differs(ask_other, dead);
            ask_undo(ask_base);
            ask_redo(ask_other);
            differs |= ask_differs(ask_base, dead);
            ask_undo(ask_other);
            if (differs) e->memory_differs |= (uint16_t)(1u << r);
        }
    }
    memory = memory0;
    cpu = cpu0;
    asking = 0;
}

// RcSource.depends.
static int depends(void *ctx, uint64_t entry, uint32_t offset, uint32_t on) {
    (void)ctx;
    const Entered *e = entered_find(entry, 0);
    size_t gpr = offsetof(__typeof__(cpu), gpr);
    if (!e) return 0;
    if (on == RC_ON_CALLS) return (int)e->asked;
    if (offset < gpr || offset >= gpr + 16 * 8 || offset % 8) return 0;
    size_t r = (offset - gpr) / 8;
    if (on == RC_ON_MEMORY) return e->memory_differs >> r & 1;
    if (on == RC_ON_LEAVING) return e->leaving_differs >> r & 1;
    if (on < gpr || on >= gpr + 16 * 8 || on % 8) return 0;
    return e->differs[r] >> ((on - gpr) / 8) & 1;
}

static void entered_with(uint64_t target, uint64_t ret) {
    if (!emit_path) return;
    if (2 * (entered_n + 1) > entered_cap) {
        size_t old = entered_cap;
        Entered *was = entered_at;
        entered_cap = old ? 2 * old : 1024, entered_n = 0;
        entered_at = calloc(entered_cap, sizeof *entered_at);
        if (!entered_at) die("out of memory", 0);
        for (size_t i = 0; i < old; ++i)
            if (was[i].n) *entered_find(was[i].target, 1) = was[i];
        free(was);
    }
    Entered *e = entered_find(target, 1);
    e->n++;
    for (int r = 0; r < 16; ++r) e->zero[r] += !cpu.gpr[r], e->mapped[r] += cpu.gpr[r] && mapped_address(cpu.gpr[r]);
    if (target >= text0 && target < text1) ask(e, ret);
}

static void returned_with(uint64_t target) {
    Entered *e = entered_find(target, 0);
    if (!e) return;
    e->returned++, e->result_zero += !cpu.gpr[X86_RAX], e->result_mapped += cpu.gpr[X86_RAX] && mapped_address(cpu.gpr[X86_RAX]);
}

// RcEmitC.helper_text: an SSE instruction by its mnemonic (with the q of a 64-bit integer operand,
// and its immediate, which decides what it does), on two registers that are not XMM0, which some
// use besides. Not one on MMX registers, nor a VEX form.
static int helper_text(const IrHelper *h, uint64_t a, uint64_t b, uint64_t c, RcHelperText *t) {
    if (h != &x86_sse_helper || a & (X86_SSE_MMX | X86_SSE_VEX | X86_SSE_HIGH) || (a & 0xffff) >= X86_SSE_OP_COUNT) return 0;
    const char *name = x86_sse_op_name((X86SseOp)(a & 0xffff));
    size_t n = 0;
    for (; name[n] && n + 8 < sizeof t->name; ++n) t->name[n] = (char)(name[n] >= 'A' && name[n] <= 'Z' ? name[n] + ('a' - 'A') : name[n]);
    if (name[n]) return 0;
    // (INSERTPS alone does something else with a source from memory.)
    int memory = (a & X86_SSE_MEMORY) && (a & 0xffff) == X86_SSE_INSERTPS;
    snprintf(t->name + n, sizeof t->name - n, "%s%s", a & X86_SSE_W ? "q" : "", memory ? "m" : "");
    n = strlen(t->name);
    if (c) snprintf(t->name + n, sizeof t->name - n, "_%x", (unsigned)c & 0xff);
    t->into = X86_SLOT_XMM((a >> X86_SSE_DST_SHIFT) & X86_SSE_DST_MASK), t->from = (uint32_t)b;
    t->at_into = X86_SLOT_XMM(1), t->at_from = X86_SLOT_XMM(2);
    t->a = (a & ~((uint64_t)X86_SSE_DST_MASK << X86_SSE_DST_SHIFT)) | UINT64_C(1) << X86_SSE_DST_SHIFT;
    t->b = t->at_from, t->c = c;
    return 1;
}

// RcSource.not_address.
static int not_address(void *ctx, uint64_t entry, uint32_t offset, int result) {
    (void)ctx;
    const Entered *e = entered_find(entry, 0);
    size_t gpr = offsetof(__typeof__(cpu), gpr);
    if (!e || offset < gpr || offset >= gpr + 16 * 8) return 0;
    size_t r = (offset - gpr) / 8;
    return result ? r == X86_RAX && e->result_zero + e->result_mapped < e->returned : e->zero[r] + e->mapped[r] < e->n;
}

static int by_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static size_t loaded_read(void *ctx, uint64_t addr, unsigned char *buf, size_t n) {
    (void)ctx;
    for (size_t i = 0; i < nloaded; ++i) {
        if (addr < loaded[i].at || addr - loaded[i].at >= loaded[i].size) continue;
        uint64_t o = addr - loaded[i].at;
        if (n > loaded[i].size - o) n = (size_t)(loaded[i].size - o);
        memcpy(buf, loaded[i].bytes + o, n);
        return n;
    }
    return 0;
}

// The functions of the program: those the run called, and those its code, its data and its own
// tables show (entries.h).
static RcEntries found;
static uint8_t fact_found(void *ctx, uint64_t entry) {
    (void)ctx;
    return rc_entries_how(&found, entry);
}
static int fact_guessed(void *ctx, uint64_t entry) {
    uint8_t how = fact_found(ctx, entry);
    return how && RC_FOUND_GUESS(how);
}
static void find_functions(const RcSource *source, const uint64_t *ran, size_t nran) {
    const RcRange code = {text0, text1};
    RcRange data[32], *extents = NULL;
    size_t nextents = 0;
    for (size_t i = 0; i < nloaded; ++i) {
        data[i] = (RcRange){loaded[i].at, loaded[i].at + loaded[i].size};
        if (unwind_header >= data[i].from && unwind_header < data[i].to &&
            rc_unwind_extents(loaded[i].bytes, loaded[i].size, loaded[i].at, unwind_header, &extents, &nextents))
            die("out of memory", 0);
    }
    const RcWhere where = {.code = &code, .ncode = 1, .data = data, .ndata = nloaded, .read = loaded_read, .extents = extents, .nextents = nextents};
    if (rc_entries_find(&found, &x86_ir_guest, source, &where, ran, nran, 4096)) die("out of memory", 0);
    free(extents);
    size_t by[7] = {0};
    for (size_t i = 0; i < found.n; ++i)
        for (int k = 0; k < 7; ++k)
            if (found.at[i].how >> k & 1) {
                by[k]++;
                break;
            }
    fprintf(stderr,
            "rc_guest: found %zu functions in %u rounds: %zu a run called, %zu more the unwind table says (of its %zu), %zu more a call, %zu"
            " more a jump of another; guessed: %zu by their address in the code, %zu in the data, %zu because a guess calls them\n",
            found.n, found.rounds, by[0], by[1], nextents, by[2], by[3], by[4], by[5], by[6]);
}

static void emit_functions(const char *dir) {
    const RcRange image = {image0, image1};
    RcSource source = {.lift = lift, .jump_targets = jump_targets, .call_targets = call_targets, .constant = fact_read, .image = &image, .images = 1};
    RcProgram p;
    size_t written = 0, changed = 0, refused = 0, nblocks = 0, nentries = 0, outside = 0, nflows = 0, upward = 0, largest = 0;
    char name[4096];
    uint64_t *entries = malloc((size_t)(text1 - text0) * sizeof *entries);
    if (!entries) die("out of memory", 0);
    for (uint64_t pc = text0; pc < text1; ++pc)
        if (called[pc - text0]) entries[nentries++] = pc;
    find_functions(&source, entries, nentries);
    source.guessed = fact_guessed;
    free(entries);
    entries = malloc((found.n + 1) * sizeof *entries);
    if (!entries) die("out of memory", 0);
    for (size_t i = 0; i < found.n; ++i) entries[i] = found.at[i].at;
    if (rc_program_build(&p, &x86_ir_guest, entries, found.n, &source, 1u << 20, 4096)) die("out of memory", 0);
    free(entries);

    // The program against the run: every step the run took is in it, and its components are in order.
    for (size_t i = 0; i < flows.n; ++i)
        for (size_t k = 0; k < flows.at[i].n; ++k, ++nflows) {
            uint64_t to = flows.at[i].to[k] & ((UINT64_C(1) << FLOW_HINT) - 1);
            unsigned hint = (unsigned)(flows.at[i].to[k] >> FLOW_HINT);
            if (in_model(&p, flows.at[i].from, to, hint)) continue;
            if (outside++ < 5) fprintf(stderr, "rc_guest: %#" PRIx64 " went to %#" PRIx64 " (hint %u): not in the program\n",
                                       flows.at[i].from, to, hint);
        }
    // The other way: what of the program the run did not go through, which no comparison touched.
    size_t edges = 0, edges_run = 0, funcs_run = 0;
    for (size_t i = 0; i < p.nfuncs; ++i) {
        const RcFunc *f = p.funcs[i];
        funcs_run += called[f->entry - text0];
        for (size_t e = 0; e < f->nedges; ++e, ++edges) {
            const RcEdge *d = &f->edges[e];
            // After a call or a system call the guest goes on from the callee: the run has no step
            // from this block to there. It went through the edge if it went through its end.
            edges_run += d->kind == RC_EDGE_AFTER_CALL || d->kind == RC_EDGE_AFTER_SYSCALL
                             ? seen_find(&flows, f->blocks[d->to]->pc) < flows.n &&
                                   flows.at[seen_find(&flows, f->blocks[d->to]->pc)].from == f->blocks[d->to]->pc
                             : flow_seen(f->blocks[d->from]->pc, f->blocks[d->to]->pc);
        }
    }
    for (size_t e = 0; e < p.ncalls; ++e) upward += p.scc[p.calls[e].callee] > p.scc[p.calls[e].caller];
    uint32_t *size = calloc(p.nsccs ? p.nsccs : 1, sizeof *size);
    if (!size) die("out of memory", 0);
    for (size_t i = 0; i < p.nfuncs; ++i)
        if (++size[p.scc[i]] > largest) largest = size[p.scc[i]];
    free(size);

    // The program's values (recompiler/values.h): how many writes of registers and flags nothing
    // needs when every leave shows everything, and when a failed access does not show the flags
    // and a call or a return shows them only where the other side reads them.
    size_t puts = 0, dead_strict = 0, dead = 0, phis = 0, entry_flags = 0, return_shows = 0, sites = 0, sites_show = 0;
    RcValues values;
    if (rc_values_build(&values, &p, 0)) die("out of memory", 0);
    for (size_t i = 0; i < p.nfuncs; ++i) {
        RcFuncValues *fv = &values.funcs[i];
        size_t a, b, c;
        rc_ssa_count(&fv->ssa, &a, &b, &c);
        puts += a, dead += b, phis += c;
        entry_flags += fv->entry_flags, return_shows += fv->return_shows, sites += p.funcs[i]->ncalls;
        for (size_t k = 0; k < p.funcs[i]->ncalls; ++k) sites_show += fv->call_shows[k];
    }
    snprintf(name, sizeof name, "%s/values.txt", dir);
    FILE *vtext = fopen(name, "w");
    if (!vtext) die("cannot write the values", 0);
    rc_values_print(&values, vtext);
    if (fclose(vtext)) die("cannot write the values", 0);
    for (size_t i = 0; i < p.nfuncs; ++i) { // the same with every leave showing everything, to compare
        RcFuncValues *fv = &values.funcs[i];
        RcSees sees = {values.flags_at_fault, fv->return_shows, fv->call_shows};
        size_t a, b, c;
        if (rc_ssa_live(&fv->ssa, NULL)) die("out of memory", 0);
        rc_ssa_count(&fv->ssa, &a, &b, &c);
        dead_strict += b;
        if (rc_ssa_live(&fv->ssa, &sees)) die("out of memory", 0); // and back, for the C
    }
    fprintf(stderr,
            "rc_guest: values: %zu writes of registers and flags, %zu not needed (%zu when every leave shows the flags), %zu"
            " PHIs; %u rounds: %zu of %zu functions read flags as entered, %zu of %zu calls and the returns of %zu functions"
            " show the flags\n",
            puts, dead, dead_strict, phis, values.rounds, entry_flags, p.nfuncs, sites_show, sites, return_shows);

    snprintf(name, sizeof name, "%s/program.txt", dir);
    FILE *text = fopen(name, "w");
    if (!text) die("cannot write the program", 0);
    RcFacts facts = {NULL, fact_read, fact_times, fact_syscalls, fact_found};
    rc_program_print(&p, &facts, text);
    if (fclose(text)) die("cannot write the program", 0);

    snprintf(name, sizeof name, "%s/functions.txt", dir);
    FILE *list = fopen(name, "w");
    if (!list) die("cannot write the list of functions", 0);
    RcStack stack;
    if (rc_stack_build(&stack, &values, &(RcSource){.depends = depends, .syscall_arguments = syscall_arguments, .syscall_reads = syscall_reads})) die("out of memory", 0);
    {   // What the run says of the signatures (stack.h): the calls asked, and what they saw used.
        size_t asked = 0, takes = 0, confirmed = 0, by_run = 0, maybe = 0;
        for (size_t i = 0; i < p.nfuncs; ++i) {
            const RcFuncStack *st = &stack.funcs[i];
            if (!st->probed) continue;
            asked++;
            for (int r = 0; r < 16; ++r) {
                size_t o = offsetof(__typeof__(cpu), gpr) / 8 + (size_t)r;
                int t = st->takes[o / 64] >> o % 64 & 1, seen = st->seen[o / 64] >> o % 64 & 1, alone = st->by_run[o / 64] >> o % 64 & 1;
                if (r == X86_RSP) continue;
                takes += t && !alone, confirmed += t && !alone && seen, by_run += alone;
                maybe += !t && (st->maybe[o / 64] >> o % 64 & 1);
            }
        }
        fprintf(stderr,
                "rc_guest: signatures: %zu of %zu functions were asked what they depend on (%" PRIu64 " calls made aside, %" PRIu64
                " more did not end there); of the %zu registers the code says they take the run saw %zu used; %zu more are taken on the"
                " run's word alone; %zu they may use it did not see used\n",
                asked, p.nfuncs, n_asked, n_ask_declined, takes, confirmed, by_run, maybe);
    }
    RcFrames frames;
    if (rc_frames_build(&frames, &stack)) die("out of memory", 0);
    RcTypes types;
    if (rc_types_build(&types, &stack, &(RcSource){.not_address = not_address})) die("out of memory", 0);
    RcRecords records;
    if (rc_records_build(&records, &stack)) die("out of memory", 0);
    RcGlobals globals;
    if (rc_globals_build(&globals, &p)) die("out of memory", 0);
    for (size_t i = 0; i < p.nfuncs; ++i) {
        const RcFunc *f = p.funcs[i];
        RcEmitC e;
        char why[128], *c = NULL;
        size_t size_c = 0;
        FILE *out = open_memstream(&c, &size_c);
        if (!out) die("out of memory", 0);
        rc_emit_c_begin(&e, out, emit_level);
        int no = rc_emit_c_function(&e, f, &values.funcs[i], &stack, &frames, why, sizeof why);
        if (rc_emit_c_end(&e) || fclose(out)) die("writing the C failed", f->entry);
        if (no) {
            fprintf(stderr, "rc_guest: %#" PRIx64 " not written: %s\n", f->entry, why);
            refused++;
        } else {
            snprintf(name, sizeof name, "%s/f_%" PRIx64 ".c", dir, f->entry);
            changed += (size_t)write_if_changed(name, c, size_c);
            fprintf(list, "f_%" PRIx64 "\n", f->entry);
            written++;
            nblocks += f->nblocks;
        }
        free(c);
    }
    // The reading form of the same (emit_c.h): one file, not run.
    if (emit_level >= RC_LEVEL_FRAME) {
        RcEmitC e;
        char why[128];
        size_t read = 0;
        uint8_t *written = calloc(p.nfuncs ? p.nfuncs : 1, 1);
        if (!written) die("out of memory", 0);
        snprintf(name, sizeof name, "%s/reading.c", dir);
        FILE *out = fopen(name, "w");
        if (!out) die("cannot write the reading form", 0);
        rc_emit_c_begin(&e, out, emit_level);
        e.helper_text = helper_text;
        rc_emit_c_reading_begin(&e, &stack, &types, &records, &globals);
        for (size_t i = 0; i < p.nfuncs; ++i) {
            if (!rc_emit_c_function(&e, p.funcs[i], &values.funcs[i], &stack, &frames, why, sizeof why)) read++, written[i] = (uint8_t)(1 | e.names);
            else fprintf(out, "// %" PRIx64 " is not written: %s\n\n", p.funcs[i]->entry, why);
        }
        size_t framed = e.framed;
        if (rc_emit_c_end(&e) || fclose(out)) die("writing the reading form failed", 0);
        fprintf(stderr, "rc_guest: reading form: %zu of %zu functions, %zu of them without a stack pointer\n", read, p.nfuncs, framed);
        // To run its functions by themselves (the `read` mode): each called from a state, and
        // where the variables at constant addresses are.
        snprintf(name, sizeof name, "%s/reading_run.c", dir);
        if (!(out = fopen(name, "w"))) die("cannot write the reading form's calls", 0);
        rc_emit_c_reading_run(out, &stack, &types, &records, written, "reading.c");
        if (ferror(out) | fclose(out)) die("writing the reading form's calls failed", 0);
        snprintf(name, sizeof name, "%s/reading.ld", dir);
        if (!(out = fopen(name, "w"))) die("cannot write the reading form's addresses", 0);
        rc_globals_place(&globals, out);
        if (ferror(out) | fclose(out)) die("writing the reading form's addresses failed", 0);
        alone_data(dir);
        free(written);
    }
    if (fclose(list)) die("cannot write the list of functions", 0);
    fprintf(stderr,
            "rc_guest: program: %zu functions (%zu called in the run), %zu calls, %" PRIu32 " components (largest %zu, %zu calls"
            " upward); %zu steps of the run, %zu outside it; the run went through %zu of %zu functions and %zu of %zu edges;"
            " %zu callees did not lift\n",
            p.nfuncs, nentries, p.ncalls, p.nsccs, largest, upward, nflows, outside, funcs_run, p.nfuncs, edges_run, edges,
            p.refused);
    fprintf(stderr, "rc_guest: %zu functions written (%zu blocks; %zu files changed), %zu not\n", written, nblocks, changed,
            refused);
    if (outside || upward) emit_failed = 1;
    // Where the stack pointer is (recompiler/stack.h), and whether the run agrees: wherever two
    // blocks of one function that ran one after the other both start with it known, it moved
    // between them by what the analysis says.
    size_t returns_known = 0, returns_not = 0, blocks_known = 0, blocks_all = 0, at_frame = 0, accesses = 0, guessed = 0;
    size_t checked = 0, wrong = 0;
    for (size_t i = 0; i < p.nfuncs; ++i) {
        const RcFunc *f = p.funcs[i];
        const RcFuncStack *st = &stack.funcs[i];
        const RcSsa *ssa = &values.funcs[i].ssa;
        returns_known += st->returns.kind == RC_SP_PLUS, returns_not += st->returns.kind == RC_SP_NOT, guessed += st->guessed;
        for (size_t b = 0; b < f->nblocks; ++b) {
            blocks_all++, blocks_known += st->in[b].kind == RC_SP_PLUS;
            for (uint32_t k = 0; k < f->blocks[b]->nops; ++k) {
                const IrOp *op = &f->blocks[b]->ops[k];
                if (op->op != IR_LOAD && op->op != IR_STORE && op->op != IR_ATOMIC_RMW && op->op != IR_CMPXCHG) continue;
                accesses++, at_frame += op->a != IR_NONE && rc_sp_frame(&stack, st->of[ssa->base[b] + op->a]);
            }
        }
        for (size_t m = 0; m < moves.n; ++m) {
            uint32_t from = rc_func_block_index(f, moves.at[m].from & UINT32_MAX), to = rc_func_block_index(f, moves.at[m].from >> 32);
            if (from == UINT32_MAX || to == UINT32_MAX || st->in[from].kind != RC_SP_PLUS || st->in[to].kind != RC_SP_PLUS) continue;
            for (size_t k = 0; k < moves.at[m].n; ++k, ++checked) {
                if ((int64_t)moves.at[m].to[k] == st->in[to].plus - st->in[from].plus) continue;
                if (wrong++ < 5)
                    fprintf(stderr, "rc_guest: in %#" PRIx64 " the stack pointer moved by %" PRId64 " from %#" PRIx64 " to %#" PRIx64
                                    ", not by %" PRId64 "\n",
                            f->entry, (int64_t)moves.at[m].to[k], f->blocks[from]->pc, f->blocks[to]->pc,
                            st->in[to].plus - st->in[from].plus);
            }
        }
    }
    fprintf(stderr,
            "rc_guest: stack: %zu of %zu functions return with the stack pointer moved by a known distance (%zu by none, of an"
            " unknown callee taken to be %s%" PRId64 "); it is known where %zu of %zu blocks start; %zu of %zu memory accesses"
            " are at a known place of the frame; after %zu calls it is a guess; %zu moves of the run checked, %zu differ\n",
            returns_known, p.nfuncs, returns_not, stack.guess.kind == RC_SP_PLUS ? "" : "unknown: ", stack.guess.plus, blocks_known,
            blocks_all, at_frame, accesses, guessed, checked, wrong);
    // The frames (recompiler/frame.h), and whether the run agrees: no call changed a cell of its
    // caller's frame that the analysis says nobody else can see.
    size_t variables = 0, with_variables = 0, local_variables = 0, locals = 0;
    size_t whole = 0, quiet = 0, cells = 0, private = 0, saved = 0, saved_private = 0, reachable = 0, passed = 0, held = 0, changed_private = 0;
    for (size_t i = 0; i < p.nfuncs; ++i) {
        const RcFunc *f = p.funcs[i];
        const RcFrame *fr = &frames.funcs[i];
        const RcFuncStack *st = &stack.funcs[i];
        whole += fr->whole, quiet += fr->whole && !fr->escapes;
        int any_variable = 0;
        for (size_t k = 0; k < fr->ncells; ++k) {
            const RcCell *c = &fr->cells[k];
            if (c->kind == RC_CELL_ARGUMENT) continue;
            cells++, private += (size_t)rc_cell_private(fr, c), reachable += c->reachable, passed += c->passed || c->maybe_passed;
            saved += c->kind == RC_CELL_SAVED, saved_private += c->kind == RC_CELL_SAVED && rc_cell_private(fr, c);
            variables += c->variable && c->kind == RC_CELL_SAVED, any_variable |= c->variable;
            local_variables += c->variable && c->kind == RC_CELL_LOCAL, locals += c->kind == RC_CELL_LOCAL;
        }
        with_variables += (size_t)any_variable;
        for (size_t m = 0; m < moves.n; ++m) { // the calls that returned: what they could have changed
            uint32_t from = rc_func_block_index(f, moves.at[m].from & UINT32_MAX);
            if (from == UINT32_MAX || f->blocks[from]->term.hint != IR_HINT_CALL || st->end[from].kind != RC_SP_PLUS) continue;
            if (rc_func_block_index(f, moves.at[m].from >> 32) == UINT32_MAX) continue;
            for (size_t k = 0; k < fr->ncells; ++k)
                held += rc_cell_private(fr, &fr->cells[k]) && fr->cells[k].at >= st->end[from].plus + 8 &&
                        fr->cells[k].at < st->end[from].plus + 8 + KEPT;
        }
        for (size_t m = 0; m < changed_above.n; ++m) {
            uint32_t from = rc_func_block_index(f, changed_above.at[m].from);
            if (from == UINT32_MAX || st->end[from].kind != RC_SP_PLUS) continue;
            for (size_t k = 0; k < changed_above.at[m].n; ++k) {
                int64_t at = st->end[from].plus + (int64_t)changed_above.at[m].to[k];
                if (!rc_frame_private(&frames, i, at)) continue;
                if (!changed_private++)
                    fprintf(stderr, "rc_guest: frame: in %#" PRIx64 " the call of %#" PRIx64 " changed the private cell at %+" PRId64 "\n",
                            f->entry, f->blocks[from]->pc, at);
            }
        }
    }
    fprintf(stderr,
            "rc_guest: frame: %zu of %zu functions have their frame known whole, %zu of them with no address of it leaving; of"
            " %zu cells %zu are private (%zu reachable through an address that left, %zu passed or maybe passed to a callee);"
            " %zu of %zu saved registers are private, %zu of them and %zu of %zu locals, in %zu functions, may be variables; over the calls of the run"
            " %zu private cells were held, %zu changed\n",
            whole, p.nfuncs, quiet, cells, private, reachable, passed, saved_private, saved, variables, local_variables, locals,
            with_variables, held,
            changed_private);
    // The frames' objects (frame.h), and whether the run agrees: no access reaches across the end
    // of the object it starts in, and a callee reaches only what an address that left leads to or
    // what it was passed.
    size_t in_made = 0, off_made = 0; // accesses of records and arrays: a field or an element, or not
    size_t reach_all = 0, reach_callee = 0, reach_across = 0, reach_unled = 0, reach_nowhere = 0, reach_shared = 0, leaving = 0, leaving_reached = 0;
    size_t all_blocks = 0, nobjects = 0;
    for (size_t i = 0; i < p.nfuncs; ++i) all_blocks += p.funcs[i]->nblocks, nobjects += frames.funcs[i].nobjects;
    uint64_t *where = malloc((all_blocks ? all_blocks : 1) * sizeof *where); // (block's pc, function), sorted
    uint8_t *object_reached = calloc(nobjects ? nobjects : 1, 1);
    size_t *object_base = malloc((p.nfuncs ? p.nfuncs : 1) * sizeof *object_base);
    if (!where || !object_reached || !object_base) die("out of memory", 0);
    for (size_t i = 0, n = 0, o = 0; i < p.nfuncs; o += frames.funcs[i++].nobjects) {
        object_base[i] = o;
        for (size_t k = 0; k < p.funcs[i]->nblocks; ++k) where[n++] = p.funcs[i]->blocks[k]->pc << 32 | i;
    }
    qsort(where, all_blocks, sizeof *where, by_u64);
    for (size_t r = 0; r < reached_cap; ++r) {
        if (!reached[r].place) continue;
        uint64_t pc = reached[r].code & UINT32_MAX, target = reached[r].code >> 32;
        int64_t plus = (int64_t)(reached[r].place >> 1 & UINT32_MAX) - REACH_PLUS_BIAS;
        unsigned bytes = (unsigned)(reached[r].place >> 40 & REACH_BYTES_MOST);
        int callee = (int)(reached[r].place >> 48 & 1);
        size_t lo = 0, hi = all_blocks;
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            if (where[mid] >> 32 < pc) lo = mid + 1;
            else hi = mid;
        }
        // Whose frame: the function the frame's call entered, when the block is its; else the one
        // function the block belongs to (it was jumped to from the one called); else nobody's.
        size_t fi = SIZE_MAX, owners = 0;
        uint32_t entered = rc_program_func(&p, target);
        for (size_t k = lo; k < all_blocks && where[k] >> 32 == pc; ++k) owners++, fi = entered != RC_NO_FUNC && (where[k] & UINT32_MAX) == entered ? entered : fi;
        if (fi == SIZE_MAX && owners == 1) fi = where[lo] & UINT32_MAX;
        if (fi == SIZE_MAX || (fi != entered && owners != 1)) {
            reach_shared += owners > 1;
            continue;
        }
        const RcFrame *fr = &frames.funcs[fi];
        if (!fr->whole || plus >= 0 || bytes == REACH_BYTES_MOST) continue; // the return address; a frame not known
        const RcObject *o = rc_frame_object(&frames, fi, plus);
        const RcCell *c = NULL;
        for (size_t k = 0; k < fr->ncells && !c; ++k)
            if (fr->cells[k].at <= plus && plus < fr->cells[k].at + (int64_t)fr->cells[k].bytes) c = &fr->cells[k];
        reach_all++, reach_callee += (size_t)callee;
        const char *wrong = NULL;
        if (o && (o->record || o->element > 1)) {
            const RcCell *field = o->record ? rc_frame_cell(&frames, fi, plus) : NULL;
            int fits = o->record ? field && field->bytes == bytes : (plus - o->at) % o->element == 0 && bytes == o->element;
            in_made += fits, off_made += !fits;
        }
        if (o && plus + (int64_t)bytes > o->at + (int64_t)o->bytes) wrong = "reaches across the end of its object", reach_across++;
        else if (!o && !c) wrong = "is at no known place", reach_nowhere++;
        else if (callee && !(o && o->leaves) && !(c && (c->passed || c->maybe_passed || c->reachable)))
            wrong = "is a callee's where no address led", reach_unled++;
        if (wrong && reach_across + reach_nowhere + reach_unled <= 5)
            fprintf(stderr, "rc_guest: objects: in %#" PRIx64 " (block %#" PRIx64 ") an access of %u bytes at %+" PRId64 " %s\n",
                    p.funcs[fi]->entry, pc, bytes, plus, wrong);
        if (o && callee) object_reached[object_base[fi] + (size_t)(o - fr->objects)] = 1;
    }
    for (size_t i = 0; i < p.nfuncs; ++i)
        for (size_t k = 0; k < frames.funcs[i].nobjects; ++k)
            leaving += frames.funcs[i].objects[k].leaves, leaving_reached += frames.funcs[i].objects[k].leaves && object_reached[object_base[i] + k];
    fprintf(stderr,
            "rc_guest: objects: %zu accesses of known frames in the run (%zu by callees) against %zu objects: %zu reach across the end of"
            " their object, %zu by a callee where no address led, %zu at no known place; callees reached %zu of the %zu objects whose"
            " address leaves; %zu in code of several functions were left out\n",
            reach_all, reach_callee, nobjects, reach_across, reach_unled, reach_nowhere, leaving_reached, leaving, reach_shared);
    {
        size_t records = 0, arrays = 0, bytes_arrays = 0, all = 0;
        for (size_t i = 0; i < p.nfuncs; ++i)
            for (size_t k = 0; k < frames.funcs[i].nobjects; ++k) {
                const RcObject *o = &frames.funcs[i].objects[k];
                all++, records += o->record, arrays += o->element > 1, bytes_arrays += o->element == 1;
            }
        fprintf(stderr,
                "rc_guest: objects: of %zu, %zu are records, %zu arrays of elements of 2, 4 or 8 bytes and %zu of bytes; the run's accesses of records "
                "and arrays: %zu a field or an element, %zu something else\n",
                all, records, arrays, bytes_arrays, in_made, off_made);
    }
    free(where), free(object_reached), free(object_base);
    {
        snprintf(name, sizeof name, "%s/records.txt", dir);
        FILE *rtext = fopen(name, "w");
        if (!rtext) die("cannot write the records", 0);
        rc_records_print(&records, rtext);
        if (fclose(rtext)) die("cannot write the records", 0);
        size_t some = 0, mixed = 0, most = 0;
        for (size_t x = 0; x < records.nrecords; ++x) {
            some += records.records[x].nfields >= 2, mixed += records.records[x].mixed;
            most = records.records[x].nfields > most ? records.records[x].nfields : most;
        }
        fprintf(stderr, "rc_guest: records: %zu loads and stores through a value plus a constant, %zu of them in the %zu records of two or "
                        "more fields (%zu with fields that overlap; the most fields: %zu); %zu records in all\n",
                records.accesses, records.placed, some, mixed, most, records.nrecords);
    }
    snprintf(name, sizeof name, "%s/types.txt", dir);
    FILE *ttext = fopen(name, "w");
    if (!ttext) die("cannot write the types", 0);
    rc_types_print(&types, ttext);
    if (fclose(ttext)) die("cannot write the types", 0);
    {
        size_t params = 0, addresses = 0, narrow = 0, is_signed = 0, unread = 0, results = 0, result_addresses = 0, result_narrow = 0;
        size_t seen = 0, seen_zero = 0, seen_mapped = 0, missed = 0, refuted = 0, result_refuted = 0, result_seen = 0, result_fine = 0;
        size_t gpr = offsetof(__typeof__(cpu), gpr);
        for (size_t i = 0; i < p.nfuncs; ++i) {
            const Entered *e = entered_find(p.funcs[i]->entry, 0);
            for (uint32_t o = 0; o / 8 < types.nreg; o += 8) {
                if (!rc_stack_bit(stack.funcs[i].takes, o) || o < gpr || o >= gpr + 16 * 8) continue;
                RcType ty = rc_types_takes(&types, i, o);
                size_t r = (o - gpr) / 8;
                refuted += types.funcs[i].never[o / 8] == 2;
                params++, addresses += ty.address, narrow += ty.bits && ty.bits < 64, is_signed += ty.is_signed, unread += !ty.bits;
                if (!e) continue;
                if (ty.address) seen += e->n, seen_zero += e->zero[r], seen_mapped += e->mapped[r];
                else if (ty.bits == 64 && e->mapped[r] == e->n) missed++;
            }
            if (types.result != UINT32_MAX && rc_stack_bit(stack.funcs[i].gives, types.result)) {
                RcType ty = rc_types_gives(&types, i);
                results++, result_addresses += ty.address, result_narrow += ty.bits && ty.bits < 64, result_refuted += types.funcs[i].gives_never == 2;
                if (e && ty.address) result_seen += e->returned, result_fine += e->result_zero + e->result_mapped;
            }
        }
        fprintf(stderr,
                "rc_guest: types: %zu of %zu parameters in general registers are addresses, %zu are read in fewer than 64 bits (%zu with their sign), %zu "
                "not at all; %zu of %zu results are addresses, %zu are read in fewer than 64 bits; in the run the parameters said to be addresses held "
                "%zu values: %zu zero, %zu an address of mapped memory, %zu neither, and the results %zu: %zu neither; %zu parameters and %zu results the "
                "code uses as addresses are not called so: the run saw them hold none; %zu parameters of 64 bits not said to be addresses held one "
                "every time\n",
                addresses, params, narrow, is_signed, unread, result_addresses, results, result_narrow, seen, seen_zero, seen_mapped,
                seen - seen_zero - seen_mapped, result_seen, result_seen - result_fine, refuted, result_refuted, missed);
    }
    rc_globals_destroy(&globals);
    rc_records_destroy(&records);
    rc_types_destroy(&types);
    snprintf(name, sizeof name, "%s/frame.txt", dir);
    FILE *ftext = fopen(name, "w");
    if (!ftext) die("cannot write the frames", 0);
    rc_frames_print(&frames, ftext);
    if (fclose(ftext)) die("cannot write the frames", 0);
    rc_frames_destroy(&frames);
    snprintf(name, sizeof name, "%s/stack.txt", dir);
    FILE *stext = fopen(name, "w");
    if (!stext) die("cannot write the stack", 0);
    rc_stack_print(&stack, stext);
    if (fclose(stext)) die("cannot write the stack", 0);
    fputs("rc_guest: stack: an unknown callee is taken to keep", stderr);
    for (uint32_t o = 0; o < x86_ir_guest.state_size; o += 8)
        if (stack.guess_keeps[o / 8 / 64] >> (o / 8 % 64) & 1 && x86_ir_guest.slot_name && x86_ir_guest.slot_name(o))
            fprintf(stderr, " %s", x86_ir_guest.slot_name(o));
    fputs("\n", stderr);
    rc_stack_destroy(&stack);
    rc_values_destroy(&values);
    rc_program_destroy(&p);
}

// rc_guest pages: the page tracker by itself (rc_pages.h). 0, or the line that did not hold.
static int pages_test(void) {
#define HOLDS(x) do { if (!(x)) return __LINE__; } while (0)
    unsigned char *m = mmap(NULL, 8 * PAGE_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    HOLDS(m != MAP_FAILED);
    volatile unsigned char *v = m;
    const uint64_t at = (uint64_t)(uintptr_t)m, ranges[][2] = {{at, at + 3 * PAGE_BYTES}, {at + 4 * PAGE_BYTES, at + 8 * PAGE_BYTES}};
    HOLDS(!pages_init(ranges, 2));
    trial_watch();
    for (size_t i = 0; i < 8; ++i) v[i * PAGE_BYTES] = (unsigned char)(i + 1);
    pages_begin();
    v[0] = 10, v[1] = 11, v[5 * PAGE_BYTES] = 15;
    HOLDS(pages_written() == 2 && pages_at(0) == at && pages_before(0)[0] == 1 && pages_find(at + 5 * PAGE_BYTES + 9) == 1 && pages_find(at + PAGE_BYTES) == SIZE_MAX);
    pages_begin(); // an inner one, over a page the outer one wrote and one it did not
    v[0] = 20, v[PAGE_BYTES] = 22;
    HOLDS(pages_written() == 2 && pages_before(0)[0] == 10 && pages_before(1)[0] == 2);
    PagesImage left;
    HOLDS(!pages_keep(&left));
    pages_restore();
    HOLDS(v[0] == 10 && v[1] == 11 && v[PAGE_BYTES] == 2 && v[5 * PAGE_BYTES] == 15);
    v[6 * PAGE_BYTES] = 26;
    HOLDS(!pages_complete(&left) && left.n == 3 && left.bytes[2 * PAGE_BYTES] == 7);
    pages_put(&left);
    HOLDS(v[0] == 20 && v[PAGE_BYTES] == 22 && v[6 * PAGE_BYTES] == 7);
    free(left.bytes);
    pages_end(); // what it wrote is the outer one's
    HOLDS(pages_written() == 4 && v[0] == 20 && pages_before(pages_find(at))[0] == 1);
    pages_touch(at + 7 * PAGE_BYTES - 1, 2); // as a system call would write, over two pages
    HOLDS(pages_written() == 5);
    pages_restore();
    for (size_t i = 0; i < 8; ++i) HOLDS(v[i * PAGE_BYTES] == i + 1);
    HOLDS(v[1] == 0);
    pages_end();
    v[2 * PAGE_BYTES] = 9;
    HOLDS(!pages_begun() && v[2 * PAGE_BYTES] == 9);
#undef HOLDS
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "pages")) {
        int line = pages_test();
        if (line) fprintf(stderr, "rc_guest: the page tracker is wrong: rc_guest.c:%d\n", line);
        return line != 0;
    }
    if (argc == 2 && !strcmp(argv[1], "skips")) { // stdin, a function of the reading form, through rc_skips
        static char text[1 << 16];
        size_t n = fread(text, 1, sizeof text - 1, stdin);
        text[n] = 0;
        return rc_skips(text, stdout) ? 1 : 0;
    }
    uint32_t compare_runs = 0;
    int first;
    if (argc >= 5 && !strcmp(argv[1], "emit") && argv[2][0] >= '0' && argv[2][0] <= '9' && strlen(argv[2]) <= 2 && strtoul(argv[2], NULL, 10) <= RC_LEVEL_NAMES) {
        emit_level = (RcLevel)strtoul(argv[2], NULL, 10);
        emit_path = argv[3];
        first = 4;
    } else if (argc >= 5 && (!strcmp(argv[1], "run") || !strcmp(argv[1], "run-nocalls"))) {
        compare_runs = (uint32_t)strtoul(argv[3], NULL, 10);
        direct_calls = !argv[1][3];
        first = 4;
    } else if (argc >= 5 && (!strcmp(argv[1], "read") || sscanf(argv[1], "read-%u/%u", &share, &shares) == 2)) {
        if (!shares || share >= shares) die("a share is I/N, I from 0 to N - 1", shares);
        compare_runs = (uint32_t)strtoul(argv[3], NULL, 10);
        first = 4;
    } else if (argc >= 3 && !strcmp(argv[1], "interp")) {
        first = 2;
    } else {
        fprintf(stderr, "usage: rc_guest emit LEVEL DIR ELF [ARG...] | run[-nocalls] DIR COMPARE ELF [ARG...] | read DIR COMPARE ELF [ARG...] | interp ELF [ARG...]\n");
        return 2;
    }
    load(argv[first], argc - first, argv + first);
    if (emit_path) memory.limit = STACK, memory.read = traced_read, memory.write = traced_write; // the stack and above: every access is seen
    if (!strncmp(argv[1], "run", 3)) {
        size_t cap = 0;
        char path[4096], line[128];
        snprintf(path, sizeof path, "%s/functions.txt", argv[2]);
        FILE *list = fopen(path, "r");
        if (!list) die("no list of functions", 0);
        while (fgets(line, sizeof line, list)) {
            line[strcspn(line, "\n")] = 0;
            snprintf(path, sizeof path, "%s/%s.so", argv[2], line);
            void *lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
            const size_t *count = lib ? dlsym(lib, "rc_emitted_count") : NULL;
            const RcEmitted *table = lib ? dlsym(lib, "rc_emitted") : NULL;
            if (!table || !count) {
                fprintf(stderr, "rc_guest: %s does not load or has no table\n", path);
                _exit(125);
            }
            if (emitted_count + *count > cap) {
                cap = (emitted_count + *count) * 2;
                emitted = realloc(emitted, cap * sizeof *emitted);
                if (!emitted) die("out of memory", cap);
            }
            for (size_t i = 0; i < *count; ++i) emitted[emitted_count++] = &table[i];
        }
        fclose(list);
        owner = calloc((size_t)(text1 - text0), sizeof *owner);
        disabled = calloc(emitted_count + 1, 1);
        entry_of = calloc((size_t)(text1 - text0), sizeof *entry_of);
        if (!owner || !disabled || !entry_of) die("out of memory", 0);
        for (size_t i = 0; i < emitted_count; ++i) {
            entry_of[emitted[i]->entry - text0] = (uint32_t)i + 1;
            for (uint32_t k = 0; k < emitted[i]->nblocks; ++k) {
                uint64_t pc = emitted[i]->blocks[k];
                // A block of several functions runs in the one it is the entry of, else in the first.
                if (pc == emitted[i]->entry || !owner[pc - text0]) owner[pc - text0] = (uint32_t)i + 1;
            }
        }
    }
    if (!strncmp(argv[1], "read", 4)) {
        char path[4096];
        read_dir = argv[2];
        snprintf(path, sizeof path, "%s/reading.so", argv[2]);
        void *lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        reading_program = lib ? dlsym(lib, "rc_reading_program") : NULL;
        if (!reading_program) {
            fprintf(stderr, "rc_guest: %s does not load or has no table: %s\n", path, lib ? "no table" : dlerror());
            _exit(125);
        }
        reading = reading_program->run, reading_count = reading_program->nrun;
        rc_reading_functions(reading_program);
        rc_reading_helpers(x86_ir_guest.helpers, x86_ir_guest.helper_count);
        snprintf(path, sizeof path, "%s/reading_unset.so", argv[2]);
        void *other = access(path, F_OK) ? NULL : dlopen(path, RTLD_NOW | RTLD_LOCAL);
        reading_unset_program = other ? dlsym(other, "rc_reading_program") : NULL;
        reading_unset = reading_unset_program && reading_unset_program->nrun == reading_count ? reading_unset_program->run : NULL;
        if (!access(path, F_OK) && !reading_unset) die("the reading form's second library does not load or is of another text", 0);
        rc_reading_syscalls(read_syscall);
        reading_of = calloc((size_t)(text1 - text0), sizeof *reading_of);
        read_times = calloc(reading_count + 1, sizeof *read_times);
        read_same = calloc(reading_count + 1, 1), read_gave_up = calloc(reading_count + 1, 1);
        read_why = calloc(reading_count + 1, sizeof *read_why), read_compared = calloc(reading_count + 1, sizeof *read_compared);
        read_differed = calloc(reading_count + 1, sizeof *read_differed);
        if (!read_why || !read_compared || !read_differed) die("out of memory", 0);
        if (!reading_of || !read_times || !read_same || !read_gave_up) die("out of memory", 0);
        for (size_t i = 0; i < reading_count; ++i)
            if (i % shares != share) read_times[i] = UINT32_MAX; // another run's (read-I/N)
        for (size_t i = 0; i < reading_count; ++i)
            if (reading[i].entry >= text0 && reading[i].entry < text1) reading_of[reading[i].entry - text0] = (uint32_t)i + 1;
    }
    run_compare = compare_runs;
    if (compare_runs) {
        const uint64_t ranges[][2] = {{data0 & ~UINT64_C(4095), (data1 + 4095) & ~UINT64_C(4095)}, {HEAP, HEAP + HEAP_SIZE}, {MAPS, MAPS + MAPS_SIZE}, {STACK, STACK + STACK_SIZE}};
        if (pages_init(ranges, sizeof ranges / sizeof *ranges)) die("out of memory", 0);
        trial_watch();
    }
    run(compare_runs);
    return 0;
}
