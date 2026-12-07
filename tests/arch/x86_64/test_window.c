// The window mode of the x86-64 translator (runtime/arch/x86_64/window.h), against the code it
// emits without it: each case is one guest instruction, run once as a block of ordinary code, with
// guest memory at the guest's own addresses, and once as a block of a guest window, with the same
// memory at the window's base + those addresses, GS at the base and RSP the host address of the
// guest's stack (arch/window.h); in the slot mode (X86_WINDOW_SLOT, Windows') the same memory, with
// GS the thread block as outside a window and the base in its slot; in the reg mode (X86_WINDOW_REG)
// the same, with the base in r15 and the guest's r15 in its word of the thread block. Both runs
// start from the same registers and memory, and must end with the same registers (RSP the guest's,
// from the window's host address; r15 the guest's, from its word), the same memory, or the same
// fault.
//
// Needs FSGSBASE (rdgsbase and wrgsbase in user mode): skipped, and said so, without it.

#include "block_harness.h"
#include "arch/x86_64/window.h"
#include "arch/x86_64/insn_policy.h"

#include <sys/auxv.h>

enum {
    GUEST = 0x10000000,         // where the guest's memory starts, a guest address
    REGION = 1 << 20,           // how much of it there is
    CASE_RIP = GUEST + 0x1000,  // where the instruction is, for RIP-relative operands
    GUEST_SP = GUEST + 0x80000,
    FAR = 0x88000000,           // guest memory beyond a disp32 (absolute), which RIP-relative operands reach
    FAR_BYTES = 4096,
};
static const uintptr_t WINDOW = (uintptr_t)UINT64_C(0x7e0000000000); // the linear window's base
// The chunked window's: chunks of 16 MiB, GUEST's and FAR's each at a host slot of its own, far from
// the guest's address and from each other, and every other chunk at a slot that faults.
enum { SHIFT = 24 };
// Each mode's memory (X86_WINDOW_NONE, _LINEAR, _CHUNKED, _SLOT, _REG): GUEST's region and FAR's,
// where the guest's stack is on the host (RSP's delta), and GS.
enum { MODES = X86_WINDOW_REG + 1 };
static unsigned char *memory_of[MODES], *far_of[MODES];
static int64_t stack_delta[MODES];
static uintptr_t gs_of[MODES];
static unsigned char *ordinary, *ordinary_far;
static unsigned char *windowed, *windowed_far; // the mode's that runs

// What guest memory holds as each run starts: a pattern, and at the top of the stack, which POP RSP
// and LEAVE take, a stack pointer of the region.
static unsigned char start_memory[REGION];

static void init_start_memory(void) {
    for (size_t at = 0; at < REGION; ++at) start_memory[at] = (unsigned char)(at * 7 + at / 4096);
    uint64_t stack_top = GUEST_SP - 0x1000;
    memcpy(start_memory + (GUEST_SP - GUEST), &stack_top, 8);
}

static __thread X86ThreadState *window_state __attribute__((tls_model("initial-exec")));

