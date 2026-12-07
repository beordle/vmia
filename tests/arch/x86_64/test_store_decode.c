// The stores the write watch replays (arch/x86_64/store_decode.h), against the CPU: each
// instruction runs natively with every general and xmm register set as the case wants, the
// addresses it may reach in one buffer; what it wrote there must be what the decoder says it
// writes, at the address it says, and its length must be the instruction's. Instructions the
// decoder must refuse (they do more than store, or store in a way the replay does not do) are
// listed apart. A second part builds random ModRM, SIB and displacement forms of MOV.

#include "arch/x86_64/store_decode.h"
#include "check.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

enum { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };

typedef struct {
    uint64_t gpr[16];
    unsigned char xmm[16][16];
} Regs;

Regs store_regs_in;
uint64_t store_host_rsp;
uintptr_t store_entry;
void store_run(void);
void store_back(void);

// Loads every register from store_regs_in (rsp too: no case pushes) and jumps to store_entry,
// whose instruction is followed by a jump to store_back.
__asm__(".text\n"
        ".globl store_run\n"
        "store_run:\n"
        "    push %rbx\n push %rbp\n push %r12\n push %r13\n push %r14\n push %r15\n"
        "    mov %rsp, store_host_rsp(%rip)\n"
        "    lea store_regs_in(%rip), %rax\n"
        "    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15\n"
        "    movdqu 128+16*\\n(%rax), %xmm\\n\n"
        "    .endr\n"
        "    mov 8(%rax), %rcx\n mov 16(%rax), %rdx\n mov 24(%rax), %rbx\n mov 32(%rax), %rsp\n"
        "    mov 40(%rax), %rbp\n mov 48(%rax), %rsi\n mov 56(%rax), %rdi\n mov 64(%rax), %r8\n"
        "    mov 72(%rax), %r9\n mov 80(%rax), %r10\n mov 88(%rax), %r11\n mov 96(%rax), %r12\n"
        "    mov 104(%rax), %r13\n mov 112(%rax), %r14\n mov 120(%rax), %r15\n"
        "    mov (%rax), %rax\n"
        "    jmp *store_entry(%rip)\n"
        ".globl store_back\n"
        "store_back:\n"
        "    mov store_host_rsp(%rip), %rsp\n"
        "    pop %r15\n pop %r14\n pop %r13\n pop %r12\n pop %rbp\n pop %rbx\n"
        "    ret\n");

enum { MEMORY = 4096, MIDDLE = 2048 };
static unsigned char *code, *memory;

// Every register points into the middle of `memory`, apart by a little, so that any base and
// index (scaled) with a small displacement lands in it; the xmm registers hold distinct bytes.
static void set_registers(uint64_t seed) {
    for (int r = 0; r < 16; ++r) store_regs_in.gpr[r] = (uintptr_t)memory + MIDDLE + (uint64_t)(r * 8) + (seed & 7);
    // Small values for indexes: rcx and r9 are counts.
    store_regs_in.gpr[RCX] = 3 + (seed & 3);
    store_regs_in.gpr[R9] = 5;
    // Values with every byte distinct, for the stores of registers.
    store_regs_in.gpr[RAX] = UINT64_C(0x8877665544332211) ^ seed;
    store_regs_in.gpr[RDX] = UINT64_C(0x1122334455667788) + seed;
    for (int x = 0; x < 16; ++x)
        for (int b = 0; b < 16; ++b) store_regs_in.xmm[x][b] = (unsigned char)(x * 16 + b + seed);
}

