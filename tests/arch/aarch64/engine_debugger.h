// The debugger's all-stop of core (core/task/sys_signal.h), which engine/shadow/gdb_rsp.c calls:
// tests that start no debugger session leave engine_debugger_session NULL and abort if reached;
// tests that exercise all-stop install a session to track stop/thread-list/resume calls.
#ifndef TESTS_ARCH_AARCH64_ENGINE_DEBUGGER_H
#define TESTS_ARCH_AARCH64_ENGINE_DEBUGGER_H

#include "core/task/sys_signal.h"

#include <stdio.h>
#include <stdlib.h>

typedef struct {
    int stop_calls;
    int resume_calls;
    size_t thread_count;
    KernelTask *threads[8];
    GuestContext *regs[8];
} EngineDebuggerSession;

static EngineDebuggerSession *engine_debugger_session;

static __attribute__((noreturn)) void engine_debugger_unexpected(const char *what) {
    fprintf(stderr, "engine test: the debugger's %s was reached without a session\n", what);
    abort();
}

int kernel_debug_stop_others(KernelTask *task, GuestContext *regs) {
    if (!engine_debugger_session) engine_debugger_unexpected("stop");
    ++engine_debugger_session->stop_calls;
    if (engine_debugger_session->thread_count == 0) {
        engine_debugger_session->threads[0] = task;
        engine_debugger_session->regs[0] = regs;
        engine_debugger_session->thread_count = 1;
    }
    return 0;
}
void kernel_debug_threads(KernelTask *task, void (*each)(void *context, KernelTask *thread, GuestContext *regs),
                          void *context) {
    (void)task;
    if (!engine_debugger_session) engine_debugger_unexpected("thread list");
    for (size_t i = 0; i < engine_debugger_session->thread_count; ++i)
        each(context, engine_debugger_session->threads[i], engine_debugger_session->regs[i]);
}
void kernel_debug_resume_others(KernelTask *task) {
    (void)task;
    if (!engine_debugger_session) engine_debugger_unexpected("resume");
    ++engine_debugger_session->resume_calls;
}

#endif