static const struct {
    const char *text;
    size_t len;
    unsigned char bytes[15];
} cases[] = {
    {"mov rax, [rbx]", 3, {0x48, 0x8b, 0x03}},
    {"mov [rbx+8], rcx", 4, {0x48, 0x89, 0x4b, 0x08}},
    {"add qword ptr [rsi+rdi*2+0x40], 5", 6, {0x48, 0x83, 0x44, 0x7e, 0x40, 0x05}},
    {"movdqu xmm1, [rdx+16]", 5, {0xf3, 0x0f, 0x6f, 0x4a, 0x10}},
    {"movdqu [rbp-32], xmm2", 5, {0xf3, 0x0f, 0x7f, 0x55, 0xe0}},
    {"mov eax, [rip+0x200]", 6, {0x8b, 0x05, 0x00, 0x02, 0x00, 0x00}},
    {"mov qword ptr [rip+0x300], 7", 11, {0x48, 0xc7, 0x05, 0x00, 0x03, 0x00, 0x00, 0x07, 0x00, 0x00, 0x00}},
    {"lea rax, [rbx+rsi*4+8]", 5, {0x48, 0x8d, 0x44, 0xb3, 0x08}},
    {"mov rbp, rsp", 3, {0x48, 0x89, 0xe5}},
    {"lea rdi, [rsp+16]", 5, {0x48, 0x8d, 0x7c, 0x24, 0x10}},
    {"lea rdi, [rsp-200]", 8, {0x48, 0x8d, 0xbc, 0x24, 0x38, 0xff, 0xff, 0xff}},
    {"mov rsp, rbp", 3, {0x48, 0x89, 0xec}},
    {"lea rsp, [rbp-48]", 4, {0x48, 0x8d, 0x65, 0xd0}},
    {"leave", 1, {0xc9}},
    {"push rsp", 1, {0x54}},
    {"pop rsp", 1, {0x5c}},
    {"push rax", 1, {0x50}},
    {"pop rbx", 1, {0x5b}},
    {"push qword ptr [rbx]", 2, {0xff, 0x33}},
    {"pop qword ptr [rbx+16]", 3, {0x8f, 0x43, 0x10}},
    {"push qword ptr [rsp+8]", 4, {0xff, 0x74, 0x24, 0x08}},
    {"cmp rsp, rax", 3, {0x48, 0x39, 0xc4}},
    {"mov [rbx], rsp", 3, {0x48, 0x89, 0x23}},
    {"mov rsp, [rbx]", 3, {0x48, 0x8b, 0x23}},
    {"xchg rsp, rdx", 3, {0x48, 0x87, 0xd4}},
    {"sub rsp, 64", 4, {0x48, 0x83, 0xec, 0x40}},
    {"add rsp, 24", 4, {0x48, 0x83, 0xc4, 0x18}},
    {"and rsp, -16", 4, {0x48, 0x83, 0xe4, 0xf0}},
    {"mov eax, esp", 2, {0x89, 0xe0}},
    {"mov rax, [rsp+8]", 5, {0x48, 0x8b, 0x44, 0x24, 0x08}},
    {"mov [rsp-8], rbx", 5, {0x48, 0x89, 0x5c, 0x24, 0xf8}},
    {"rep movsb", 2, {0xf3, 0xa4}},
    {"rep stosq", 3, {0xf3, 0x48, 0xab}},
    {"lodsb", 1, {0xac}},
    {"cmpsb", 1, {0xa6}},
    {"scasb", 1, {0xae}},
    {"movsq", 2, {0x48, 0xa5}},
    {"xlatb", 1, {0xd7}},
    {"mov rax, fs:[0x28]", 9, {0x64, 0x48, 0x8b, 0x04, 0x25, 0x28, 0x00, 0x00, 0x00}},
    {"cmp rax, rax; cmovz rsp, rbx", 7, {0x48, 0x39, 0xc0, 0x48, 0x0f, 0x44, 0xe3}},
    {"imul rax, rsp, 3", 4, {0x48, 0x6b, 0xc4, 0x03}},
    {"movzx eax, byte ptr [rsi]", 3, {0x0f, 0xb6, 0x06}},
    {"xadd [rdi], rax", 4, {0x48, 0x0f, 0xc1, 0x07}},
    {"cmpxchg [rbx], rcx", 4, {0x48, 0x0f, 0xb1, 0x0b}},
    {"lock add dword ptr [rbx], 1", 4, {0xf0, 0x83, 0x03, 0x01}},
    {"vmovdqu ymm0, [rbx+32]", 5, {0xc5, 0xfe, 0x6f, 0x43, 0x20}},
    {"vpaddd ymm1, ymm1, [rsi]", 4, {0xc5, 0xf5, 0xfe, 0x0e}},
    {"call .+0x40", 5, {0xe8, 0x3b, 0x00, 0x00, 0x00}},
    {"ret", 1, {0xc3}},
    {"ret 16", 3, {0xc2, 0x10, 0x00}},
    {"jmp qword ptr [rbx]", 2, {0xff, 0x23}},
    {"call qword ptr [rbx+8]", 3, {0xff, 0x53, 0x08}},
    {"call qword ptr [rip+0x200]", 6, {0xff, 0x15, 0x00, 0x02, 0x00, 0x00}},
    {"jmp qword ptr [rsp+8]", 4, {0xff, 0x64, 0x24, 0x08}},
    {"jmp rax", 2, {0xff, 0xe0}},
    {"call rsp", 2, {0xff, 0xd4}},
    {"rep movsq", 3, {0xf3, 0x48, 0xa5}},
    {"rep cmpsb", 2, {0xf3, 0xa6}},
    {"stosb", 1, {0xaa}},
    {"rep scasb", 2, {0xf3, 0xae}},
    {"mov al, byte ptr [0x10040010]", 7, {0x8a, 0x04, 0x25, 0x10, 0x00, 0x04, 0x10}},
    {"mov rax, qword ptr fs:[rsp+8]", 6, {0x64, 0x48, 0x8b, 0x44, 0x24, 0x08}},
    {"mov qword ptr fs:[rsp+rbx*2+16], rcx", 6, {0x64, 0x48, 0x89, 0x4c, 0x5c, 0x10}},
    {"mov eax, dword ptr gs:[rsp]", 4, {0x65, 0x8b, 0x04, 0x24}},
    {"leave", 1, {0xc9}},
    {"enter 32, 0", 4, {0xc8, 0x20, 0x00, 0x00}},
    {"enter 0, 0", 4, {0xc8, 0x00, 0x00, 0x00}},
    {"enter 64, 1", 4, {0xc8, 0x40, 0x00, 0x01}},
    {"enter 16, 3", 4, {0xc8, 0x10, 0x00, 0x03}},
    {"leave (16-bit)", 2, {0x66, 0xc9}},
    // Byte registers without REX: number 4 is AH, and RSP is not in them.
    {"test ah, 1", 3, {0xf6, 0xc4, 0x01}},
    {"mov al, ah", 2, {0x88, 0xe0}},
    {"mov ah, bl", 2, {0x88, 0xdc}},
    {"add ah, 5", 3, {0x80, 0xc4, 0x05}},
    {"xchg ah, al", 2, {0x86, 0xc4}},
    {"movzx eax, ah", 3, {0x0f, 0xb6, 0xc4}},
    {"cmp rax, rax; sete ah", 6, {0x48, 0x39, 0xc0, 0x0f, 0x94, 0xc4}},
    // RSP as a value with a RIP-relative operand.
    {"mov [rip+0x2000], rsp", 7, {0x48, 0x89, 0x25, 0xf9, 0x1f, 0x00, 0x00}},
    {"mov rsp, [rip+0x2000]", 7, {0x48, 0x8b, 0x25, 0xf9, 0x1f, 0x00, 0x00}},
    {"cmp [rip+0x2000], rsp", 7, {0x48, 0x39, 0x25, 0xf9, 0x1f, 0x00, 0x00}},
    // RIP-relative operands whose guest address is beyond a disp32: through a register.
    {"mov rax, [rip->far]", 7, {0x48, 0x8b, 0x05, 0x09, 0xf0, 0xff, 0x77}},
    {"movzx eax, byte ptr [rip->far]", 7, {0x0f, 0xb6, 0x05, 0x39, 0xf0, 0xff, 0x77}},
    {"mov [rip->far], rcx", 7, {0x48, 0x89, 0x0d, 0x49, 0xf0, 0xff, 0x77}},
    {"cmp [rip->far], rbx", 7, {0x48, 0x39, 0x1d, 0x59, 0xf0, 0xff, 0x77}},
    {"lea rdx, [rip->far]", 7, {0x48, 0x8d, 0x15, 0x69, 0xf0, 0xff, 0x77}},
    {"add dword ptr [rip->far], 5", 7, {0x83, 0x05, 0x19, 0xf0, 0xff, 0x77, 0x05}},
    // LEA with RSP its destination: from RSP itself, arithmetic in place (the host's address
    // stays); from another base, or of another size, RSP set from the guest's value it computes.
    {"push 42; sub rsp, 8; lea rsp, [rsp+8]; pop rax", 12,
     {0x6a, 0x2a, 0x48, 0x83, 0xec, 0x08, 0x48, 0x8d, 0x64, 0x24, 0x08, 0x58}},
    {"lea rsp, [rsp+8]", 5, {0x48, 0x8d, 0x64, 0x24, 0x08}},
    {"lea rsp, [rsp-256]", 8, {0x48, 0x8d, 0xa4, 0x24, 0x00, 0xff, 0xff, 0xff}},
    {"lea rsp, [rsp]", 4, {0x48, 0x8d, 0x24, 0x24}},
    {"lea rsp, [rsp+rcx]", 4, {0x48, 0x8d, 0x24, 0x0c}},
    {"lea rsp, [rsp+rcx*8+8]", 5, {0x48, 0x8d, 0x64, 0xcc, 0x08}},
    {"lea rsp, [rsp+r9*1-0x40000]", 8, {0x4a, 0x8d, 0xa4, 0x0c, 0x00, 0x00, 0xfc, 0xff}},
    {"lea esp, [rsp+8]", 4, {0x8d, 0x64, 0x24, 0x08}},
    {"lea sp, [rsp+8]", 5, {0x66, 0x8d, 0x64, 0x24, 0x08}},
    {"lea rsp, [esp+8]", 6, {0x67, 0x48, 0x8d, 0x64, 0x24, 0x08}},
    {"lea esp, [rsp+rcx*2]", 4, {0x8d, 0x24, 0x4c}},
    {"lea rsp, [rbp+rcx*2-48]", 5, {0x48, 0x8d, 0x64, 0x4d, 0xd0}},
    {"lea rsp, [r13]", 4, {0x49, 0x8d, 0x65, 0x00}},
    {"lea rsp, [r12+8]", 5, {0x49, 0x8d, 0x64, 0x24, 0x08}},
    {"lea rsp, [rbx+rcx]", 4, {0x48, 0x8d, 0x24, 0x0b}},
    {"lea rsp, [rbp+0x1000]", 7, {0x48, 0x8d, 0xa5, 0x00, 0x10, 0x00, 0x00}},
    // LEA reading RSP as a value: the guest's.
    {"lea rax, [rsp]", 4, {0x48, 0x8d, 0x04, 0x24}},
    {"lea rax, [rsp+rax*2+8]", 5, {0x48, 0x8d, 0x44, 0x44, 0x08}},
    {"lea rbp, [rsp+rcx*4]", 4, {0x48, 0x8d, 0x2c, 0x8c}},
    {"lea r13, [rsp+rcx]", 4, {0x4c, 0x8d, 0x2c, 0x0c}},
    {"lea r8, [rsp+8]", 5, {0x4c, 0x8d, 0x44, 0x24, 0x08}},
    {"lea eax, [rsp+8]", 4, {0x8d, 0x44, 0x24, 0x08}},
    {"lea eax, [esp+8]", 5, {0x67, 0x8d, 0x44, 0x24, 0x08}},
    {"lea ax, [rsp+8]", 5, {0x66, 0x8d, 0x44, 0x24, 0x08}},
    {"lea rsp, [ebx+8]", 5, {0x67, 0x48, 0x8d, 0x63, 0x08}},
    {"mov esp, ebx", 2, {0x89, 0xdc}},
    // The rest of RSP's family.
    {"mov rsp, [rsp]", 4, {0x48, 0x8b, 0x24, 0x24}},
    {"mov rsp, rsp", 3, {0x48, 0x89, 0xe4}},
    {"xchg rdx, rsp", 3, {0x48, 0x87, 0xe2}},
    {"xchg [rbx], rsp", 3, {0x48, 0x87, 0x23}},
    {"sub rsp, rcx", 3, {0x48, 0x29, 0xcc}},
    {"and esp, -16", 3, {0x83, 0xe4, 0xf0}},
    {"add esp, 8", 3, {0x83, 0xc4, 0x08}},
    {"sub sp, 8", 4, {0x66, 0x83, 0xec, 0x08}},
    {"cmp rax, rax; cmovnz rsp, rbx", 7, {0x48, 0x39, 0xc0, 0x48, 0x0f, 0x45, 0xe3}},
    {"push rbp; mov rbp, rsp; sub rsp, 32; leave; ret", 10,
     {0x55, 0x48, 0x89, 0xe5, 0x48, 0x83, 0xec, 0x20, 0xc9, 0xc3}},
    // RSP as a value with a RIP-relative operand beyond a disp32 (musl's dynamic linker keeps its
    // stack pointer in a global so).
    {"mov [rip->far], rsp", 7, {0x48, 0x89, 0x25, 0x79, 0xf0, 0xff, 0x77}},
    {"cmp [rip->far], rsp", 7, {0x48, 0x39, 0x25, 0x79, 0xf0, 0xff, 0x77}},
    {"mov rsp, [rip->far]", 7, {0x48, 0x8b, 0x25, 0x79, 0xf0, 0xff, 0x77}},
    // r15, which a reg window keeps its base in: named as a value, a base, an index, in vvvv and in
    // the opcode, with others that are vector registers in the same fields.
    {"mov rax, [r15]", 3, {0x49, 0x8b, 0x07}},
    {"mov [r15+8], rcx", 4, {0x49, 0x89, 0x4f, 0x08}},
    {"mov r15, [rbx]", 3, {0x4c, 0x8b, 0x3b}},
    {"mov r15, [r15+r15*2+4]", 5, {0x4f, 0x8b, 0x7c, 0x7f, 0x04}},
    {"add qword ptr [r15+r15*4+0x40], 5", 6, {0x4f, 0x83, 0x44, 0xbf, 0x40, 0x05}},
    {"add r15, rax", 3, {0x49, 0x01, 0xc7}},
    {"mov rax, r15", 3, {0x4c, 0x89, 0xf8}},
    {"cmp r15, rbx", 3, {0x49, 0x39, 0xdf}},
    {"lea r15, [r15+8]", 4, {0x4d, 0x8d, 0x7f, 0x08}},
    {"lea rax, [rbx+r15*8]", 4, {0x4a, 0x8d, 0x04, 0xfb}},
    {"push r15", 2, {0x41, 0x57}},
    {"pop r15", 2, {0x41, 0x5f}},
    {"push r15; pop rax", 3, {0x41, 0x57, 0x58}},
    {"mov [rsp+8], r15", 5, {0x4c, 0x89, 0x7c, 0x24, 0x08}},
    {"mov r15, [rsp+r15*1-0x40000]", 8, {0x4e, 0x8b, 0xbc, 0x3c, 0x00, 0x00, 0xfc, 0xff}},
    {"mov r15, rsp", 3, {0x49, 0x89, 0xe7}},
    {"mov rsp, r15", 3, {0x4c, 0x89, 0xfc}},
    {"lea rsp, [r15+8]", 4, {0x49, 0x8d, 0x67, 0x08}},
    {"lea r15, [rsp+16]", 5, {0x4c, 0x8d, 0x7c, 0x24, 0x10}},
    {"mov [r15], rsp", 3, {0x49, 0x89, 0x27}},
    {"xchg r15, rax", 2, {0x49, 0x97}},
    {"xchg [r15], r15", 3, {0x4d, 0x87, 0x3f}},
    {"bswap r15", 3, {0x49, 0x0f, 0xcf}},
    {"mov r15, imm64", 10, {0x49, 0xbf, 0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80}},
    {"mov r15b, 5", 3, {0x41, 0xb7, 0x05}},
    {"imul r15, [r15], 3", 4, {0x4d, 0x6b, 0x3f, 0x03}},
    {"cmp rax, rax; cmovz r15, [r15]", 7, {0x48, 0x39, 0xc0, 0x4d, 0x0f, 0x44, 0x3f}},
    {"movzx r15d, byte ptr [r15]", 4, {0x45, 0x0f, 0xb6, 0x3f}},
    {"crc32 r15, qword ptr [r15]", 6, {0xf2, 0x4d, 0x0f, 0x38, 0xf1, 0x3f}},
    {"cmp r15, [rip+0x200]", 7, {0x4c, 0x3b, 0x3d, 0x00, 0x02, 0x00, 0x00}},
    {"mov r15, [rip->far]", 7, {0x4c, 0x8b, 0x3d, 0x09, 0xf0, 0xff, 0x77}},
    {"push qword ptr [r15]", 3, {0x41, 0xff, 0x37}},
    {"pop qword ptr [r15+8]", 4, {0x41, 0x8f, 0x47, 0x08}},
    {"movq xmm15, r15", 5, {0x66, 0x4d, 0x0f, 0x6e, 0xff}},
    {"movaps xmm15, [r15]", 4, {0x45, 0x0f, 0x28, 0x3f}},
    {"pextrq r15, xmm1, 1", 7, {0x66, 0x49, 0x0f, 0x3a, 0x16, 0xcf, 0x01}},
    {"vmovdqu ymm15, [r15+r15]", 6, {0xc4, 0x01, 0x7e, 0x6f, 0x3c, 0x3f}},
    {"shlx r15, [r15], r15", 5, {0xc4, 0x42, 0x81, 0xf7, 0x3f}},
    {"andn rax, r15, [rbx]", 5, {0xc4, 0xe2, 0x80, 0xf2, 0x03}},
    {"rorx r15, r15, 3", 6, {0xc4, 0x43, 0xfb, 0xf0, 0xff, 0x03}},
    {"mulx r15, rax, r15", 5, {0xc4, 0x42, 0xfb, 0xf6, 0xff}},
    {"blsr r15, r15", 5, {0xc4, 0xc2, 0x80, 0xf3, 0xcf}},
    {"div r15", 3, {0x49, 0xf7, 0xf7}},
    {"mov r15d, eax", 3, {0x41, 0x89, 0xc7}},
    {"add r15d, 1", 4, {0x41, 0x83, 0xc7, 0x01}},
    {"inc r15d", 3, {0x41, 0xff, 0xc7}},
    {"neg r15", 3, {0x49, 0xf7, 0xdf}},
    {"shl r15, cl", 3, {0x49, 0xd3, 0xe7}},
    {"cmp rax, rax; sete r15b", 7, {0x48, 0x39, 0xc0, 0x41, 0x0f, 0x94, 0xc7}},
    {"imul rax, r15, 5", 4, {0x49, 0x6b, 0xc7, 0x05}},
    {"cmp rax, rax; cmovz rax, r15", 7, {0x48, 0x39, 0xc0, 0x49, 0x0f, 0x44, 0xc7}},
    {"add r15, rax (03)", 3, {0x4c, 0x03, 0xf8}},
    {"sub r15w, ax", 4, {0x66, 0x41, 0x29, 0xc7}},
    {"test r15d, r15d", 3, {0x45, 0x85, 0xff}},
    {"xor r15d, r15d", 3, {0x45, 0x31, 0xff}},
    {"lea r15, [rax+1]", 4, {0x4c, 0x8d, 0x78, 0x01}},
    {"mov r15d, 0x80000000", 6, {0x41, 0xbf, 0x00, 0x00, 0x00, 0x80}},
    {"movd r15d, xmm1", 5, {0x66, 0x41, 0x0f, 0x7e, 0xcf}},
    {"pextrd r15d, xmm1, 1", 7, {0x66, 0x41, 0x0f, 0x3a, 0x16, 0xcf, 0x01}},
    {"pinsrq xmm1, r15, 1", 7, {0x66, 0x49, 0x0f, 0x3a, 0x22, 0xcf, 0x01}},
    {"cvtsi2sd xmm1, r15", 5, {0xf2, 0x49, 0x0f, 0x2a, 0xcf}},
    {"bts r15, 40", 5, {0x49, 0x0f, 0xba, 0xef, 0x28}},
    {"bt r15, rax", 4, {0x49, 0x0f, 0xa3, 0xc7}},
    {"shld r15, rax, 5", 5, {0x49, 0x0f, 0xa4, 0xc7, 0x05}},
    {"xadd r15d, eax", 4, {0x41, 0x0f, 0xc1, 0xc7}},
    {"call r15", 3, {0x41, 0xff, 0xd7}},
    {"jmp qword ptr [r15+8]", 4, {0x41, 0xff, 0x67, 0x08}},
    {"call qword ptr [rbx+r15*8]", 4, {0x42, 0xff, 0x14, 0xfb}},
    {"jmp qword ptr [rsp+r15*1-0x40000]", 8, {0x42, 0xff, 0xa4, 0x3c, 0x00, 0x00, 0xfc, 0xff}},
    // The reg window's operands: with a REX they had not (none can be added to AH .. BH), a SIB, a
    // VEX of three bytes, or through a borrowed register.
    {"mov ah, [rbx]", 2, {0x8a, 0x23}},
    {"mov [rbx], ch", 2, {0x88, 0x2b}},
    {"mov al, [rbx+rcx*2]", 3, {0x8a, 0x04, 0x4b}},
    {"mov rax, [r12]", 4, {0x49, 0x8b, 0x04, 0x24}},
    {"mov rax, [r13]", 4, {0x49, 0x8b, 0x45, 0x00}},
    {"mov rax, [rcx*8+0x10040000]", 8, {0x48, 0x8b, 0x04, 0xcd, 0x00, 0x00, 0x04, 0x10}},
    {"mov eax, [ebx+8]", 4, {0x67, 0x8b, 0x43, 0x08}},
    {"vmovdqu ymm0, [rbx+rcx*8+32]", 6, {0xc5, 0xfe, 0x6f, 0x44, 0xcb, 0x20}},
    {"vmovdqu ymm8, [rbx]", 4, {0xc5, 0x7e, 0x6f, 0x03}},
};