// Runs `insn` natively and checks it against the decoder; returns whether the decoder took it.
static int run_case(const unsigned char *insn, size_t len, uint64_t seed) {
    set_registers(seed);
    memset(memory, 0xa5, MEMORY);
    memcpy(code, insn, len);
    // jmp [rip + 0]; .quad store_back
    static const unsigned char jump[] = {0xff, 0x25, 0, 0, 0, 0};
    memcpy(code + len, jump, sizeof(jump));
    uint64_t back = (uintptr_t)store_back;
    memcpy(code + len + sizeof(jump), &back, 8);
    store_entry = (uintptr_t)code;

    X86StoreRegs regs = {.rip = (uintptr_t)code, .xmm = (const unsigned char (*)[16])store_regs_in.xmm};
    memcpy(regs.gpr, store_regs_in.gpr, sizeof(regs.gpr));
    ArchStore store;
    int decoded = !x86_store_decode(code, len + 16, &regs, &store);

    store_run();

    if (!decoded) return 0;
    CHECK_EQ(store.length, len);
    CHECK_EQ(store.writeback, -1);
    unsigned char expected[MEMORY];
    memset(expected, 0xa5, MEMORY);
    uint64_t offset = store.address - (uintptr_t)memory;
    CHECK(offset < MEMORY && store.size <= MEMORY - offset);
    if (offset < MEMORY && store.size <= MEMORY - offset) memcpy(expected + offset, store.bytes, store.size);
    if (memcmp(expected, memory, MEMORY)) {
        fprintf(stderr, "store differs:");
        for (size_t i = 0; i < len; ++i) fprintf(stderr, " %02x", insn[i]);
        fprintf(stderr, " (decoded: %u bytes at +%lld)\n", store.size, (long long)offset);
        ++check_failures;
    }
    return 1;
}

#define BYTES(...) (const unsigned char[]){__VA_ARGS__}, sizeof((const unsigned char[]){__VA_ARGS__})

static void check_taken(const unsigned char *insn, size_t len) {
    for (uint64_t seed = 0; seed < 4; ++seed)
        if (!run_case(insn, len, seed)) {
            fprintf(stderr, "refused a store:");
            for (size_t i = 0; i < len; ++i) fprintf(stderr, " %02x", insn[i]);
            fprintf(stderr, "\n");
            ++check_failures;
            return;
        }
}

static void check_refused(const unsigned char *insn, size_t len) {
    set_registers(0);
    X86StoreRegs regs = {.rip = (uintptr_t)code, .xmm = (const unsigned char (*)[16])store_regs_in.xmm};
    memcpy(regs.gpr, store_regs_in.gpr, sizeof(regs.gpr));
    ArchStore store;
    if (!x86_store_decode(insn, len, &regs, &store)) {
        fprintf(stderr, "took what it must refuse:");
        for (size_t i = 0; i < len; ++i) fprintf(stderr, " %02x", insn[i]);
        fprintf(stderr, "\n");
        ++check_failures;
    }
}

// Code of a guest window (X86StoreRegs.window): a gs: store decodes as the same store without the
// prefix (the guest's address), and is refused outside a window.
static void check_window(const unsigned char *insn, size_t len) {
    unsigned char prefixed[16] = {0x65};
    memcpy(prefixed + 1, insn, len);
    set_registers(0);
    X86StoreRegs regs = {.rip = (uintptr_t)code, .xmm = (const unsigned char (*)[16])store_regs_in.xmm};
    memcpy(regs.gpr, store_regs_in.gpr, sizeof(regs.gpr));
    ArchStore plain, windowed, refused;
    CHECK(!x86_store_decode(insn, len, &regs, &plain));
    CHECK(x86_store_decode(prefixed, len + 1, &regs, &refused) != 0);
    regs.window = 1;
    CHECK(!x86_store_decode(prefixed, len + 1, &regs, &windowed));
    CHECK_EQ(windowed.address, plain.address);
    CHECK_EQ(windowed.size, plain.size);
    CHECK_EQ(windowed.length, plain.length + 1);
    CHECK(!memcmp(windowed.bytes, plain.bytes, plain.size));
}

