// Translated code keeps no live value below the guest's RSP, where a host may build an exception
// frame (Windows dispatches exceptions on the thread's stack; Wine skips only the 128 bytes of the
// red zone). The translations of indirect branches, of fs: and far RIP-relative operands, and the
// exits of blocks run here one instruction at a time (the guest sets TF), and each single step
// scribbles over the 256 bytes below the red zone, as such a host would. Indirect branches once
// kept guest rax, rcx and rdx and the target there, and fs: and far RIP-relative operands their
// scratch register, so a step on the way lost them.
//
// A step about to run the last two instructions of an indirect branch (`lea rsp, [rsp + 160];
// jmp [rsp - 160]`) is moved past them as the engine's x86_shadow_steer does
// (x86_64_staging_jump): those two are never single-stepped.
//
// That is with X86TranslateRequest.frames_on_stack, as the Windows worker translates. The same
// cases run without it too, as the Linux worker translates, with the single steps' handler on an
// alternate stack as the Linux worker's: Linux itself builds the frame of a handler on the
// thread's stack right below the red zone, and the translations of `ret` lost guest rax to it.

#include "block_harness.h"

#include <stddef.h>
#include <stdio.h>
#include <ucontext.h>

enum {
    TABLE_SLOT = 0x100,  // holds the table's address
    SHARED_CELLS = 0x108, // 0: one thread runs the code (X86TranslateRequest.shared_cells_slot)
    EMPTY_HEADER = 0x110, // a header no key matches, where an unused cell points
    BLOCK_A = 0x200,
    TESTED = 0x1000, // the block under test
};
static const uint64_t TAG_A = 0xa0a0a0a0;
// The lookup table as the engine lays it out (shadow_abi.h): the empty header at its address, the
// entries after it, each a header's distance from the table, 0 when empty.
static struct {
    uint64_t empty[2];
    uintptr_t entries[X86_TABLE_SIZE * X86_TABLE_WAYS];
} table = {.empty = {X86_TABLE_EMPTY_KEY, 0}};
_Static_assert(offsetof(__typeof__(table), entries) == X86_TABLE_ENTRIES, "the table's entries");
static uint64_t seen[3]; // rax, rcx and rdx as block A found them
static uint64_t far_value = 0x1234567;
static unsigned long steps, scribbled;
static int frames_on_stack;
// How run_stepped settles the first target of an inline target site (shadow_emit.c,
// emit_inline_compare), as the engine's learn_site does: the site goes to the lookup for every
// target, or to block A for rip_a (below), or skips the compare (x86_64_inline_skip); or it learns
// rip_a with B not linked, which leads to the site's hit stub where the block has one (the stub
// leaves for the engine with the first target, which then links B), and to the lookup elsewhere.
static enum { LEARN_LOOKUP, LEARN_LINK, LEARN_SKIP, LEARN_HIT } learn;
// The engine's learn trampoline here: notes that the block left for it, then leaves as test_exit.
void test_learn(void);
unsigned char test_learned;
__asm__(".text\n"
        "test_learn:\n"
        "    movb $1, test_learned(%rip)\n"
        "    jmp test_exit\n");

// Block A, for guest RIP `rip`: notes rax, rcx and rdx, then leaves for test_exit with TAG_A in rax.
static uintptr_t make_block(size_t offset, uint64_t rip) {
    unsigned char *at = code + offset;
    uint64_t key = x86_table_key(rip), entry = (uintptr_t)at + X86_BLOCK_HEADER_BYTES;
    memcpy(at, &key, 8);
    memcpy(at + 8, &entry, 8);
    unsigned char *p = at + X86_BLOCK_HEADER_BYTES;
    uint64_t seen_address = (uintptr_t)seen, state_address = (uintptr_t)&state, exit_address = (uintptr_t)test_exit;
    *p++ = 0x49; *p++ = 0xbb; memcpy(p, &seen_address, 8); p += 8;  // movabs r11, seen
    *p++ = 0x49; *p++ = 0x89; *p++ = 0x03;                          // mov [r11], rax
    *p++ = 0x49; *p++ = 0x89; *p++ = 0x4b; *p++ = 0x08;             // mov [r11 + 8], rcx
    *p++ = 0x49; *p++ = 0x89; *p++ = 0x53; *p++ = 0x10;             // mov [r11 + 16], rdx
    *p++ = 0x48; *p++ = 0xb8; memcpy(p, &TAG_A, 8); p += 8;         // movabs rax, TAG_A
    *p++ = 0x48; *p++ = 0xba; memcpy(p, &state_address, 8); p += 8; // movabs rdx, &state
    *p++ = 0x49; *p++ = 0xbb; memcpy(p, &exit_address, 8); p += 8;  // movabs r11, test_exit
    *p++ = 0x41; *p++ = 0xff; *p++ = 0xe3;                          // jmp r11
    return entry;
}

