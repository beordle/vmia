// See rc_reading.h.
#include "rc_reading.h"

#include "recompiler/reading.h"

#include <dlfcn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

static unsigned char entered[1 << 16]; // the state the function was entered with
static RcEnv no_env;
static uint64_t sp_entered, poison;
static uint32_t sp_at;
static int poisoned;
static char first[160]; // the first thing read that nobody keeps
static char vectors[64]; // a vector register read as a called function was entered with it: where, in words
static void (*needed)(const char *what);
static const RcReadingProgram *program;
static uint32_t result_at; // where the program's functions give their result: the first register any of them does
void rc_reading_functions(const RcReadingProgram *of) {
    program = of, result_at = UINT32_MAX;
    for (size_t i = 0; i < of->nrun; ++i)
        if (of->run[i].result < result_at) result_at = of->run[i].result;
}
// A register no function of the program writes is, in a function called by another, what it was
// when the first one was entered.
static int unwritten(uint32_t offset) {
    for (size_t i = 0; i < program->nunwritten; ++i)
        if (program->unwritten[i] == offset) return 1;
    return 0;
}
// How many functions of the reading form are running: 1 in the one that was called from the state.
// The library is built with -finstrument-functions, which calls these two around every function.
static int depth;
// A function called by another has no stack pointer it was entered with: nobody keeps the
// machine's stack between the reading form's functions. Where its text needs one (a frame that
// is not known whole), each depth of calls has a stack of its own, deeper ones lower, with room
// above where it was entered for the caller's side. What it holds before the function writes it
// (the return address, words passed on the stack, cells never written) is kept nowhere either:
// it is the chosen value, and the call is run twice.
enum { DEPTHS = 48, STACK_BYTES = 1 << 15, STACK_ABOVE = 1 << 12, STACK_GUARD = 1 << 20 };
// Between pages nobody may touch: a function that runs off its stack stops there, and does not
// change what the runner keeps beside it.
static unsigned char (*stacks)[STACK_BYTES];
static unsigned char fresh[DEPTHS + 2];
static size_t placed; // how far below their usual place the stacks of called functions are
void rc_reading_place(size_t lower) { placed = lower & ~(size_t)15; }
static void *running[DEPTHS + 2]; // at each depth, the function running there
static void *last; // the function entered last
void *rc_reading_last(void) { return last; }
// What a function gave beside its result, by the register's name, since the last function was entered.
static struct { const char *name; uint64_t value; } gave[24];
static struct { const char *name; IrV128 value; } gave_vector[18];
void __cyg_profile_func_enter(void *fn, void *site) {
    gave[0].name = NULL, gave_vector[0].name = NULL;
    (void)site, last = fn;
    if (++depth <= DEPTHS) fresh[depth] = 1, running[depth] = fn;
}
void __cyg_profile_func_exit(void *fn, void *site) { (void)fn, (void)site, depth--; }

// Where the function called from the state returns to is the guest's own; a mark is its caller's here.
static uint64_t back_at;
unsigned char *const st = entered;
RcEnv *const env = &no_env;

void rc_reading_enter(const unsigned char *state, size_t size, uint32_t sp_offset, uint64_t other, void (*needs)(const char *what)) {
    memcpy(entered, state, size < sizeof entered ? size : sizeof entered);
    memset(&no_env, 0, sizeof no_env);
    sp_at = sp_offset;
    sp_entered = rc_run_u64(state, sp_offset);
    back_at = mem64(sp_entered);
    poison = other, poisoned = 0, first[0] = 0, vectors[0] = 0;
    depth = 0;
    needed = needs;
}

