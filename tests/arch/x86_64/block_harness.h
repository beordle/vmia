#ifndef VMIA_TESTS_ARCH_X86_64_BLOCK_HARNESS_H
#define VMIA_TESTS_ARCH_X86_64_BLOCK_HARNESS_H

// What the x86-64 translator tests share: translating guest instructions into a code buffer
// (translate), and running a translation with every general and xmm register set as a case
// wants, the GS base pointing to a thread block as the engines set it up (translate_and_run,
// test_run_block). Every exit of a block, the direct ones and the trap to the engine alike, goes
// to test_exit, which records the guest RIP it leaves for and the registers.

#include "arch/x86_64/insn_isa.h"
#include "arch/x86_64/shadow_emit.h"
#include "check.h"

#include <asm/prctl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

enum { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };

// What the harness loads before the translated code runs and stores when it leaves.
typedef struct {
    uint64_t gpr[16];
    uint64_t xmm[16][2];
} TestRegs;

TestRegs test_regs_in, test_regs_out;
uint64_t test_host_rsp, test_exit_rip;
uintptr_t test_entry;
// Nonzero: test_run_block sets the host's TF before it loads the guest's registers, so that every
// instruction from there on is a single step (SIGTRAP), the block's among them; the test's handler
// clears it. Translated code never sets TF itself: a guest's POPF of TF goes to the engine.
unsigned char test_trap_flag;
void test_run_block(void);
void test_exit(void);

// test_run_block loads every general and xmm register from test_regs_in and jumps to test_entry.
// The block ends in a direct exit to test_exit: rax holds the guest RIP it leaves for, rdx the
// thread state, whose first two scratch slots hold the guest's rax and rdx (shadow_emit.c,
// emit_direct_exit_stub); every other register is the guest's.
__asm__(".text\n"
        ".globl test_run_block\n"
        "test_run_block:\n"
        "    push %rbx\n push %rbp\n push %r12\n push %r13\n push %r14\n push %r15\n"
        "    cmpb $0, test_trap_flag(%rip)\n"
        "    je 2f\n"
        "    pushfq\n orq $0x100, (%rsp)\n popfq\n"
        "2:  mov %rsp, test_host_rsp(%rip)\n"
        "    lea test_regs_in(%rip), %rax\n"
        "    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15\n"
        "    movdqu 128+16*\\n(%rax), %xmm\\n\n"
        "    .endr\n"
        "    mov 8(%rax), %rcx\n mov 16(%rax), %rdx\n mov 24(%rax), %rbx\n mov 32(%rax), %rsp\n"
        "    mov 40(%rax), %rbp\n mov 48(%rax), %rsi\n mov 56(%rax), %rdi\n mov 64(%rax), %r8\n"
        "    mov 72(%rax), %r9\n mov 80(%rax), %r10\n mov 88(%rax), %r11\n mov 96(%rax), %r12\n"
        "    mov 104(%rax), %r13\n mov 112(%rax), %r14\n mov 120(%rax), %r15\n"
        "    mov (%rax), %rax\n"
        "    jmp *test_entry(%rip)\n"
        ".globl test_exit\n"
        "test_exit:\n"
        "    mov %rax, test_exit_rip(%rip)\n"
        "    lea test_regs_out(%rip), %rax\n"
        "    mov %rcx, 8(%rax)\n mov %rbx, 24(%rax)\n mov %rsp, 32(%rax)\n mov %rbp, 40(%rax)\n"
        "    mov %rsi, 48(%rax)\n mov %rdi, 56(%rax)\n mov %r8, 64(%rax)\n mov %r9, 72(%rax)\n"
        "    mov %r10, 80(%rax)\n mov %r11, 88(%rax)\n mov %r12, 96(%rax)\n mov %r13, 104(%rax)\n"
        "    mov %r14, 112(%rax)\n mov %r15, 120(%rax)\n"
        "    mov 16(%rdx), %rcx\n mov %rcx, (%rax)\n"
        "    mov 24(%rdx), %rcx\n mov %rcx, 16(%rax)\n"
        "    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15\n"
        "    movdqu %xmm\\n, 128+16*\\n(%rax)\n"
        "    .endr\n"
        "    mov test_host_rsp(%rip), %rsp\n"
        "    pop %r15\n pop %r14\n pop %r13\n pop %r12\n pop %rbp\n pop %rbx\n"
        "    ret\n");