// Each single step in `code`: as a host that builds its frame right below the red zone.
static void on_step(int signal, siginfo_t *info, void *context) {
    (void)signal;
    (void)info;
    greg_t *regs = ((ucontext_t *)context)->uc_mcontext.gregs;
    uint64_t rip = (uint64_t)regs[REG_RIP], rsp = (uint64_t)regs[REG_RSP];
    if (rip - (uintptr_t)code >= CODE_BYTES) { // out of translated code: no more steps
        regs[REG_EFL] &= ~(greg_t)0x100;
        return;
    }
    ++steps;
    if (x86_64_staging_jump((const unsigned char *)(uintptr_t)rip, &rip, &rsp)) {
        regs[REG_RIP] = (greg_t)rip;
        regs[REG_RSP] = (greg_t)rsp;
    }
    if (frames_on_stack) memset((void *)(uintptr_t)(rsp - 128 - 256), 0xdb, 256);
    ++scribbled;
}

// Block A's guest RIP, and where the block under test is: below 2 GiB, as a program's linked at a
// fixed low address is, whose inline sites compare narrow; or above, as a PIE's or a shared
// library's is, whose sites compare wide (shadow_emit.h, X86InlineCompare).
static int wide;
static uint64_t rip_a, site;
static uint64_t stepped_rip; // the block under test's (run_stepped)

// The block left for the stub of its inline target site, whose jumps are at learn_jump and
// link_jump, with the target in test_exit_rip: settles the site as `learn` says, and runs the block
// again from its start, the guest's registers and stack as they were before (stack_before).
static unsigned char stack_before[sizeof guest_stack];
static void settle_site(uintptr_t learn_jump, uintptr_t link_jump) {
    int32_t lookup = (int32_t)(link_jump - learn_jump);
    memcpy((void *)(learn_jump + 1), &lookup, 4);
    if ((learn == LEARN_LINK || learn == LEARN_HIT) && test_exit_rip == rip_a) {
        int64_t compare = -(int64_t)rip_a;
        int32_t link = (int32_t)(BLOCK_A + X86_BLOCK_HEADER_BYTES - (link_jump + 5 - (uintptr_t)code));
        X86InlineCompare c = x86_64_inline_compare(learn_jump);
        CHECK_EQ(c.wide, stepped_rip >= X86_INLINE_NARROW_LIMIT);
        if (c.wide) memcpy((void *)c.d, &compare, 8);
        else memcpy((void *)c.d, &(int32_t){(int32_t)compare}, 4);
        if (learn == LEARN_HIT && frames_on_stack) {
            // The block has a hit stub (the lookup expects RSP lowered, which B has back up).
            test_learned = 0;
            memcpy(guest_stack, stack_before, sizeof guest_stack);
            test_run_block();
            CHECK_EQ(test_learned, 1);
            CHECK_EQ(test_exit_rip, rip_a);
            CHECK_EQ(state.scratch[3], learn_jump);
            CHECK_EQ(state.stage[0], link_jump);
            TestRegs at_stub = test_regs_out;
            memcpy((void *)(link_jump + 1), &link, 4);
            test_learned = 0;
            memcpy(guest_stack, stack_before, sizeof guest_stack);
            test_run_block();
            CHECK_EQ(test_learned, 0);
            CHECK_EQ(seen[0], at_stub.gpr[RAX]);
            CHECK_EQ(seen[1], at_stub.gpr[RCX]);
            CHECK_EQ(seen[2], at_stub.gpr[RDX]);
        } else if (learn == LEARN_LINK) {
            memcpy((void *)(link_jump + 1), &link, 4);
        }
    }
    uintptr_t word;
    int32_t value;
    if (learn == LEARN_SKIP) {
        CHECK_EQ(x86_64_inline_skip(learn_jump, link_jump, &word, &value), 1);
        memcpy((void *)word, &value, 4);
        CHECK_EQ(x86_64_inline_skip(learn_jump, link_jump, &word, &value), 0);
    }
    test_learned = 0;
    memcpy(guest_stack, stack_before, sizeof guest_stack); // what the single steps scribbled over
    test_run_block();
    CHECK_EQ(test_learned, 0);
}

