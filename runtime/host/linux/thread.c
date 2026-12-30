// The per-thread block shared by the Linux engines, and the host's part of kicks
// (host/linux/engine.h).

#include "engine.h"
#include "host/posix/errno_map.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

enum { SIGNAL_STACK_BYTES = 256 * 1024 };

static __thread LinuxGuestThread *current;

int linux_thread_prepare(LinuxGuestThread *thread) {
    thread->self = thread;
    current = thread;
    if (thread->signal_stack.ss_sp) return 0; // prepared by an engine that then could not attach
    // Signals that arrive in guest code must not run on the guest's stack.
    void *stack = malloc(SIGNAL_STACK_BYTES);
    if (!stack) return -LINUX_ENOMEM;
    thread->signal_stack = (stack_t){.ss_sp = stack, .ss_size = SIGNAL_STACK_BYTES};
    if (sigaltstack(&thread->signal_stack, NULL)) {
        free(stack);
        current = NULL;
        return -LINUX_ENOMEM;
    }
    return 0;
}

void linux_thread_release(LinuxGuestThread *thread) {
    if (!thread->signal_stack.ss_sp) return; // never prepared
    stack_t off = {.ss_flags = SS_DISABLE};
    sigaltstack(&off, NULL);
    free(thread->signal_stack.ss_sp);
    thread->signal_stack = (stack_t){0};
    if (current == thread) current = NULL;
}

void linux_thread_forget(LinuxGuestThread *thread) {
    free(thread->signal_stack.ss_sp);
    thread->signal_stack = (stack_t){0};
}

LinuxGuestThread *linux_thread_current(void) { return current; }

// What a kick carries as its value, from this process: the address of this object.
static const char kick_mark;

void linux_thread_kick(LinuxGuestThread *thread) {
    atomic_store(&thread->interrupted, 1);
    linux_thread_send_kick(thread);
}

void linux_thread_send_kick(LinuxGuestThread *thread) {
    if (atomic_exchange(&thread->kick_sent, 1)) return;
    siginfo_t info = {.si_signo = LINUX_KICK_SIGNAL, .si_code = SI_QUEUE};
    info.si_pid = getpid();
    info.si_uid = getuid();
    info.si_value.sival_ptr = (void *)&kick_mark;
    if (syscall(SYS_rt_tgsigqueueinfo, getpid(), thread->tid, LINUX_KICK_SIGNAL, &info))
        atomic_store(&thread->kick_sent, 0); // the thread is gone, or the queue is full
}

int linux_thread_is_kick(LinuxGuestThread *thread, const siginfo_t *info) {
    if (info->si_code != SI_QUEUE || info->si_pid != getpid() || info->si_value.sival_ptr != &kick_mark) return 0;
    if (thread) atomic_store(&thread->kick_sent, 0);
    return 1;
}

// linux_host_call(interrupted, number, args): the system call, unless *interrupted is set when it
// is about to start. A kick between the check and the system call instruction moves the thread to
// linux_host_call_cancel (linux_thread_steer_host_call); one during the call makes it fail with
// EINTR, since the kick's handler has no SA_RESTART.
long linux_host_call(const _Atomic uint32_t *interrupted, long number, const uint64_t args[6])
    __attribute__((visibility("hidden")));
extern const char linux_host_call_check[], linux_host_call_done[], linux_host_call_cancel[]
    __attribute__((visibility("hidden")));
#if defined(__aarch64__)
__asm__(".pushsection .text\n"
        ".globl linux_host_call, linux_host_call_check, linux_host_call_done, linux_host_call_cancel\n"
        ".hidden linux_host_call, linux_host_call_check, linux_host_call_done, linux_host_call_cancel\n"
        ".type linux_host_call, @function\n"
        "linux_host_call:\n"
        "    mov x9, x0\n"
        "    mov x8, x1\n"
        "    mov x10, x2\n"
        "    ldp x0, x1, [x10, #0]\n"
        "    ldp x2, x3, [x10, #16]\n"
        "    ldp x4, x5, [x10, #32]\n"
        "linux_host_call_check:\n"
        "    ldr w11, [x9]\n"
        "    cbnz w11, linux_host_call_cancel\n"
        "    svc #0\n"
        "linux_host_call_done:\n"
        "    ret\n"
        "linux_host_call_cancel:\n"
        "    mov x0, #-4\n"
        "    ret\n"
        ".popsection");
#else
__asm__(".pushsection .text\n"
        ".globl linux_host_call, linux_host_call_check, linux_host_call_done, linux_host_call_cancel\n"
        ".hidden linux_host_call, linux_host_call_check, linux_host_call_done, linux_host_call_cancel\n"
        ".type linux_host_call, @function\n"
        "linux_host_call:\n"
        "    mov %rsi, %rax\n"
        "    mov %rdi, %rcx\n"
        "    mov %rdx, %r11\n"
        "    mov (%r11), %rdi\n"
        "    mov 8(%r11), %rsi\n"
        "    mov 16(%r11), %rdx\n"
        "    mov 24(%r11), %r10\n"
        "    mov 32(%r11), %r8\n"
        "    mov 40(%r11), %r9\n"
        "linux_host_call_check:\n"
        "    cmpl $0, (%rcx)\n"
        "    jne linux_host_call_cancel\n"
        "    syscall\n"
        "linux_host_call_done:\n"
        "    ret\n"
        "linux_host_call_cancel:\n"
        "    mov $-4, %rax\n" // -EINTR
        "    ret\n"
        ".popsection");
#endif

long linux_thread_host_call(LinuxGuestThread *thread, long number, const uint64_t args[6]) {
    return linux_host_call(&thread->interrupted, number, args);
}

void linux_thread_steer_host_call(void *context) {
#if defined(__aarch64__)
    uintptr_t pc = (uintptr_t)((ucontext_t *)context)->uc_mcontext.pc;
    if (pc >= (uintptr_t)linux_host_call_check && pc < (uintptr_t)linux_host_call_done)
        ((ucontext_t *)context)->uc_mcontext.pc = (uintptr_t)linux_host_call_cancel;
#else
    greg_t *pc = &((ucontext_t *)context)->uc_mcontext.gregs[REG_RIP];
    if ((uintptr_t)*pc >= (uintptr_t)linux_host_call_check && (uintptr_t)*pc < (uintptr_t)linux_host_call_done)
        *pc = (greg_t)(uintptr_t)linux_host_call_cancel;
#endif
}