// Only the function called from the state has the state it was entered with. A function it calls
// was entered with what is kept nowhere: its stack pointer is that of its own stack above; any
// other register reads as the value the caller chose, and the caller runs the call again with
// another to see whether what is read so matters (rc_reading_poisoned).
int rc_reading_poisoned(void) { return poisoned; }
const char *rc_reading_first(void) {
    static char all[sizeof first + sizeof vectors];
    snprintf(all, sizeof all, "%s%s", first, vectors);
    return all;
}
static void nobodys(const char *what, const char *name, uint64_t n) {
    Dl_info in;
    const char *by = depth >= 1 && depth <= DEPTHS && dladdr(running[depth], &in) && in.dli_sname ? in.dli_sname : "?";
    if (!poisoned)
        name ? snprintf(first, sizeof first, "%s %s, %d deep in %s", what, name, depth, by)
             : snprintf(first, sizeof first, "%s %#llx, %d deep in %s", what, (unsigned long long)n, depth, by);
    poisoned = 1;
}
void rc_reading_stacks(uint64_t *from, uint64_t *to) {
    const size_t all = (size_t)DEPTHS * STACK_BYTES;
    if (!stacks) {
        unsigned char *at = mmap(NULL, all + 2 * STACK_GUARD, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (at == MAP_FAILED || mprotect(at + STACK_GUARD, all, PROT_READ | PROT_WRITE)) abort();
        stacks = (unsigned char(*)[STACK_BYTES])(void *)(at + STACK_GUARD);
    }
    *from = (uint64_t)(uintptr_t)stacks, *to = *from + all;
}
// Where the stack pointer of the function running at this depth was when it was entered.
static uint64_t stack_entered(void) {
    if (depth > DEPTHS) needed("calls deeper than the stacks kept for them");
    unsigned char *mine = stacks[DEPTHS - depth];
    if (fresh[depth]) {
        for (size_t o = 0; o < STACK_BYTES; o += 8) memcpy(mine + o, &poison, 8);
        fresh[depth] = 0;
    }
    nobodys("the stack of a called function", "", 0);
    return (uint64_t)(uintptr_t)(mine + STACK_BYTES - STACK_ABOVE - placed + 8); // as a call leaves it
}
uint64_t rc_frame(int64_t plus) {
    if (depth <= 1) return sp_entered + (uint64_t)plus;
    if (plus < -(int64_t)(STACK_BYTES - STACK_ABOVE - 64 - placed) || plus > STACK_ABOVE - 64) needed("more of a called function's stack than is kept for it");
    return stack_entered() + (uint64_t)plus;
}
uint64_t rc_entry_u64(uint32_t offset) {
    if (depth <= 1 || unwritten(offset)) return rc_run_u64(entered, offset);
    if (offset == sp_at) return stack_entered();
    nobodys("as entered, the register at", NULL, offset);
    return poison;
}
IrV128 rc_entry_v128(uint32_t offset) {
    if (depth <= 1 || unwritten(offset)) return rc_run_v128(entered, offset);
    if (!vectors[0]) snprintf(vectors, sizeof vectors, "; and a vector register as entered, %d deep", depth);
    nobodys("as entered, the register at", NULL, offset);
    return (IrV128){poison, poison};
}

// What only the rest of the machine has: the function does not run by itself.
// What a call left in a register that the function called is not said to give: nobody keeps it
// either. It is the chosen value, and the call is run twice, like a register read as entered;
// where the stack pointer is after such a call is needed and not there.
uint64_t rc_left_u64(const char *name) {
    if (!strcmp(name, "rsp")) needed("where a call left the stack pointer");
    nobodys("as a call left it,", name, 0);
    return poison;
}
void rc_give_u64(const char *name, uint64_t value) {
    size_t k = 0;
    while (k < sizeof gave / sizeof *gave - 2 && gave[k].name && strcmp(gave[k].name, name)) k++;
    if (!gave[k].name) gave[k + 1].name = NULL;
    gave[k].name = name, gave[k].value = value;
}
uint64_t rc_given_u64(const char *name) {
    for (size_t k = 0; k < sizeof gave / sizeof *gave && gave[k].name; ++k)
        if (!strcmp(gave[k].name, name)) return gave[k].value;
    return rc_left_u64(name); // nobody gave it
}
IrV128 rc_left_v128(const char *name) { return nobodys("as a call left it,", name, 0), (IrV128){poison, poison}; }
void rc_give_v128(const char *name, IrV128 value) {
    size_t k = 0;
    while (k < sizeof gave_vector / sizeof *gave_vector - 2 && gave_vector[k].name && strcmp(gave_vector[k].name, name)) k++;
    if (!gave_vector[k].name) gave_vector[k + 1].name = NULL;
    gave_vector[k].name = name, gave_vector[k].value = value;
}
IrV128 rc_given_v128(const char *name) {
    for (size_t k = 0; k < sizeof gave_vector / sizeof *gave_vector && gave_vector[k].name; ++k)
        if (!strcmp(gave_vector[k].name, name)) return gave_vector[k].value;
    return rc_left_v128(name); // nobody gave it
}

// A call by address is a call of the function of the reading form at that address, with the
// arguments in the registers arguments are passed in. What the function takes besides (a register
// past the arguments given, one arguments are not passed in, the stack) is kept nowhere, like a
// register a called function reads as entered: it is the chosen value, and the call is run twice.
// Its arguments in vector registers, said just before it.
static IrV128 handed[8];
static unsigned nhanded;
void rc_hand_vectors(unsigned n, const IrV128 *vectors) {
    nhanded = n < 8 ? n : 8;
    memcpy(handed, vectors, nhanded * sizeof *handed);
}
uint64_t rc_call_n(uint64_t pc, unsigned n, ...) {
    static size_t last;
    size_t i = last < program->nrun && program->run[last].entry == pc ? last : 0;
    while (i < program->nrun && program->run[i].entry != pc) i++;
    if (i == program->nrun) needed("a call by address of what is no function of the program");
    const RcReadingRun *f = &program->run[last = i];
    _Alignas(16) unsigned char state[sizeof entered];
    for (size_t o = 0; o + 8 <= sizeof state; o += 8) memcpy(state + o, &poison, 8);
    // Its arguments on the stack are words of that value, where its stack pointer says.
    _Alignas(16) uint64_t above[72];
    const uint64_t stack = (uint64_t)(uintptr_t)above;
    for (size_t k = 0; k < sizeof above / sizeof *above; ++k) above[k] = poison;
    memcpy(state + sp_at, &stack, 8);
    va_list args;
    va_start(args, n);
    for (unsigned k = 0; k < n; ++k) {
        uint64_t x = va_arg(args, uint64_t);
        if (k < program->npassing) memcpy(state + program->passing[k], &x, 8);
    }
    va_end(args);
    const unsigned nvectors = nhanded;
    for (unsigned k = 0; k < nhanded && k < program->nvectors; ++k) memcpy(state + program->vectors[k], &handed[k], sizeof handed[k]);
    nhanded = 0;
    uint64_t given = n >= 32 ? ~UINT64_C(0) : (UINT64_C(1) << n) - 1;
    if (f->others || (f->passing & ~given) || f->vectors >> nvectors) nobodys("an argument not given to the function called by address", NULL, pc);
    unsigned char result[16];
    memcpy(result, &poison, 8), memcpy(result + 8, &poison, 8);
    size_t vector = 0; // the vector register its result is in, if it is
    while (vector < program->nvectors && program->vectors[vector] != f->result) ++vector;
    if (vector == program->nvectors && (!f->bytes || f->result != result_at)) nobodys("the result of a function called by address that gives none,", NULL, pc);
    f->run(state, result);
    if (vector < program->nvectors) { // said as rc_given_vector() asks for it
        IrV128 x;
        memcpy(&x, result, sizeof x);
        rc_give_v128(program->vector_names[vector], x);
    }
    uint64_t r = poison;
    if (f->result != result_at) return r;
    memcpy(&r, result, 8);
    return r;
}
uint64_t rc_stack(unsigned n) { return (void)n, needed("the stack at a call"), 0; }
void rc_back_is(uint64_t back) { back_at = back, ((rc_mark *)(uintptr_t)back)->depth = (uint64_t)depth; }
uint64_t rc_back(void) { return back_at; }
_Noreturn void rc_go_back(uint64_t back, uint64_t value) {
    uint64_t here = (uint64_t)(uintptr_t)__builtin_frame_address(0);
    if (back < here || back - here > (UINT64_C(1) << 26)) needed("a going back to a call that is not this one's");
    ((rc_mark *)(uintptr_t)back)->value = value;
    depth = (int)((rc_mark *)(uintptr_t)back)->depth;
    longjmp(((rc_mark *)(uintptr_t)back)->there, 1);
}
uint64_t rc_jump(uint64_t pc) { return (void)pc, needed("a jump by address"), 0; }
IrV128 rc_jump_vector(uint64_t pc) { return (void)pc, needed("a jump by address"), (IrV128){0, 0}; }
_Noreturn void rc_never(void) {
    needed("a call that does not return");
    __builtin_unreachable();
}
// A system call is not made again: whoever runs the function says what the call made beside it
// gave (rc_reading_syscalls), or it is something that is not there.
static uint64_t (*syscall_of)(unsigned n, const uint64_t *values);
void rc_reading_syscalls(uint64_t (*of)(unsigned n, const uint64_t *values)) { syscall_of = of; }
uint64_t rc_syscall_n(unsigned n, ...) {
    uint64_t values[8] = {0};
    va_list args;
    va_start(args, n);
    for (unsigned k = 0; k < n; ++k) {
        uint64_t x = va_arg(args, uint64_t);
        if (k < 8) values[k] = x;
    }
    va_end(args);
    if (!syscall_of || !n) needed("a system call");
    return syscall_of(n < 8 ? n : 8, values);
}
static const IrHelper *const *helpers;
static uint32_t nhelpers;
void rc_reading_helpers(const IrHelper *const *table, uint32_t n) { helpers = table, nhelpers = n; }
uint64_t rc_helper(const char *name, uint64_t a, uint64_t b, uint64_t c) {
    for (uint32_t i = 0; i < nhelpers; ++i) {
        const IrHelper *h = helpers[i];
        if (!h || !h->name || strcmp(h->name, name)) continue;
        if ((h->effects & (IR_HELPER_READS_STATE | IR_HELPER_WRITES_STATE)) && !(h->reads && h->writes)) break;
        return h->fn(st, a, b, c);
    }
    needed("a helper that does not say what of the state it touches");
    return 0;
}
_Noreturn void rc_trap(unsigned trap, uint64_t pc) {
    (void)trap, (void)pc, needed("a trap");
    __builtin_unreachable();
}
