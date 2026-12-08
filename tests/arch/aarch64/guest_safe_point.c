// End to end on an aarch64 CPU (run.sh runs it under qemu-aarch64): the safe point both aarch64
// workers stop a thread at outside a system call, for its signals and for a snapshot's freeze
// (engine/shadow/aarch64.h, "Safe points"). A thread runs a loop in translated code that never ends
// by itself; a host signal (SIGALRM here, as SIGURG on macOS; SuspendThread on Windows) interrupts
// it, and where its host pc is the start of a guest instruction's translation
// (aarch64_shadow_guest_pc_exact) the handler points it at aarch64_shadow_async_signal_trampoline,
// as host/darwin/fixed_native.c's interrupt_guest and host/win32/shadow_aarch64.c's kick_thread do. Checked:
// the worker's aarch64_shadow_handle_async_signal gets the guest pc of a loop instruction and every
// guest register in the thread state (x0..x30 with the engine's x18 and x26..x28, sp, the vector
// registers, FPCR); what it changes there (as a snapshot's restore, or a signal handler, would)
// is what the guest goes on with when it returns into translated code at that pc.

#include "arch/aarch64/shadow_emit.h"
#include "check.h"

#include <setjmp.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <ucontext.h>

enum { BANK_BYTES = 1 << 20 };

// x0 counts up until it equals x1: add x0, x0, #1; cmp x0, x1; b.ne the add; svc #0.
static const uint32_t loop[] = {0x91000400u, 0xeb01001fu, 0x54ffffc1u, 0xd4000001u};

static AArch64ThreadState state;
static _Alignas(16) unsigned char dispatch_stack[1 << 16];
static _Alignas(16) uint64_t guest_stack[1024];
static _Alignas(16) unsigned char signal_stack[1 << 16];
static AArch64ShadowPage *table[FN_TABLE_SIZE];
static _Alignas(FN_CODE_SIZE) uint32_t guest[FN_CODE_WORDS];
static AArch64ShadowPage page;
static jmp_buf back;
static volatile sig_atomic_t interrupts, steered;
static uint64_t safe_pc, end_pc;
static int registers_kept;

static void unexpected(const char *what) {
    fprintf(stderr, "guest_safe_point: unexpected %s\n", what);
    exit(2);
}

static uint64_t expected_x(int n) { return UINT64_C(0x1111) * (uint64_t)n; }

uintptr_t aarch64_shadow_resolve_indirect(AArch64ThreadState *s, uint64_t pc) {
    (void)s, (void)pc;
    unexpected("indirect branch");
    return 0;
}
uintptr_t aarch64_shadow_resolve_direct(AArch64ThreadState *s, uintptr_t site, uint64_t pc) {
    (void)s, (void)site, (void)pc;
    unexpected("branch out of the page");
    return 0;
}
uintptr_t aarch64_shadow_resolve_learn(AArch64ThreadState *s, uintptr_t site, uint64_t pc) {
    (void)s, (void)site, (void)pc;
    unexpected("indirect branch");
    return 0;
}
uintptr_t aarch64_shadow_handle_trap(AArch64ThreadState *s, uint64_t pc, uint64_t kind) {
    (void)s, (void)pc, (void)kind;
    unexpected("trap");
    return 0;
}

// The safe point: every register but the loop's x0 and the flags is as the run began.
uintptr_t aarch64_shadow_handle_async_signal(AArch64ThreadState *s, uint64_t pc) {
    struct itimerval off = {0};
    setitimer(ITIMER_REAL, &off, NULL);
    safe_pc = pc;
    int kept = s == &state && s->saved_sp == (uint64_t)(uintptr_t)(guest_stack + 512) &&
               s->saved_fpcr == 0x400000 && s->saved_x[1] == UINT64_MAX;
    for (int n = 2; n < 31; ++n)
        if (n != 18 && n != 26 && n != 27 && n != 28 && s->saved_x[n] != expected_x(n)) kept = 0;
    if (s->virt_x[0] != expected_x(18) || s->virt_x[1] != expected_x(26) || s->virt_x[2] != expected_x(27) ||
        s->virt_x[3] != expected_x(28))
        kept = 0;
    for (int v = 0; v < 32; ++v)
        for (int b = 0; b < 16; ++b)
            if (s->saved_v[v][b] != (unsigned char)(v * 16 + b)) kept = 0;
    registers_kept = kept;
    // As a restore or a handler would: the loop ends at its next compare, x0 being x1.
    s->saved_x[1] = s->saved_x[0] + 1;
    s->saved_x[2] = 0xfeed;
    uint64_t word = (pc - page.guest_page) / 4;
    return page.shadow_base + aarch64_offset_bytes(&page.offsets, word);
}

uintptr_t aarch64_shadow_handle_syscall(AArch64ThreadState *s, uint64_t next_pc) {
    (void)s;
    end_pc = next_pc;
    longjmp(back, 1);
}