// The ways into the engine of a direct exit's stub and a trap exit's (shadow_emit.c,
// emit_handover_stub), as x86_64_shadow_exit_trampoline and x86_64_shadow_trap_exit_trampoline go
// (arch/x86_64/shadow_entry.S), on to test_exit: rax the guest RIP the block leaves for, and the
// patch site or the trap info in the thread state's scratch3.
#define HARNESS_STR_(x) #x
#define HARNESS_STR(x) HARNESS_STR_(x)
void test_exit_direct(void);
void test_exit_trap(void);
__asm__(".text\n"
        ".globl test_exit_direct\n"
        "test_exit_direct:\n"
        "    push %rdx\n push %rax\n mov 16(%rsp), %rax\n"
        "    movslq 8(%rax), %rdx\n lea (%rax,%rdx), %rdx\n push %rdx\n mov (%rax), %rax\n"
        "    jmp 1f\n"
        ".globl test_exit_trap\n"
        "test_exit_trap:\n"
        "    push %rdx\n push %rax\n mov 16(%rsp), %rax\n push 8(%rax)\n mov (%rax), %rax\n"
        "1:  mov %gs:" HARNESS_STR(X86_THREAD_BLOCK_SELF) ", %rdx\n"
        "    mov " HARNESS_STR(X86_THREAD_BLOCK_STATE) "(%rdx), %rdx\n"
        "    pop " HARNESS_STR(X86_SCRATCH3) "(%rdx)\n"
        "    pop " HARNESS_STR(X86_SCRATCH0) "(%rdx)\n"
        "    pop " HARNESS_STR(X86_SCRATCH1) "(%rdx)\n"
        "    lea 136(%rsp), %rsp\n"
        "    jmp test_exit\n");

// The same for a block of a guest window (arch/x86_64/window.h), whose GS base is the window's, as
// x86_64_shadow_exit_window_trampoline and x86_64_shadow_trap_exit_window_trampoline go: the state
// is the host's thread-local at x86_window_state_offset from the FS base.
void test_exit_window_direct(void);
void test_exit_window_trap(void);
__asm__(".text\n"
        ".globl test_exit_window_direct\n"
        "test_exit_window_direct:\n"
        "    push %rdx\n push %rax\n mov 16(%rsp), %rax\n"
        "    movslq 8(%rax), %rdx\n lea (%rax,%rdx), %rdx\n push %rdx\n mov (%rax), %rax\n"
        "    jmp 1f\n"
        ".globl test_exit_window_trap\n"
        "test_exit_window_trap:\n"
        "    push %rdx\n push %rax\n mov 16(%rsp), %rax\n push 8(%rax)\n mov (%rax), %rax\n"
        "1:  movslq x86_window_state_offset(%rip), %rdx\n"
        "    mov %fs:(%rdx), %rdx\n"
        "    pop " HARNESS_STR(X86_SCRATCH3) "(%rdx)\n"
        "    pop " HARNESS_STR(X86_SCRATCH0) "(%rdx)\n"
        "    pop " HARNESS_STR(X86_SCRATCH1) "(%rdx)\n"
        "    lea 136(%rsp), %rsp\n"
        "    jmp test_exit\n");

// The thread block the GS base points to (shadow_abi.h).
static struct {
    unsigned char pad[X86_THREAD_BLOCK_STATE];
    X86ThreadState *state;
    void *self;
    // A slot window's and a reg window's words (X86_WINDOW_SLOT, X86_WINDOW_REG; shadow_abi.h,
    // X86_WINDOW_WORD_*), at HARNESS_WINDOW_SLOT: the base, the guest's r15, the held registers.
    uint64_t window_words[X86_WINDOW_WORDS];
} thread_block;
enum { HARNESS_WINDOW_SLOT = X86_THREAD_BLOCK_SELF + 8 };
_Static_assert(offsetof(__typeof__(thread_block), self) == X86_THREAD_BLOCK_SELF, "thread block layout");

