// Faults inside the code a guest window rewrites an instruction into (arch/window.h, "Faults are
// the guest instruction's"): each case sets every general register to a value of its own, runs one
// instruction that faults, and prints what the guest's SIGSEGV handler sees: the signal, its code
// and address, the RIP (from the faulting instruction) and each register that differs from what it
// was set to. The host kernel's output is the oracle; tests/linux/run.sh compares the worker's, in
// the ordinary mode and in both windows, with it.
//
// The instructions are the ones the x86-64 window mode rewrites with guest registers borrowed:
// RSP as a value with a memory operand or one that faults without (DIV), string instructions
// (partway through, for REP), ENTER, LEAVE (of 64 and 16 bits), XLAT, MASKMOVDQU and MOV with a moffs
// operand; and for the reg variant, whose base is in r15 (arch/x86_64/window.h), instructions that
// name r15 and operands it addresses through a borrowed register (base and index, AH, a RIP-relative
// one beyond a disp32). RSP is also stored to and compared with a RIP-relative operand, a page of
// the program's own unmapped as it starts: built as a static PIE, which the worker places above
// 2 GiB, the window reaches it beyond a disp32, through a register (the run prints which). Loads of a
// whole register from that page (MOV, MOVZX) go through the destination register itself, in the
// ordinary mode as well wherever the translation is beyond a disp32 of it (emit_far_rip_rel).

#define _GNU_SOURCE
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

enum { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };
static const char *const names[16] = {"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
                                      "r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15"};
// ucontext's gregs index of each register, in encoding order.
static const int greg_of[16] = {REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI,
                                REG_R8,  REG_R9,  REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15};

// What enter_case loads into each register (RSP stays the caller's), and RSP as the case starts.
uint64_t case_regs[16];
uint64_t case_rsp;
const void *case_code;

// No page is ever at BAD: below Linux's lowest mappable address.
#define BAD 0x1000

// A page of the program's own, unmapped as it starts.
__attribute__((aligned(4096))) unsigned char gone_page[4096];

// enter_case(code): every register from case_regs, then a jump to code, which faults (or jumps to
// case_end, which returns).
__asm__(".intel_syntax noprefix\n"
        ".text\n"
        ".globl enter_case\n"
        "enter_case:\n"
        "  push rbx\n  push rbp\n  push r12\n  push r13\n  push r14\n  push r15\n  sub rsp, 8\n"
        "  mov [rip + case_code], rdi\n"
        "  mov [rip + case_rsp], rsp\n"
        "  mov rax, [rip + case_regs + 0]\n  mov rcx, [rip + case_regs + 8]\n"
        "  mov rdx, [rip + case_regs + 16]\n  mov rbx, [rip + case_regs + 24]\n"
        "  mov rbp, [rip + case_regs + 40]\n  mov rsi, [rip + case_regs + 48]\n"
        "  mov rdi, [rip + case_regs + 56]\n  mov r8, [rip + case_regs + 64]\n"
        "  mov r9, [rip + case_regs + 72]\n  mov r10, [rip + case_regs + 80]\n"
        "  mov r11, [rip + case_regs + 88]\n  mov r12, [rip + case_regs + 96]\n"
        "  mov r13, [rip + case_regs + 104]\n  mov r14, [rip + case_regs + 112]\n"
        "  mov r15, [rip + case_regs + 120]\n"
        "  jmp qword ptr [rip + case_code]\n"
        "case_end:\n"
        "  mov rsp, [rip + case_rsp]\n"
        "  add rsp, 8\n  pop r15\n  pop r14\n  pop r13\n  pop r12\n  pop rbp\n  pop rbx\n  ret\n"
#define CASE(name, setup, insn)                                                                    \
    ".globl case_" #name "\n.globl fault_" #name "\n"                                              \
    "case_" #name ":\n" setup "fault_" #name ":\n  " insn "\n  jmp case_end\n"
        CASE(store_rsp, "", "mov [rbx], rsp")
        CASE(add_rsp, "", "add rsp, [rbx]")
        CASE(load_rsp, "", "mov rsp, [rbx]")
        CASE(cmp_rsp, "", "cmp [rbx], rsp")
        CASE(store_rsp_rip, "", "mov [rip + gone_page + 8], rsp")
        CASE(cmp_rsp_rip, "", "cmp [rip + gone_page + 8], rsp")
        CASE(rep_movsb, "", "rep movsb")
        CASE(rep_stosq, "", "rep stosq")
        CASE(movsq_source, "", "movsq")
        CASE(lodsb, "", "lodsb")
        CASE(scasb, "", "scasb")
        CASE(enter, "", "enter 32, 3")
        CASE(enter_0, "", "enter 32, 0")
        CASE(leave, "", "leave")
        CASE(leave_16, "", ".byte 0x66, 0xc9") // leave with a 16-bit pop: RSP = RBP, pop bp
        CASE(divide_rsp, "", "div rsp")       // RSP as a value with no memory operand, which faults
        CASE(xlat, "", "xlatb")
        CASE(maskmovdqu, "  pcmpeqb xmm1, xmm1\n", "maskmovdqu xmm0, xmm1")
        CASE(moffs_load, "", "movabs al, [0x1000]")
        CASE(moffs_store, "", "movabs [0x1000], rax")
        // r15, which the reg variant of a window keeps the base in (arch/x86_64/window.h): named
        // with a memory operand (in another register, whose own value waits meanwhile), without
        // one (in r15 itself), and operands through a borrowed register.
        CASE(load_r15_base, "", "mov rax, [r15]")
        CASE(load_into_r15, "", "mov r15, [rbx]")
        CASE(store_r15_r15, "", "mov [r15 + 8], r15")
        CASE(add_r15_indexed, "", "add r15, [rbx + rcx * 8]")
        CASE(load_indexed, "", "mov rax, [rbx + rcx * 8]")
        CASE(load_byte_ah, "", "mov ah, [rbx]")
        CASE(load_rip, "", "mov rax, [rip + gone_page + 8]")
        CASE(load_rip_byte, "", "movzx ecx, byte ptr [rip + gone_page + 8]")
        CASE(add_rip, "", "add rax, [rip + gone_page + 8]")
        CASE(call_r15_operand, "", "call qword ptr [r15 + 8]")
        CASE(divide_r15, "  xor edx, edx\n", "div r15")
        ".att_syntax\n");