static uint64_t rdfsbase(void) {
    uint64_t base;
    __asm__ volatile("rdfsbase %0" : "=r"(base));
    return base;
}
static void wrgsbase(uint64_t base) { __asm__ volatile("wrgsbase %0" ::"r"(base) : "memory"); }

static unsigned char *translate_case(const unsigned char *insn, size_t len, int window) {
    X86TranslateRequest req = {
        .bytes = insn,
        .max_bytes = len,
        .guest_rip = CASE_RIP,
        .shadow_base = (uintptr_t)code,
        .indirect_tramp = (uintptr_t)test_exit,
        .direct_tramp = (uintptr_t)test_exit,
        .syscall_tramp = (uintptr_t)test_exit,
        .trap_tramp = (uintptr_t)test_exit,
        .learn_tramp = (uintptr_t)test_exit,
        // A window's block finds the thread's state without GS (window.h), but a slot or reg window's.
        .exit_tramp = window == X86_WINDOW_LINEAR || window == X86_WINDOW_CHUNKED ? harness_exit_window_tramp()
                                                                                  : harness_exit_tramp(),
        .trap_exit_tramp = window == X86_WINDOW_LINEAR || window == X86_WINDOW_CHUNKED
                               ? harness_trap_exit_window_tramp()
                               : harness_trap_exit_tramp(),
        .table_slot = (uintptr_t)code + CODE_BYTES - 8,
        .shared_cells_slot = (uintptr_t)code + CODE_BYTES - 8,
        .cell_top = (uintptr_t)code + CODE_BYTES - 8,
        .immutable = 1,
        .window = window,
        .window_shift = SHIFT,
        .window_slot = HARNESS_WINDOW_SLOT,
    };
    X86TranslateResult result;
    memset(&result, 0, sizeof result);
    if (x86_64_translate_block(&req, &result)) return NULL;
    memcpy(code, result.code, result.code_bytes);
    free(result.code);
    return code + X86_BLOCK_HEADER_BYTES;
}