// pushfq; or qword ptr [rsp], TF; popfq: every instruction after it is a single step.
static const unsigned char SET_TF[] = {0x9c, 0x48, 0x81, 0x0c, 0x24, 0x00, 0x01, 0x00, 0x00, 0x9d};

// Translates SET_TF and then `insn` as a block at guest_rip, copies it to TESTED, and runs it.
static void run_stepped(const char *what, const unsigned char *insn, size_t len, uint64_t guest_rip, int immutable) {
    unsigned char bytes[32];
    stepped_rip = guest_rip;
    memcpy(bytes, SET_TF, sizeof SET_TF);
    memcpy(bytes + sizeof SET_TF, insn, len);
    X86TranslateRequest req = {
        .bytes = bytes,
        .max_bytes = sizeof SET_TF + len,
        .guest_rip = guest_rip,
        .shadow_base = (uintptr_t)code + TESTED,
        .indirect_tramp = (uintptr_t)test_exit,
        .direct_tramp = (uintptr_t)test_exit,
        .syscall_tramp = (uintptr_t)test_exit,
        .trap_tramp = (uintptr_t)test_exit,
        .exit_tramp = harness_exit_tramp(),
        .trap_exit_tramp = harness_trap_exit_tramp(),
        .learn_tramp = (uintptr_t)test_learn,
        .table_slot = (uintptr_t)code + TABLE_SLOT,
        .shared_cells_slot = (uintptr_t)code + SHARED_CELLS,
        .cell_top = (uintptr_t)code + CODE_BYTES,
        .immutable = immutable,
        .frames_on_stack = frames_on_stack,
    };
    X86TranslateResult result;
    CHECK_EQ(x86_64_translate_block(&req, &result), 0);
    CHECK_EQ(result.guest_bytes, sizeof SET_TF + len);
    memcpy(code + TESTED, result.code, result.code_bytes);
    free(result.code);
    uintptr_t empty = (uintptr_t)code + EMPTY_HEADER;
    for (size_t at = CODE_BYTES - 8 * X86_MAX_BLOCK_CELLS; at < CODE_BYTES; at += 8) memcpy(code + at, &empty, 8);
    test_entry = (uintptr_t)code + TESTED + X86_BLOCK_HEADER_BYTES;
    memset(seen, 0, sizeof seen);
    unsigned long before = scribbled;
    if (sigsetjmp(fault_env, 1)) {
        fprintf(stderr, "%s: the translation faulted\n", what);
        ++check_failures;
        return;
    }
    test_learned = 0;
    memcpy(stack_before, guest_stack, sizeof guest_stack);
    test_run_block();
    if (test_learned) settle_site((uintptr_t)state.scratch[3], (uintptr_t)state.stage[0]);
    if (scribbled == before) {
        fprintf(stderr, "%s: no single step\n", what);
        ++check_failures;
    }
}

static void check_kept(const char *what, uint32_t changed) {
    for (unsigned i = 0; i < 16; ++i)
        if (!(changed & 1u << i) && test_regs_out.gpr[i] != test_regs_in.gpr[i]) {
            fprintf(stderr, "%s: register %u is %#llx, was %#llx\n", what, i,
                    (unsigned long long)test_regs_out.gpr[i], (unsigned long long)test_regs_in.gpr[i]);
            ++check_failures;
        }
}

// Block A must have found the guest's rax, rcx and rdx as the block under test left them.
static void check_seen(const char *what, uint64_t rax) {
    CHECK_EQ(test_exit_rip, TAG_A);
    if (seen[0] != rax || seen[1] != test_regs_in.gpr[RCX] || seen[2] != test_regs_in.gpr[RDX]) {
        fprintf(stderr, "%s: block A found rax %#llx rcx %#llx rdx %#llx\n", what, (unsigned long long)seen[0],
                (unsigned long long)seen[1], (unsigned long long)seen[2]);
        ++check_failures;
    }
}

static uint64_t *guest_rsp(void) { return (uint64_t *)(uintptr_t)test_regs_in.gpr[RSP]; }

