#ifndef ELF_RUNTIME_ABI_X86_64_CONTEXT_H
#define ELF_RUNTIME_ABI_X86_64_CONTEXT_H

// The x86-64 guest's registers at a safe point (abi/guest_abi.h).

#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef struct GuestContext GuestContext;

struct GuestContext {
    // In the order of Linux's struct sigcontext, which begins with them.
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp, rip, rflags;
    // The engine's XSAVE area (64-byte aligned, standard format), which signal frames copy and
    // sigreturn writes back: the x87, SSE and AVX state.
    unsigned char *xsave;
    size_t xsave_size;
    uint64_t xsave_features; // the components the engine saves and restores (XCR0's, at most)
    uint64_t trapno, error, cr2; // synchronous fault details for Linux's sigcontext
    uint16_t cs, ss, fs, gs;
    uint16_t ds, es; // what IA-32's frames save; 0 where the engine has none to give (a 64-bit thread)
    int compat_mode; // the backend accepts compatibility-mode signal contexts
    uint32_t compat_tls[3][3]; // Linux i386 set_thread_area GDT entries 12..14: base, limit, flags
};

// Copies `from` into `to`, which keeps its own XSAVE area, as large as `from`'s.
static inline void guest_context_copy(GuestContext *to, const GuestContext *from) {
    unsigned char *xsave = to->xsave;
    *to = *from;
    to->xsave = xsave;
    if (from->xsave) memcpy(xsave, from->xsave, from->xsave_size);
}

#endif