typedef struct {
    int faulted;
    uint64_t exit_rip;
    TestRegs regs;
} Outcome;

static void protect_ordinary(int access) {
    mprotect(ordinary, REGION, access);
    mprotect(ordinary_far, FAR_BYTES, access);
}

// Runs the instruction in one mode (X86_WINDOW_*), from the registers and memory every run starts
// from.
static void run_bytes(const unsigned char *bytes, size_t len, int window, Outcome *out) {
    if (window) windowed = memory_of[window], windowed_far = far_of[window];
    memcpy(memory_of[window], start_memory, REGION);
    memcpy(far_of[window], start_memory, FAR_BYTES);
    reset();
    for (unsigned r = 0; r < 16; ++r) test_regs_in.gpr[r] = GUEST + 0x40000 + 0x1000 * r;
    test_regs_in.gpr[RCX] = 16; // a count for REP
    test_regs_in.gpr[RAX] = GUEST + 0x40000 + 0x7f;
    test_regs_in.gpr[RBP] = GUEST_SP + 0x400;
    test_regs_in.gpr[RSP] = (uint64_t)((int64_t)GUEST_SP + stack_delta[window]);
    state.fs_base = GUEST + 0x90000;
    memset(out, 0, sizeof *out);
    unsigned char *entry = translate_case(bytes, len, window);
    if (!entry) { // a run that compares nothing passes nothing
        fprintf(stderr, "a block of %zu bytes does not translate in mode %d\n", len, window);
        ++check_failures;
        out->faulted = -1;
        return;
    }
    test_entry = (uintptr_t)entry;
    window_state = &state;
    if (sigsetjmp(fault_env, 1)) {
        wrgsbase((uintptr_t)&thread_block);
        protect_ordinary(PROT_READ | PROT_WRITE);
        out->faulted = 1;
        return;
    }
    // The ordinary run's memory is out of reach meanwhile: a window's access that missed the window
    // faults rather than finding the same bytes there.
    if (window) protect_ordinary(PROT_NONE), wrgsbase(gs_of[window]);
    // The reg window's r15 is the base, the guest's in its word (the dispatcher's way in).
    if (window == X86_WINDOW_REG) {
        thread_block.window_words[X86_WINDOW_WORD_R15 / 8] = test_regs_in.gpr[R15];
        test_regs_in.gpr[R15] = WINDOW;
    }
    test_run_block();
    if (window) wrgsbase((uintptr_t)&thread_block), protect_ordinary(PROT_READ | PROT_WRITE);
    out->exit_rip = test_exit_rip;
    out->regs = test_regs_out;
    if (window == X86_WINDOW_REG) {
        if (out->regs.gpr[R15] != WINDOW) {
            fprintf(stderr, "the reg window's block left r15 %#llx, not the base\n", (unsigned long long)out->regs.gpr[R15]);
            ++check_failures;
        }
        out->regs.gpr[R15] = thread_block.window_words[X86_WINDOW_WORD_R15 / 8];
    }
    out->regs.gpr[RSP] = (uint64_t)((int64_t)out->regs.gpr[RSP] - stack_delta[window]);
}

