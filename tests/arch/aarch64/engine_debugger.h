// The debugger's all-stop of core (core/task/sys_signal.h), which engine/shadow/gdb_rsp.c calls:
// these tests link the engine without core and start no debugger session, so it is never reached.
#ifndef TESTS_ARCH_AARCH64_ENGINE_DEBUGGER_H
#define TESTS_ARCH_AARCH64_ENGINE_DEBUGGER_H

#include "core/task/sys_signal.h"

#include <stdio.h>
#include <stdlib.h>

static __attribute__((noreturn)) void engine_debugger_unexpected(const char *what) {
    fprintf(stderr, "engine test: the debugger's %s was reached without a session\n", what);
    abort();
}

int kernel_debug_stop_others(KernelTask *task, GuestContext *regs) {
    (void)task, (void)regs;
    engine_debugger_unexpected("stop");
}
void kernel_debug_threads(KernelTask *task, void (*each)(void *context, KernelTask *thread, GuestContext *regs),
                          void *context) {
    (void)task, (void)each, (void)context;
    engine_debugger_unexpected("thread list");
}
void kernel_debug_resume_others(KernelTask *task) {
    (void)task;
    engine_debugger_unexpected("resume");
}

#endif