static X86ThreadState state;
static _Alignas(64) unsigned char fs_area[4096];
static _Alignas(64) unsigned char guest_stack[65536];
static unsigned char *code;
enum {
    CODE_BYTES = 1 << 16,
    // Where `code` holds the stubs the exits call (`jmp [rip + 0]` to test_exit_direct, then to
    // test_exit_trap, and to their guest window's), as a bank's header does: within reach of a
    // `call rel32`.
    HARNESS_STUBS = CODE_BYTES - 256,
};
static inline uintptr_t harness_exit_tramp(void) { return (uintptr_t)code + HARNESS_STUBS; }
static inline uintptr_t harness_trap_exit_tramp(void) { return (uintptr_t)code + HARNESS_STUBS + 16; }
static inline uintptr_t harness_exit_window_tramp(void) { return (uintptr_t)code + HARNESS_STUBS + 32; }
static inline uintptr_t harness_trap_exit_window_tramp(void) { return (uintptr_t)code + HARNESS_STUBS + 48; }
static const uint64_t GUEST_RIP = 0x401000;

static inline uint64_t fs_u64(size_t offset) {
    uint64_t value;
    memcpy(&value, fs_area + offset, 8);
    return value;
}
static inline uint32_t fs_u32(size_t offset) { return (uint32_t)fs_u64(offset); }

// Every case starts from the same registers and fs area, with the fs base at the fs area.
static inline void reset(void) {
    for (size_t i = 0; i < sizeof fs_area; ++i) fs_area[i] = (unsigned char)(i * 13 + 5);
    for (unsigned i = 0; i < 16; ++i) {
        test_regs_in.gpr[i] = 0x1111111111111111ull * (i + 1) ^ 0x0123456789abcdefull;
        test_regs_in.xmm[i][0] = 0xa5a5a5a500000000ull + i;
        test_regs_in.xmm[i][1] = 0x5a5a5a5a00000000ull + i;
    }
    test_regs_in.gpr[RSP] = (uint64_t)(uintptr_t)(guest_stack + sizeof guest_stack / 2);
    state.fs_base = (uint64_t)(uintptr_t)fs_area;
}

// What translate passes the translator: the instruction policy's actions and the instruction set
// the guest is held to (NULL: run every instruction as it is).
static const uint8_t *test_insn_actions;
static const GuestIsaPolicy *test_isa;
// X86TranslateRequest.vendor_amd: an AMD guest's x87 pointers noted in `state` (0: Intel's).
static int test_vendor_amd;

// Translates the guest instructions at `guest_rip` into `code`, `offset` bytes from its start;
// returns the block's entry.
static inline unsigned char *translate_at(const unsigned char *insns, size_t len, uint64_t guest_rip, size_t offset,
                                          X86TranslateResult *result) {
    X86TranslateRequest req = {
        .bytes = insns,
        .max_bytes = len,
        .guest_rip = guest_rip,
        .shadow_base = (uintptr_t)code + offset,
        .indirect_tramp = (uintptr_t)test_exit,
        .direct_tramp = (uintptr_t)test_exit,
        .syscall_tramp = (uintptr_t)test_exit,
        .trap_tramp = (uintptr_t)test_exit,
        .exit_tramp = harness_exit_tramp(),
        .trap_exit_tramp = harness_trap_exit_tramp(),
        .learn_tramp = (uintptr_t)test_exit,
        .table_slot = (uintptr_t)code + CODE_BYTES - 8,
        .shared_cells_slot = (uintptr_t)code + CODE_BYTES - 8,
        .cell_top = (uintptr_t)code + CODE_BYTES - 8,
        .insn_actions = test_insn_actions,
        .isa = test_isa,
        .vendor_amd = test_vendor_amd,
        .immutable = 1,
    };
    memset(result, 0, sizeof *result);
    if (x86_64_translate_block(&req, result)) return NULL;
    memcpy(code + offset, result->code, result->code_bytes);
    return code + offset + X86_BLOCK_HEADER_BYTES;
}