static void listed_forms(void) {
    check_taken(BYTES(0x88, 0x03));                         // mov [rbx], al
    check_taken(BYTES(0x88, 0x23));                         // mov [rbx], ah
    check_taken(BYTES(0x40, 0x88, 0x33));                   // mov [rbx], sil
    check_taken(BYTES(0x44, 0x88, 0x0b));                   // mov [rbx], r9b
    check_taken(BYTES(0x89, 0x03));                         // mov [rbx], eax
    check_taken(BYTES(0x66, 0x89, 0x13));                   // mov [rbx], dx
    check_taken(BYTES(0x48, 0x89, 0x43, 0x10));             // mov [rbx + 16], rax
    check_taken(BYTES(0x48, 0x89, 0x44, 0x8b, 0xf8));       // mov [rbx + rcx*4 - 8], rax
    check_taken(BYTES(0x4a, 0x89, 0x14, 0xcb));             // mov [rbx + r9*8], rdx
    check_taken(BYTES(0x49, 0x89, 0x04, 0x24));             // mov [r12], rax
    check_taken(BYTES(0x49, 0x89, 0x45, 0x00));             // mov [r13 + 0], rax
    check_taken(BYTES(0x48, 0x89, 0x04, 0x24));             // mov [rsp], rax
    check_taken(BYTES(0x48, 0x89, 0x45, 0x08));             // mov [rbp + 8], rax
    check_taken(BYTES(0x48, 0x89, 0x04, 0x1d, 0, 0, 0, 0)); // mov [rbx*1 + 0], rax: no base
    check_taken(BYTES(0xc6, 0x03, 0x7f));                   // mov byte [rbx], 0x7f
    check_taken(BYTES(0x66, 0xc7, 0x03, 0x34, 0x12));       // mov word [rbx], 0x1234
    check_taken(BYTES(0xc7, 0x43, 0x04, 0x78, 0x56, 0x34, 0x12)); // mov dword [rbx + 4], 0x12345678
    check_taken(BYTES(0x48, 0xc7, 0x03, 0xf0, 0xff, 0xff, 0xff)); // mov qword [rbx], -16
    check_taken(BYTES(0x0f, 0xc3, 0x03));                   // movnti [rbx], eax
    check_taken(BYTES(0x48, 0x0f, 0xc3, 0x13));             // movnti [rbx], rdx
    check_taken(BYTES(0x0f, 0x11, 0x0b));                   // movups [rbx], xmm1
    check_taken(BYTES(0x66, 0x0f, 0x11, 0x13));             // movupd [rbx], xmm2
    check_taken(BYTES(0xf3, 0x0f, 0x11, 0x1b));             // movss [rbx], xmm3
    check_taken(BYTES(0xf2, 0x0f, 0x11, 0x23));             // movsd [rbx], xmm4
    check_taken(BYTES(0x44, 0x0f, 0x11, 0x3b));             // movups [rbx], xmm15
    check_taken(BYTES(0x0f, 0x13, 0x2b));                   // movlps [rbx], xmm5
    check_taken(BYTES(0x0f, 0x17, 0x2b));                   // movhps [rbx], xmm5
    check_taken(BYTES(0x66, 0x0f, 0xd6, 0x33));             // movq [rbx], xmm6
    check_taken(BYTES(0x66, 0x0f, 0x7e, 0x3b));             // movd [rbx], xmm7
    check_taken(BYTES(0x66, 0x48, 0x0f, 0x7e, 0x3b));       // movq [rbx], xmm7
    check_taken(BYTES(0xf3, 0x0f, 0x7f, 0x03));             // movdqu [rbx], xmm0
    check_taken(BYTES(0xf3, 0x41, 0x0f, 0x7f, 0x04, 0x24)); // movdqu [r12], xmm0
    check_refused(BYTES(0x48, 0x01, 0x03));                 // add [rbx], rax
    check_refused(BYTES(0xf0, 0x48, 0x89, 0x03));           // lock mov [rbx], rax (#UD anyway)
    check_refused(BYTES(0x64, 0x48, 0x89, 0x03));           // mov fs:[rbx], rax
    check_refused(BYTES(0x67, 0x48, 0x89, 0x03));           // mov [ebx], rax
    check_refused(BYTES(0x48, 0x89, 0xc3));                 // mov rbx, rax: no memory
    check_refused(BYTES(0x48, 0x87, 0x03));                 // xchg [rbx], rax
    check_refused(BYTES(0xf3, 0x48, 0xab));                 // rep stosq
    check_refused(BYTES(0x50));                             // push rax
    check_refused(BYTES(0xc5, 0xfa, 0x7f, 0x03));           // vmovdqu [rbx], xmm0
    check_refused(BYTES(0x0f, 0x7f, 0x03));                 // movq [rbx], mm0
    check_refused(BYTES(0xdd, 0x1b));                       // fstp qword [rbx]
    check_refused(BYTES(0x8b, 0x03));                       // mov eax, [rbx]: a load
    check_refused(BYTES(0xf3, 0x0f, 0x7e, 0x03));           // movq xmm0, [rbx]: a load
}

