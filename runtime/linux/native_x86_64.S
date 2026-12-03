// Entry into guest code and signal entry for the Linux x86-64 native engine (linux/native.h).

    .text

// _Noreturn void linux_native_enter(uint64_t entry, uint64_t sp, uint64_t fs)
//
// Linux starts a process with every general register zero except RSP; RDX may hold a function
// for atexit, and zero means none.
    .globl linux_native_enter
    .type linux_native_enter, @function
linux_native_enter:
    wrfsbase %rdx
    mov %rsi, %rsp
    mov %rdi, %r11
    xor %eax, %eax
    xor %ebx, %ebx
    xor %ecx, %ecx
    xor %edx, %edx
    xor %esi, %esi
    xor %edi, %edi
    xor %ebp, %ebp
    xor %r8d, %r8d
    xor %r9d, %r9d
    xor %r10d, %r10d
    xor %r12d, %r12d
    xor %r13d, %r13d
    xor %r14d, %r14d
    xor %r15d, %r15d
    push %r11
    xor %r11d, %r11d
    ret
    .size linux_native_enter, .-linux_native_enter

// void linux_native_signal_entry(int signal, siginfo_t *info, void *context)
//
// Installed as the handler of every signal the engine catches. A signal that interrupts guest
// code arrives with the guest's FS base, and the C handler needs the host's (its TLS). The GS
// base points to the thread's LinuxGuestThread: offset 0 is the host FS base, offset 8 the
// guest's. The kernel does not restore the FS base at sigreturn, so this stub puts the guest's
// back, taking it from the thread block: a system call (arch_prctl) may have changed it.
    .globl linux_native_signal_entry
    .type linux_native_signal_entry, @function
linux_native_signal_entry:
    rdgsbase %rax
    test %rax, %rax
    jz 1f                       // not a guest thread
    rdfsbase %r11
    cmp (%rax), %r11
    je 1f                       // interrupted host code: FS is already the host's
    mov %r11, 8(%rax)
    mov (%rax), %r11
    wrfsbase %r11
    push %rax                   // also aligns the stack for the call
    call linux_native_signal
    pop %rax
    mov 8(%rax), %r11
    wrfsbase %r11
    ret
1:
    jmp linux_native_signal
    .size linux_native_signal_entry, .-linux_native_signal_entry

    .section .note.GNU-stack,"",@progbits