static inline unsigned char *translate(const unsigned char *insns, size_t len, uint64_t guest_rip, X86TranslateResult *result) {
    return translate_at(insns, len, guest_rip, 0, result);
}

// A fault in translated code (a wrong address, or a ud2) fails the case and goes on with the next.
static sigjmp_buf fault_env;
static void on_fault(int signo) {
    (void)signo;
    siglongjmp(fault_env, 1);
}

static inline int contains(const X86TranslateResult *result, const unsigned char *bytes, size_t len) {
    return memmem(result->code, result->code_bytes, bytes, len) != NULL;
}

// Translates the instructions, checks that they translate whole and that the block holds
// `rewritten`, and runs the block when `run` is nonzero. Returns nonzero when it ran.
static inline int translate_and_run(const unsigned char *insns, size_t len, uint64_t guest_rip,
                             const unsigned char *rewritten, size_t rewritten_len, int run) {
    X86TranslateResult result;
    unsigned char *entry = translate(insns, len, guest_rip, &result);
    CHECK(entry != NULL);
    if (!entry) return 0;
    CHECK_EQ(result.guest_bytes, len);
    CHECK(contains(&result, rewritten, rewritten_len));
    free(result.code);
    if (!run) return 0;
    test_entry = (uintptr_t)entry;
    if (sigsetjmp(fault_env, 1)) {
        fprintf(stderr, "%s:%d: the translation of the instruction faulted\n", __FILE__, __LINE__);
        ++check_failures;
        return 0;
    }
    test_run_block();
    CHECK_EQ(test_exit_rip, guest_rip + len);
    return 1;
}

// Checks that the registers not in `changed` (a mask of general registers) kept their values.
static inline void check_others_kept(uint32_t changed) {
    for (unsigned i = 0; i < 16; ++i)
        if (!(changed & 1u << i) && test_regs_out.gpr[i] != test_regs_in.gpr[i]) {
            fprintf(stderr, "register %u changed: %#llx, was %#llx\n", i,
                    (unsigned long long)test_regs_out.gpr[i], (unsigned long long)test_regs_in.gpr[i]);
            ++check_failures;
        }
}

#define BYTES(...) (const unsigned char[]){__VA_ARGS__}, sizeof((const unsigned char[]){__VA_ARGS__})

// Maps `code` near `hint` (or anywhere), sets up the GS base and the fault handler. Returns 0.
static inline int harness_init(void *hint) {
    code = mmap(hint, CODE_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (code == MAP_FAILED) {
        perror("mmap");
        return -1;
    }
    const uintptr_t targets[4] = {(uintptr_t)test_exit_direct, (uintptr_t)test_exit_trap,
                                  (uintptr_t)test_exit_window_direct, (uintptr_t)test_exit_window_trap};
    for (size_t i = 0; i < 4; ++i) {
        unsigned char *stub = code + HARNESS_STUBS + 16 * i;
        static const unsigned char jump[6] = {0xff, 0x25, 0, 0, 0, 0};
        memcpy(stub, jump, sizeof jump);
        memcpy(stub + 6, &targets[i], 8);
    }
    thread_block.state = &state;
    thread_block.self = &thread_block;
    if (syscall(SYS_arch_prctl, ARCH_SET_GS, (unsigned long)(uintptr_t)&thread_block)) {
        perror("arch_prctl(ARCH_SET_GS)");
        return -1;
    }
    __builtin_cpu_init();
    struct sigaction action = {.sa_handler = on_fault};
    sigemptyset(&action.sa_mask);
    sigaction(SIGSEGV, &action, NULL);
    sigaction(SIGBUS, &action, NULL);
    sigaction(SIGILL, &action, NULL);
    return 0;
}

#endif