// The chunked window: its tables (arch/window.h), at a reservation of the reverse table and the delta
// table with its guard, GUEST's and FAR's chunks at slots of their own, and a slot that faults for
// every other chunk. 0, or -1 when the host has no room.
static int chunked_window(void) {
    const uint64_t chunk = UINT64_C(1) << SHIFT, chunks = UINT64_C(1) << (GUEST_WINDOW_ADDRESS_BITS - SHIFT);
    const uint64_t reverse_bytes = UINT64_C(8) << (GUEST_WINDOW_HOST_BITS - SHIFT);
    const uint64_t delta_bytes = GUEST_WINDOW_DELTA_ENTRIES * 8;
    unsigned char *tables = mmap(NULL, reverse_bytes + delta_bytes, PROT_NONE,
                                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (tables == MAP_FAILED || mprotect(tables, reverse_bytes + chunks * 8 + 8, PROT_READ | PROT_WRITE)) return -1;
    int64_t *reverse = (int64_t *)(void *)tables, *delta = (int64_t *)(void *)(tables + reverse_bytes);
    // Slots, each a chunk aligned to one, GUEST's and FAR's, apart; every other chunk's entry
    // GUEST_WINDOW_NO_CHUNK, which faults.
    unsigned char *slots = mmap(NULL, 4 * chunk, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (slots == MAP_FAILED) return -1;
    uintptr_t first = ((uintptr_t)slots + chunk - 1) & ~(uintptr_t)(chunk - 1);
    uintptr_t guest_slot = first, far_slot = first + 2 * chunk;
    for (uint64_t c = 0; c <= chunks; ++c) delta[c] = GUEST_WINDOW_NO_CHUNK;
    for (uint64_t h = 0; h < reverse_bytes / 8; ++h) reverse[h] = GUEST_WINDOW_NO_CHUNK;
    // FAR's slot holds the chunk with FAR at its offset in it, GUEST's likewise.
    delta[GUEST >> SHIFT] = (int64_t)guest_slot - (int64_t)(GUEST & ~(chunk - 1));
    delta[FAR >> SHIFT] = (int64_t)far_slot - (int64_t)((uint64_t)FAR & ~(chunk - 1));
    reverse[guest_slot >> SHIFT] = -delta[GUEST >> SHIFT];
    reverse[far_slot >> SHIFT] = -delta[FAR >> SHIFT];
    unsigned char *guest = (unsigned char *)(uintptr_t)(GUEST + delta[GUEST >> SHIFT]);
    unsigned char *far = (unsigned char *)(uintptr_t)(FAR + delta[FAR >> SHIFT]);
    if (mprotect(guest, REGION, PROT_READ | PROT_WRITE) || mprotect(far, FAR_BYTES, PROT_READ | PROT_WRITE)) return -1;
    memory_of[X86_WINDOW_CHUNKED] = guest;
    far_of[X86_WINDOW_CHUNKED] = far;
    stack_delta[X86_WINDOW_CHUNKED] = delta[GUEST >> SHIFT];
    gs_of[X86_WINDOW_CHUNKED] = (uintptr_t)delta;
    return 0;
}

// Whether guest memory is the same in both runs, but for the engine's own: what lies below the
// guest's red zone, where each mode keeps registers it borrows (window.c, the staging slots).
// Memory below the red zone is free: the stack below where the runs start, and below where they
// end, where the block's exit stub and its trampoline left the stub's return address and what they
// set aside (shadow_emit.c, emit_handover_stub), addresses of code that differs between the modes.
static int same_memory(uint64_t rsp) {
    size_t free_from = GUEST_SP - 0x1000 - GUEST, free_to = GUEST_SP - 128 - GUEST;
    for (size_t at = 0; at < REGION; ++at) {
        uint64_t address = GUEST + at;
        if ((at >= free_from && at < free_to) || (address >= rsp - 160 && address < rsp - 128)) continue;
        if (ordinary[at] != windowed[at]) return 0;
    }
    return !memcmp(ordinary_far, windowed_far, FAR_BYTES);
}

static const char *const mode_names[MODES] = {"", " (linear)", " (chunked)", " (slot)", " (reg)"};

static void check_case_in(size_t i, int mode) {
    Outcome plain, window;
    run_bytes(cases[i].bytes, cases[i].len, 0, &plain);
    run_bytes(cases[i].bytes, cases[i].len, mode, &window);
    // A fault's signal frame is on the stack it interrupted: memory is compared when neither did.
    int same = plain.faulted == window.faulted && plain.exit_rip == window.exit_rip &&
               !memcmp(&plain.regs, &window.regs, sizeof plain.regs) &&
               (plain.faulted || same_memory(plain.regs.gpr[RSP]));
    if (same) return;
    fprintf(stderr, "%s%s: the window's run differs:", cases[i].text, mode_names[mode]);
    if (plain.faulted != window.faulted) fprintf(stderr, " fault %d against %d", window.faulted, plain.faulted);
    for (unsigned r = 0; r < 16; ++r)
        if (plain.regs.gpr[r] != window.regs.gpr[r])
            fprintf(stderr, " r%u %#llx against %#llx", r, (unsigned long long)window.regs.gpr[r],
                    (unsigned long long)plain.regs.gpr[r]);
    for (size_t at = 0; at < REGION; ++at)
        if (ordinary[at] != windowed[at]) {
            fprintf(stderr, " memory at %#zx", GUEST + at);
            break;
        }
    fprintf(stderr, "\n");
    ++check_failures;
}

static void check_case(size_t i) {
    check_case_in(i, X86_WINDOW_LINEAR);
    check_case_in(i, X86_WINDOW_CHUNKED);
    check_case_in(i, X86_WINDOW_SLOT);
    check_case_in(i, X86_WINDOW_REG);
}

// ---- Random instructions -------------------------------------------------------------------------

// One instruction of a seeded generator's bytes that runs the same way twice: no branch, no system
// instruction (the translator's), nothing that reads the time, randomness or the CPU's identity,
// nothing that names RSP (whose arithmetic has the host's flags in a window: window.h), no STD
// (the harness's C code runs with the flags the block leaves), and no
// fs:/gs: (the guest's segment bases are the state's).
static uint64_t rng = 0x9e3779b97f4a7c15u;
static uint64_t next_random(void) {
    rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
    return rng;
}

static int usable(const unsigned char *b, const X86Decoded *d) {
    if (d->len > 13 || d->has_fs || d->has_gs || x86_insn_system(d) != X86_SYSTEM_NONE) return 0;
    // A string instruction or XLAT with 32-bit addresses: the window mode does not place it (SIGILL).
    if (d->has_67 && !d->has_vex && d->map == 0 && ((d->opcode >= 0xa4u && d->opcode <= 0xafu) || d->opcode == 0xd7u))
        return 0;
    // An operand based on RSP is the host's (arch/window.h): one that leaves the stack, by an index
    // (a guest address in it), a 32-bit address size or a displacement beyond the region, leaves
    // the window's piece of the host's too, which no compiled code does.
    if (d->has_modrm && (d->modrm >> 6) != 3 && mem_base(d) == 4) {
        int32_t disp = d->disp_size == 1 ? (int8_t)b[d->disp_pos] : 0;
        if (d->disp_size == 4) memcpy(&disp, b + d->disp_pos, 4);
        if (d->has_67 || (((d->sib >> 3) & 7u) | ((d->ext & 2u) << 2)) != 4 || disp > 0x10000 || disp < -0x10000)
            return 0;
    }
    if (d->has_modrm && (modrm_reg(d) == 4 || ((d->modrm >> 6) == 3 && ((d->modrm & 7u) | (d->ext & 1u) << 3) == 4u)))
        return 0;
    if (d->has_vex && d->vvvv == 4) return 0;
    if (d->map == 0) {
        uint8_t op = d->opcode;
        if ((op >= 0x70u && op <= 0x7fu) || (op >= 0xe0u && op <= 0xe3u) || op == 0xe8u || op == 0xe9u || op == 0xebu ||
            op == 0xc2u || op == 0xc3u || op == 0xcau || op == 0xcbu || op == 0xcfu || op == 0xc8u || op == 0x9cu ||
            op == 0x9du || (op >= 0x50u && op <= 0x5fu) || op == 0xffu || op == 0x8fu || op == 0x94u ||
            op == 0xbcu || op == 0xccu || op == 0xcdu || op == 0xf4u || op == 0x6cu || op == 0x6du || op == 0x6eu ||
            op == 0x6fu || op == 0x60u || op == 0x61u || op == 0xd6u || op == 0xfdu)
            return 0;
        if (op == 0xc7u && d->has_modrm && d->modrm == 0xf8u) return 0; // xbegin
        if (op == 0xc8u && d->has_66) return 0; // 16-bit ENTER: not placed (SIGILL)
        // FLDENV, FLDCW, FRSTOR: x87 control state from memory, whose unmasked exceptions come at the
        // next x87 instruction, wherever that is.
        if (d->has_modrm && (d->modrm >> 6) != 3 && ((op == 0xd9u && ((d->modrm >> 3) & 7u) >= 4u &&
                                                      ((d->modrm >> 3) & 7u) <= 5u) ||
                                                     (op == 0xddu && ((d->modrm >> 3) & 7u) == 4u)))
            return 0;
    }
    if (d->map == 1) {
        uint8_t op = d->opcode;
        if ((op >= 0x80u && op <= 0x8fu) || op == 0x31u || op == 0xa2u || op == 0x05u || op == 0x0bu || op == 0x01u ||
            op == 0x00u || op == 0xc7u || op == 0xaeu || op == 0x07u || op == 0x34u || op == 0x35u || op == 0x33u ||
            op == 0x0du || op == 0x18u || op == 0x1eu || op == 0x37u || op == 0xa0u || op == 0xa1u || op == 0xa8u ||
            op == 0xa9u)
            return 0;
    }
    return 1;
}

// With `r15`, the bytes favour r15 (the reg window's, X86_WINDOW_REG): a REX first, whose R, X and B
// are mostly set, and a ModRM whose reg, r/m and a SIB's base and index are mostly 7; only in the
// modes from first_mode to last_mode.
static void fuzz(size_t count, int r15, int first_mode, int last_mode) {
    unsigned char bytes[16];
    size_t tried = 0, run = 0;
    while (run < count && tried < count * 1000) {
        ++tried;
        for (size_t i = 0; i < sizeof bytes; i += 8) {
            uint64_t word = next_random();
            memcpy(bytes + i, &word, 8);
        }
        if (r15) {
            uint64_t bits = next_random();
            bytes[0] = (unsigned char)(0x40u | (bits & 8u) | ((bits >> 4) & 3u ? 7u : (unsigned)(bits >> 8) & 7u));
            X86Decoded first;
            if (!x86_decode(bytes, sizeof bytes, &first) && first.has_modrm) {
                if ((bits >> 12) & 1u) bytes[first.modrm_pos] |= 0x38u;
                if (((bits >> 13) & 3u) && (bytes[first.modrm_pos] & 7u) != 4u && (bytes[first.modrm_pos] & 0xc7u) != 5u)
                    bytes[first.modrm_pos] |= 7u;
                if (first.has_sib && ((bits >> 15) & 1u)) bytes[first.modrm_pos + 1] |= 0x07u;
                if (first.has_sib && ((bits >> 16) & 1u)) bytes[first.modrm_pos + 1] |= 0x38u;
            }
        }
        X86Decoded d;
        if (x86_decode(bytes, sizeof bytes, &d) || !usable(bytes, &d)) continue;
        ++run;
        // cmp rax, rax and fninit first: the instruction finds the same flags and x87 state in both runs.
        unsigned char block[5 + sizeof bytes] = {0x48, 0x39, 0xc0, 0xdb, 0xe3};
        memcpy(block + 5, bytes, d.len);
        Outcome plain, window;
        run_bytes(block, 5 + d.len, 0, &plain);
        for (int mode = first_mode; mode <= last_mode; ++mode) {
            run_bytes(block, 5 + d.len, mode, &window);
            if (plain.faulted == window.faulted && plain.exit_rip == window.exit_rip &&
                !memcmp(&plain.regs, &window.regs, sizeof plain.regs) &&
                (plain.faulted || same_memory(plain.regs.gpr[RSP])))
                continue;
            fprintf(stderr, "random%s:", mode_names[mode]);
            for (size_t i = 0; i < d.len; ++i) fprintf(stderr, " %02x", bytes[i]);
            fprintf(stderr, ": the window's run differs (fault %d against %d)\n", window.faulted, plain.faulted);
            ++check_failures;
        }
    }
    printf("%zu random instructions\n", run);
}

int main(void) {
    if (!(getauxval(AT_HWCAP2) & 2)) { // HWCAP2_FSGSBASE
        printf("skipped: no FSGSBASE\n");
        return 0;
    }
    if (harness_init(NULL)) return 1;
    // Faults are taken on a stack of their own: the guest's may be anything.
    static unsigned char signal_stack[1 << 16];
    stack_t alternate = {.ss_sp = signal_stack, .ss_size = sizeof signal_stack};
    struct sigaction action = {.sa_handler = on_fault, .sa_flags = SA_ONSTACK};
    sigemptyset(&action.sa_mask);
    if (sigaltstack(&alternate, NULL) || sigaction(SIGSEGV, &action, NULL) || sigaction(SIGBUS, &action, NULL) ||
        sigaction(SIGILL, &action, NULL) || sigaction(SIGFPE, &action, NULL) || sigaction(SIGTRAP, &action, NULL)) {
        perror("sigaltstack");
        return 1;
    }
    ordinary = mmap((void *)(uintptr_t)GUEST, REGION, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    unsigned char *windowed = mmap((void *)(WINDOW + GUEST), REGION, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    ordinary_far = mmap((void *)(uintptr_t)FAR, FAR_BYTES, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    unsigned char *windowed_far = mmap((void *)(WINDOW + FAR), FAR_BYTES, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (ordinary != (void *)(uintptr_t)GUEST || windowed != (void *)(WINDOW + GUEST) ||
        ordinary_far != (void *)(uintptr_t)FAR || windowed_far != (void *)(WINDOW + FAR)) {
        perror("mmap");
        return 1;
    }
    memory_of[X86_WINDOW_NONE] = ordinary, far_of[X86_WINDOW_NONE] = ordinary_far;
    memory_of[X86_WINDOW_LINEAR] = windowed, far_of[X86_WINDOW_LINEAR] = windowed_far;
    stack_delta[X86_WINDOW_LINEAR] = (int64_t)WINDOW;
    gs_of[X86_WINDOW_LINEAR] = WINDOW;
    // The slot window's: the linear one's memory, its base in the thread block's slot.
    memory_of[X86_WINDOW_SLOT] = windowed, far_of[X86_WINDOW_SLOT] = windowed_far;
    stack_delta[X86_WINDOW_SLOT] = (int64_t)WINDOW;
    gs_of[X86_WINDOW_SLOT] = (uintptr_t)&thread_block;
    thread_block.window_words[X86_WINDOW_WORD_BASE / 8] = WINDOW;
    // The reg window's: the same, with GS the thread block.
    memory_of[X86_WINDOW_REG] = windowed, far_of[X86_WINDOW_REG] = windowed_far;
    stack_delta[X86_WINDOW_REG] = (int64_t)WINDOW;
    gs_of[X86_WINDOW_REG] = (uintptr_t)&thread_block;
    if (chunked_window()) {
        perror("chunked window");
        return 1;
    }
    init_start_memory();
    x86_window_state_offset = (int32_t)((intptr_t)&window_state - (intptr_t)rdfsbase());
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) check_case(i);
    fuzz(5000, 0, X86_WINDOW_LINEAR, X86_WINDOW_REG);
    fuzz(5000, 1, X86_WINDOW_REG, X86_WINDOW_REG);
    printf("%zu instructions\n", sizeof(cases) / sizeof(cases[0]));
    return check_result();
}