static void run_cases(void) {
    // jmp rax, found in the table; then in the cell.
    for (int round = 0; round < 2; ++round) {
        reset();
        test_regs_in.gpr[RAX] = rip_a;
        run_stepped("jmp rax", BYTES(0xff, 0xe0), site, 1);
        check_seen("jmp rax", rip_a);
    }
    // Missed: to the dispatcher with the guest's registers.
    reset();
    test_regs_in.gpr[RAX] = rip_a + 0x10;
    run_stepped("jmp rax (miss)", BYTES(0xff, 0xe0), site, 1);
    CHECK_EQ(test_exit_rip, rip_a + 0x10);
    check_kept("jmp rax (miss)", 1u << R11);

    // ret: rax is the guest's own.
    reset();
    guest_rsp()[0] = rip_a;
    run_stepped("ret", BYTES(0xc3), site, 1);
    check_seen("ret", test_regs_in.gpr[RAX]);
    // ret 0x100, which moves RSP past the staging area.
    reset();
    guest_rsp()[0] = rip_a;
    run_stepped("ret 0x100", BYTES(0xc2, 0x00, 0x01), site, 1);
    check_seen("ret 0x100", test_regs_in.gpr[RAX]);

    // call [rsp + 8]: the target as the guest's RSP addressed it before the call, and the return
    // address pushed.
    reset();
    guest_rsp()[1] = rip_a;
    run_stepped("call [rsp + 8]", BYTES(0xff, 0x54, 0x24, 0x08), site, 1);
    check_seen("call [rsp + 8]", test_regs_in.gpr[RAX]);
    CHECK_EQ(guest_rsp()[-1], site + sizeof SET_TF + 4);
    // call r9, whose return address is no sign-extended imm32.
    reset();
    const uint64_t high_rip = 0x7f0000001000;
    test_regs_in.gpr[R9] = rip_a;
    run_stepped("call r9 (high)", BYTES(0x41, 0xff, 0xd1), high_rip, 1);
    check_seen("call r9 (high)", test_regs_in.gpr[RAX]);
    CHECK_EQ(guest_rsp()[-1], high_rip + sizeof SET_TF + 3);

    // mov fs:[rdi], rsi: r11 addresses it, and a direct exit follows.
    reset();
    test_regs_in.gpr[RDI] = 128;
    run_stepped("mov fs:[rdi], rsi", BYTES(0x64, 0x48, 0x89, 0x37), 0x401000, 1);
    CHECK_EQ(test_exit_rip, 0x401000 + sizeof SET_TF + 4);
    CHECK_EQ(fs_u64(128), test_regs_in.gpr[RSI]);
    check_kept("mov fs:[rdi], rsi", 0);
    // mov rax, fs:[rip + disp32]: two scratch registers, the second for the guest address.
    reset();
    int32_t disp = (int32_t)(64 - (0x401000 + sizeof SET_TF + 8));
    unsigned char fs_rip[] = {0x64, 0x48, 0x8b, 0x05, 0, 0, 0, 0};
    memcpy(fs_rip + 4, &disp, 4);
    run_stepped("mov rax, fs:[rip]", fs_rip, sizeof fs_rip, 0x401000, 1);
    CHECK_EQ(test_regs_out.gpr[RAX], fs_u64(64));
    check_kept("mov rax, fs:[rip]", 1u << RAX);
    // push fs:[rdi]: RSP moves while the scratch register is saved.
    reset();
    test_regs_in.gpr[RDI] = 256;
    run_stepped("push fs:[rdi]", BYTES(0x64, 0xff, 0x37), 0x401000, 1);
    CHECK_EQ(test_regs_out.gpr[RSP], test_regs_in.gpr[RSP] - 8);
    CHECK_EQ(*(uint64_t *)(uintptr_t)test_regs_out.gpr[RSP], fs_u64(256));
    check_kept("push fs:[rdi]", 1u << RSP);

    // add rsi, [rip + disp32] to a guest address out of the translation's reach.
    uint64_t far_address = (uintptr_t)&far_value;
    uint64_t far_rip = far_address - 0x1000;
    int64_t distance = (int64_t)(far_rip - ((uintptr_t)code + TESTED));
    if (distance > INT32_MAX || distance < INT32_MIN) {
        reset();
        unsigned char add[] = {0x48, 0x03, 0x35, 0, 0, 0, 0};
        int32_t far_disp = (int32_t)(far_address - (far_rip + sizeof SET_TF + sizeof add));
        memcpy(add + 3, &far_disp, 4);
        run_stepped("add rsi, [far]", add, sizeof add, far_rip, 1);
        CHECK_EQ(test_regs_out.gpr[RSI], test_regs_in.gpr[RSI] + far_value);
        check_kept("add rsi, [far]", 1u << RSI);
        // mov esi, [rip + disp32]: a load through the register it sets.
        reset();
        unsigned char load[] = {0x8b, 0x35, 0, 0, 0, 0};
        far_disp = (int32_t)(far_address - (far_rip + sizeof SET_TF + sizeof load));
        memcpy(load + 2, &far_disp, 4);
        run_stepped("mov esi, [far]", load, sizeof load, far_rip, 1);
        CHECK_EQ(test_regs_out.gpr[RSI], (uint32_t)far_value);
        check_kept("mov esi, [far]", 1u << RSI);
        // R12 and R13 as the base need a SIB and a disp8 of 0 (a getenv in musl loads into R12).
        static const struct {
            const char *name;
            unsigned char bytes[8];
            size_t len;
            int reg;
            uint64_t value;
        } wide[] = {
            {"mov r12, [far]", {0x4c, 0x8b, 0x25}, 7, R12, 0},
            {"mov r13, [far]", {0x4c, 0x8b, 0x2d}, 7, R13, 0},
            {"movzx r12d, byte [far]", {0x44, 0x0f, 0xb6, 0x25}, 8, R12, 0xff},
            {"mov r12, [far] with REX.X", {0x4e, 0x8b, 0x25}, 7, R12, 0},
        };
        for (size_t i = 0; i < sizeof wide / sizeof wide[0]; ++i) {
            reset();
            unsigned char insn[8];
            memcpy(insn, wide[i].bytes, sizeof insn);
            far_disp = (int32_t)(far_address - (far_rip + sizeof SET_TF + wide[i].len));
            memcpy(insn + wide[i].len - 4, &far_disp, 4);
            run_stepped(wide[i].name, insn, wide[i].len, far_rip, 1);
            CHECK_EQ(test_regs_out.gpr[wide[i].reg], wide[i].value ? (far_value & wide[i].value) : far_value);
            check_kept(wide[i].name, 1u << wide[i].reg);
        }
        // mov [rip + disp32], rsp: names RSP.
        reset();
        unsigned char store[] = {0x48, 0x89, 0x25, 0, 0, 0, 0};
        far_disp = (int32_t)(far_address - (far_rip + sizeof SET_TF + sizeof store));
        memcpy(store + 3, &far_disp, 4);
        uint64_t kept = far_value;
        run_stepped("mov [far], rsp", store, sizeof store, far_rip, 1);
        CHECK_EQ(far_value, test_regs_in.gpr[RSP]);
        check_kept("mov [far], rsp", 0);
        far_value = kept;
    } else {
        printf("far RIP-relative operand skipped: the code is within reach of the program\n");
    }
}