// SIGALRM: steers the thread at a guest instruction's start; elsewhere the timer comes again.
static void on_alarm(int signal, siginfo_t *info, void *context) {
    (void)signal, (void)info;
    ucontext_t *uc = context;
    if (++interrupts > 100000) unexpected("loop that no interrupt stopped at an instruction's start");
    uint64_t guest_pc;
    if (steered || !aarch64_shadow_guest_pc_exact(&page, (uintptr_t)uc->uc_mcontext.pc, &guest_pc)) return;
    state.trap_arg = guest_pc;
    uc->uc_mcontext.pc = (uint64_t)(uintptr_t)aarch64_shadow_async_signal_trampoline;
    steered = 1;
}

int main(void) {
    unsigned char *bank = mmap(NULL, BANK_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (bank == MAP_FAILED || aarch64_build_bank_header(bank, FN_BANK_HEADER_SIZE)) unexpected("bank");
    for (size_t w = 0; w < FN_CODE_WORDS; ++w) guest[w] = 0xd503201fu; // nop
    memcpy(guest, loop, sizeof(loop));
    uintptr_t shadow = (uintptr_t)bank + FN_BANK_HEADER_SIZE;
    AArch64TranslateRequest request = {.source = guest, .guest_page = (uintptr_t)guest, .bank_base = (uintptr_t)bank,
                                       .shadow_base = shadow, .immutable = 1};
    AArch64TranslateResult result;
    if (aarch64_translate_page(&request, &result)) unexpected("translation failure");
    memcpy((void *)shadow, result.code, result.code_bytes);
    __builtin___clear_cache((char *)shadow, (char *)shadow + result.code_bytes);
    page = (AArch64ShadowPage){.guest_page = (uintptr_t)guest, .shadow_base = shadow, .offsets = result.offsets,
                               .shadow_bytes = result.code_bytes, .main_code_bytes = result.main_code_bytes};

    // Only the starts of the guest instructions' translations are exact.
    uint64_t pc;
    CHECK(aarch64_shadow_guest_pc_exact(&page, shadow + aarch64_offset_bytes(&result.offsets, 1), &pc));
    CHECK_EQ(pc, (uint64_t)(uintptr_t)&guest[1]);
    CHECK(!aarch64_shadow_guest_pc_exact(&page, shadow + result.main_code_bytes, &pc));
    CHECK(!aarch64_shadow_guest_pc_exact(&page, shadow - 4, &pc));

    for (int n = 0; n < 31; ++n) state.saved_x[n] = expected_x(n);
    state.saved_x[0] = 0;
    state.saved_x[1] = UINT64_MAX; // never, until the safe point says otherwise
    state.virt_x[0] = expected_x(18);
    state.virt_x[1] = expected_x(26);
    state.virt_x[2] = expected_x(27);
    state.virt_x[3] = expected_x(28);
    state.saved_sp = (uint64_t)(uintptr_t)(guest_stack + 512);
    state.saved_fpcr = 0x400000;
    for (int v = 0; v < 32; ++v)
        for (int b = 0; b < 16; ++b) state.saved_v[v][b] = (unsigned char)(v * 16 + b);
    state.dispatch_sp = dispatch_stack + sizeof(dispatch_stack);
    state.table_base = (uintptr_t)table;

    stack_t alternate = {.ss_sp = signal_stack, .ss_size = sizeof(signal_stack)};
    struct sigaction action = {.sa_sigaction = on_alarm, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART};
    sigemptyset(&action.sa_mask);
    if (sigaltstack(&alternate, NULL) || sigaction(SIGALRM, &action, NULL)) unexpected("signal setup");
    struct itimerval every = {.it_interval = {0, 2000}, .it_value = {0, 20000}};
    setitimer(ITIMER_REAL, &every, NULL);
    if (!setjmp(back)) aarch64_shadow_enter_asm(&state, shadow + aarch64_offset_bytes(&result.offsets, 0));

    CHECK(steered);
    CHECK(registers_kept);
    CHECK(safe_pc >= (uint64_t)(uintptr_t)&guest[0] && safe_pc <= (uint64_t)(uintptr_t)&guest[2]);
    CHECK_EQ(end_pc, (uint64_t)(uintptr_t)&guest[4]); // past the svc: the loop ended
    CHECK_EQ(state.saved_x[0], state.saved_x[1]);
    CHECK_EQ(state.saved_x[2], 0xfeed);
    CHECK_EQ(state.saved_x[3], expected_x(3));
    CHECK_EQ(state.virt_x[0], expected_x(18));
    CHECK_EQ(state.saved_v[31][15], (unsigned char)(31 * 16 + 15));
    printf("steered after %d interrupt(s), at guest pc word %llu\n", (int)interrupts,
           (unsigned long long)((safe_pc - (uint64_t)(uintptr_t)guest) / 4));
    free(result.code);
    aarch64_offset_map_free(result.offsets);
    free(result.stub_pcs);
    return check_result();
}