// An aligned base for the aligned stores, apart from the listed forms.
static void aligned_forms(void) {
    uint64_t seed = 0;
    set_registers(seed);
    unsigned char movaps[] = {0x0f, 0x29, 0x0b}, movdqa[] = {0x66, 0x0f, 0x7f, 0x13}, movntdq[] = {0x66, 0x0f, 0xe7, 0x1b},
                  movntps[] = {0x0f, 0x2b, 0x23};
    for (int i = 0; i < 4; ++i) {
        unsigned char *insn = i == 0 ? movaps : i == 1 ? movdqa : i == 2 ? movntdq : movntps;
        size_t len = i == 0 ? sizeof(movaps) : i == 1 ? sizeof(movdqa) : i == 2 ? sizeof(movntdq) : sizeof(movntps);
        // Use [rsp]: rsp is memory + MIDDLE + 32, aligned for seed 0.
        unsigned char form[8];
        memcpy(form, insn, len);
        form[len - 1] = (unsigned char)((form[len - 1] & 0x38) | 0x04);
        form[len] = 0x24;
        CHECK(run_case(form, len + 1, seed));
    }
}

// Random forms of mov [modrm], r64 / mov [modrm], imm32 with REX, SIB and displacements.
static void random_forms(void) {
    uint64_t random = 0x9e3779b97f4a7c15u;
    int taken = 0;
    for (int n = 0; n < 4000; ++n) {
        random ^= random << 13;
        random ^= random >> 7;
        random ^= random << 17;
        unsigned char insn[16];
        size_t len = 0;
        unsigned rex = 0x48 | (unsigned)(random & 7); // W and any of R, X, B
        unsigned mod = (unsigned)(random >> 3) % 3, rm = (unsigned)(random >> 5) & 7, reg = (unsigned)(random >> 8) & 7;
        unsigned sib = (unsigned)(random >> 11) & 0xff;
        int immediate = (random >> 19) & 1;
        if ((sib & 7) == 5 && mod == 0) continue; // no base: an absolute address outside the buffer
        if (rm == 5 && mod == 0) continue;        // RIP-relative: far from the buffer
        // Indexes only through rcx and r9 (small counts), or none.
        unsigned index = ((sib >> 3) & 7) | (rex & 2) << 2;
        if (rm == 4 && index != 4 && index != RCX && index != R9) continue;
        // Bases only through the registers that point into the buffer.
        unsigned base = (rm == 4 ? (sib & 7) : rm) | (rex & 1) << 3;
        if (base == RAX || base == RCX || base == RDX || base == R9) continue;
        insn[len++] = (unsigned char)rex;
        insn[len++] = immediate ? 0xc7 : 0x89;
        insn[len++] = (unsigned char)(mod << 6 | (immediate ? 0 : reg) << 3 | rm);
        if (rm == 4) insn[len++] = (unsigned char)sib;
        int8_t disp8 = (int8_t)((random >> 24) & 0x7f) - 64;
        if (mod == 1) insn[len++] = (unsigned char)disp8;
        if (mod == 2) {
            int32_t disp32 = disp8 * 3;
            memcpy(insn + len, &disp32, 4);
            len += 4;
        }
        if (immediate) {
            int32_t imm = (int32_t)(random >> 32);
            memcpy(insn + len, &imm, 4);
            len += 4;
        }
        taken += run_case(insn, len, random >> 40);
    }
    CHECK(taken > 1000);
}

int main(void) {
    code = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memory = mmap(NULL, MEMORY, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (code == MAP_FAILED || memory == MAP_FAILED) return 2;
    listed_forms();
    check_window(BYTES(0x48, 0x89, 0x03));       // mov [rbx], rax
    check_window(BYTES(0x88, 0x63, 0x10));       // mov [rbx + 16], ah
    check_window(BYTES(0xc7, 0x44, 0x8b, 0x08, 0x78, 0x56, 0x34, 0x12)); // mov dword [rbx + rcx*4 + 8], imm32
    check_window(BYTES(0x0f, 0x11, 0x43, 0x08)); // movups [rbx + 8], xmm0
    aligned_forms();
    random_forms();
    return check_result();
}