int main(void) {
    if (harness_init(NULL)) return 1;
    static unsigned char alternate[1 << 16];
    stack_t stack = {.ss_sp = alternate, .ss_size = sizeof alternate};
    if (sigaltstack(&stack, NULL)) return 1;
    uintptr_t table_address = (uintptr_t)&table;
    memcpy(code + TABLE_SLOT, &table_address, 8);
    uint64_t empty_key = X86_TABLE_EMPTY_KEY;
    memcpy(code + EMPTY_HEADER, &empty_key, 8);
    for (wide = 0; wide <= 1; ++wide) {
    rip_a = wide ? 0x4fffe0402000 : 0x402000;
    site = wide ? 0x4fffe0401000 : 0x401000;
    uintptr_t entry_a = make_block(BLOCK_A, rip_a);
    table.entries[x86_table_slot(rip_a, 0)] = entry_a - X86_BLOCK_HEADER_BYTES - (uintptr_t)&table;
    for (frames_on_stack = 1; frames_on_stack >= 0; --frames_on_stack) {
        // With frames on the stack: on the guest's stack, after what on_step scribbles there.
        struct sigaction action = {.sa_sigaction = on_step, .sa_flags = SA_SIGINFO | (frames_on_stack ? 0 : SA_ONSTACK)};
        sigemptyset(&action.sa_mask);
        sigaction(SIGTRAP, &action, NULL);
        for (learn = LEARN_LOOKUP; learn <= LEARN_HIT; ++learn) {
            unsigned long before = steps;
            run_cases();
            printf("%s sites, frames on the stack %s, inline sites %s: %lu single steps\n", wide ? "wide" : "narrow",
                   frames_on_stack ? "yes" : "no",
                   learn == LEARN_LINK ? "linked" : learn == LEARN_SKIP ? "skipped" :
                   learn == LEARN_HIT ? "learned, B not linked" : "to the lookup",
                   steps - before);
        }
    }
    }
    return check_result();
}
