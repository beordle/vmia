// See rc_reading.h.
#include "rc_reading.h"

#include "recompiler/reading.h"

#include <string.h>

static unsigned char entered[1 << 16]; // the state the function was entered with
static RcEnv no_env;
static uint64_t sp_entered, poison;
static uint32_t sp_at;
static int poisoned;
static void (*needed)(const char *what);
// How many functions of the reading form are running: 1 in the one that was called from the state.
// The library is built with -finstrument-functions, which calls these two around every function.
static int depth;
void __cyg_profile_func_enter(void *fn, void *site) { (void)fn, (void)site, depth++; }
void __cyg_profile_func_exit(void *fn, void *site) { (void)fn, (void)site, depth--; }

unsigned char *const st = entered;
RcEnv *const env = &no_env;

void rc_reading_enter(const unsigned char *state, size_t size, uint32_t sp_offset, uint64_t other, void (*needs)(const char *what)) {
    memcpy(entered, state, size < sizeof entered ? size : sizeof entered);
    memset(&no_env, 0, sizeof no_env);
    sp_at = sp_offset;
    sp_entered = rc_run_u64(state, sp_offset);
    poison = other, poisoned = 0;
    depth = 0;
    needed = needs;
}

// Only the function called from the state has the state it was entered with. A function it calls
// was entered with what is kept nowhere: where its stack pointer was is needed and not there; any
// other register reads as the value the caller chose, and the caller runs the call again with
// another to see whether what is read so matters (rc_reading_poisoned).
int rc_reading_poisoned(void) { return poisoned; }
uint64_t rc_frame(int64_t plus) {
    if (depth > 1) needed("the stack pointer as a called function was entered with it");
    return sp_entered + (uint64_t)plus;
}
uint64_t rc_entry_u64(uint32_t offset) {
    if (depth <= 1) return rc_run_u64(entered, offset);
    if (offset == sp_at) needed("the stack pointer as a called function was entered with it");
    poisoned = 1;
    return poison;
}
IrV128 rc_entry_v128(uint32_t offset) {
    if (depth <= 1) return rc_run_v128(entered, offset);
    poisoned = 1;
    return (IrV128){poison, poison};
}

// What only the rest of the machine has: the function does not run by itself.
uint64_t rc_left_u64(const char *name) { return (void)name, needed("what a call left in a register"), 0; }
IrV128 rc_left_v128(const char *name) { return (void)name, needed("what a call left in a register"), (IrV128){0, 0}; }
uint64_t rc_call(uint64_t pc, ...) { return (void)pc, needed("a call by address"), 0; }
uint64_t rc_stack(unsigned n) { return (void)n, needed("the stack at a call"), 0; }
uint64_t rc_jump(uint64_t pc) { return (void)pc, needed("a jump by address"), 0; }
IrV128 rc_jump_vector(uint64_t pc) { return (void)pc, needed("a jump by address"), (IrV128){0, 0}; }
_Noreturn void rc_never(void) {
    needed("a call that does not return");
    __builtin_unreachable();
}
void rc_syscall(void) { needed("a system call"); }
uint64_t rc_helper(const char *name, uint64_t a, uint64_t b, uint64_t c) { return (void)name, (void)a, (void)b, (void)c, needed("a helper"), 0; }
_Noreturn void rc_trap(unsigned trap, uint64_t pc) {
    (void)trap, (void)pc, needed("a trap");
    __builtin_unreachable();
}