void enter_case(const void *code);

static sigjmp_buf back;
static uint64_t seen[16], seen_rip;
static int seen_signal, seen_code;
static uint64_t seen_address;

static void on_fault(int signal, siginfo_t *info, void *context) {
    const ucontext_t *uc = context;
    for (int r = 0; r < 16; ++r) seen[r] = (uint64_t)uc->uc_mcontext.gregs[greg_of[r]];
    seen_rip = (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
    seen_signal = signal;
    seen_code = info->si_code;
    seen_address = (uint64_t)(uintptr_t)info->si_addr;
    siglongjmp(back, 1);
}

// A mapped page with an unmapped one right after it: a REP string instruction faults at `edge`.
static unsigned char *edge;

static void address(const char *what, uint64_t value) {
    uint64_t at_edge = (uint64_t)(uintptr_t)edge, gone = (uint64_t)(uintptr_t)gone_page;
    if (value - (at_edge - 4096) < 8192) printf(" %s=edge%+lld", what, (long long)(value - at_edge));
    else if (value - gone < 4096) printf(" %s=gone%+lld", what, (long long)(value - gone));
    else printf(" %s=%#llx", what, (unsigned long long)value);
}

typedef struct {
    const char *name;
    const void *code, *fault;
    // Registers the case sets, as register, value pairs; the others keep their default.
    int count;
    struct { int reg; uint64_t value; } set[4];
    // The fault's address only to its 16 bytes: which byte of a masked store the CPU reports is its
    // own (this one reports the ninth of an unmapped page's first 16, whatever the mask), and a
    // chunked window, whose access faults with #GP and no address, has the registers to tell.
    int rough_address;
} Case;

static void run(const Case *c) {
    for (int r = 0; r < 16; ++r) case_regs[r] = UINT64_C(0x5100000000000000) + (uint64_t)r * 0x10101;
    for (int i = 0; i < c->count; ++i) case_regs[c->set[i].reg] = c->set[i].value;
    printf("%s:", c->name);
    if (!sigsetjmp(back, 1)) {
        enter_case(c->code);
        printf(" no fault\n");
        return;
    }
    printf(" signal %d code %d", seen_signal, seen_code);
    if (seen_address == (uint64_t)(uintptr_t)c->fault) printf(" addr=fault"); // SIGFPE's: the instruction's
    else address("addr", c->rough_address ? seen_address & ~(uint64_t)15 : seen_address);
    printf(" rip%+lld", (long long)(seen_rip - (uint64_t)(uintptr_t)c->fault));
    printf(" rsp%+lld", (long long)(seen[RSP] - case_rsp));
    for (int r = 0; r < 16; ++r) {
        if (r == RSP || seen[r] == case_regs[r]) continue;
        if (r == RSI || r == RDI || r == RBX) address(names[r], seen[r]);
        else printf(" %s=%#llx", names[r], (unsigned long long)seen[r]);
    }
    printf("\n");
}

#define EXTERN(name) extern const char case_##name[], fault_##name[]
EXTERN(store_rsp); EXTERN(add_rsp); EXTERN(load_rsp); EXTERN(cmp_rsp); EXTERN(store_rsp_rip);
EXTERN(cmp_rsp_rip); EXTERN(rep_movsb);
EXTERN(rep_stosq); EXTERN(movsq_source); EXTERN(lodsb); EXTERN(scasb); EXTERN(enter); EXTERN(enter_0);
EXTERN(leave); EXTERN(leave_16); EXTERN(divide_rsp); EXTERN(xlat); EXTERN(maskmovdqu); EXTERN(moffs_load); EXTERN(moffs_store);
EXTERN(load_r15_base); EXTERN(load_into_r15); EXTERN(store_r15_r15); EXTERN(add_r15_indexed);
EXTERN(load_indexed); EXTERN(load_byte_ah); EXTERN(load_rip); EXTERN(load_rip_byte); EXTERN(add_rip); EXTERN(call_r15_operand); EXTERN(divide_r15);
#define AT(name) #name, case_##name, fault_##name

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    static unsigned char alternate[1 << 16];
    stack_t stack = {.ss_sp = alternate, .ss_size = sizeof alternate};
    struct sigaction action = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&action.sa_mask);
    if (sigaltstack(&stack, NULL) || sigaction(SIGSEGV, &action, NULL) || sigaction(SIGBUS, &action, NULL) ||
        sigaction(SIGFPE, &action, NULL)) {
        perror("sigaction");
        return 1;
    }
    unsigned char *pages = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pages == MAP_FAILED || munmap(pages + 4096, 4096)) {
        perror("mmap");
        return 1;
    }
    edge = pages + 4096;
    if (munmap(gone_page, sizeof gone_page)) {
        perror("munmap");
        return 1;
    }
    // Whether the window reaches the page beyond a disp32 (an absolute address that is no signed
    // 32-bit one): on stderr, which the comparison leaves out.
    fprintf(stderr, "gone_page beyond a disp32: %s\n",
            (uint64_t)(uintptr_t)gone_page + 0x80000000u > UINT32_MAX ? "yes" : "no");
    memset(pages, 0x5a, 4096);
    uint64_t source = (uint64_t)(uintptr_t)pages, near_edge = (uint64_t)(uintptr_t)edge;
    const Case cases[] = {
        {AT(store_rsp), 1, {{RBX, BAD}}},
        {AT(add_rsp), 1, {{RBX, BAD}}},
        {AT(load_rsp), 1, {{RBX, BAD}}},
        {AT(cmp_rsp), 1, {{RBX, BAD}}},
        {AT(store_rsp_rip), 0, {{0, 0}}},
        {AT(cmp_rsp_rip), 0, {{0, 0}}},
        // 8 bytes copied, then the fault at the edge: RSI, RDI and RCX show how far it went.
        {AT(rep_movsb), 3, {{RSI, source}, {RDI, near_edge - 8}, {RCX, 32}}},
        {AT(rep_stosq), 2, {{RDI, near_edge - 16}, {RCX, 8}}},
        {AT(movsq_source), 2, {{RSI, BAD}, {RDI, source}}},
        {AT(lodsb), 1, {{RSI, BAD}}},
        {AT(scasb), 1, {{RDI, BAD}}},
        {AT(enter), 1, {{RBP, BAD}}},
        {AT(enter_0), 1, {{RBP, BAD}}}, // faults nowhere: the frame is pushed, RBP set
        {AT(leave), 1, {{RBP, BAD}}},
        {AT(leave_16), 1, {{RBP, BAD}}},
        {AT(divide_rsp), 0, {{0, 0}}}, // RDX above RSP: the quotient overflows
        {AT(xlat), 1, {{RBX, BAD}}},
        {AT(maskmovdqu), 1, {{RDI, BAD}}, 1},
        {AT(moffs_load), 0, {{0, 0}}},
        {AT(moffs_store), 0, {{0, 0}}},
        {AT(load_r15_base), 1, {{R15, BAD}}},
        {AT(load_into_r15), 1, {{RBX, BAD}}},
        {AT(store_r15_r15), 1, {{R15, BAD}}},
        {AT(add_r15_indexed), 2, {{RBX, BAD}, {RCX, 1}}},
        {AT(load_indexed), 2, {{RBX, BAD}, {RCX, 1}}},
        {AT(load_byte_ah), 1, {{RBX, BAD}}},
        {AT(load_rip), 0, {{0, 0}}},
        {AT(load_rip_byte), 0, {{0, 0}}},
        {AT(add_rip), 0, {{0, 0}}},
        {AT(call_r15_operand), 1, {{R15, BAD}}},
        {AT(divide_r15), 1, {{R15, 0}}},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) run(&cases[i]);
    return 0;
}
