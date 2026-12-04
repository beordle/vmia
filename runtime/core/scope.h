#ifndef ELF_RUNTIME_CORE_SCOPE_H
#define ELF_RUNTIME_CORE_SCOPE_H

// Who shares a kernel object (refactor/07-instance.md, 7.1; refactor/ARCHITECTURE.md, "所有权和作用域").
//
// A guest process is a host process, so an object that lives in one host process's memory is
// copied by fork, not shared. Every kind of open file declares in its KernelFileOps which of
// these it is, and what fork has to do about it (KernelFileOps.after_fork); tests/core/test_scope.c
// holds every table to that, and lists the objects whose scope is narrower than Linux's with
// the reason.
typedef enum {
    // Unset: a table that declares nothing. No table may keep it.
    KSCOPE_NONE = 0,
    // Belongs to one thread.
    KSCOPE_TASK,
    // Belongs to one process: fork gives the child a copy of its own.
    KSCOPE_PROCESS,
    // Belongs to one open file description, which parent and child share after fork, as Linux
    // shares it: a host object that the host's fork or handle inheritance shares.
    KSCOPE_DESCRIPTION,
    // Belongs to the instance: every process of it sees the same object (core/instance/instance.h).
    KSCOPE_INSTANCE,
} KernelScope;

#endif
