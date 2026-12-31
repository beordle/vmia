// See rc_reading.h.
#include "rc_reading.h"

#include "recompiler/reading.h"

#include <string.h>

static unsigned char entered[1 << 16]; // the state the function was entered with
static RcEnv no_env;
static uint64_t sp_entered;
static void (*needed)(const char *what);

unsigned char *const st = entered;
RcEnv *const env = &no_env;

void rc_reading_enter(const unsigned char *state, size_t size, uint64_t sp, void (*needs)(const char *what)) {
    memcpy(entered, state, size < sizeof entered ? size : sizeof entered);
    memset(&no_env, 0, sizeof no_env);
    sp_entered = sp;
    needed = needs;
}

uint64_t rc_frame(int64_t plus) { return sp_entered + (uint64_t)plus; }
uint64_t rc_entry_u64(uint32_t offset) { return rc_run_u64(entered, offset); }
IrV128 rc_entry_v128(uint32_t offset) { return rc_run_v128(entered, offset); }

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
