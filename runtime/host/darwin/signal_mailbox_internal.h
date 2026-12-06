#ifndef VMIA_DARWIN_SIGNAL_MAILBOX_INTERNAL_H
#define VMIA_DARWIN_SIGNAL_MAILBOX_INTERNAL_H

#include "abi/x86_64/ptrace.h"
#include "core/task/ptrace.h"

enum { DARWIN_MAILBOX_MEMBERS = 1024 };

typedef enum {
    DARWIN_PTRACE_READ_IDLE,
    DARWIN_PTRACE_READ_REQUESTED,
    DARWIN_PTRACE_READ_DONE,
} DarwinPtraceReadPhase;

// Fork shares the registry among the workers of one guest. Every reference to a
// thread across workers uses its membership identity, never an address or bare host PID.
typedef struct DarwinMailboxMember {
    int32_t pid, tid, parent, session, group;
    uint64_t identity;
    KernelPtraceCredentials credentials;
    int dumpable;
    KernelPtraceStop trace;
    LinuxX86PtraceRegs registers;
    struct {
        DarwinPtraceReadPhase phase;
        uint64_t address, word;
        int result;
    } read;
} DarwinMailboxMember;

// Caller holds its local guest SIGNAL lock. No process-local locks can be taken
// while holding the mailbox lock.
void darwin_mailbox_lock(void);
void darwin_mailbox_unlock(void);
DarwinMailboxMember *darwin_mailbox_members(void);
DarwinMailboxMember *darwin_mailbox_member(int32_t tid);
uint32_t darwin_mailbox_generation(void);
int darwin_mailbox_has_tracees(void);
void darwin_mailbox_tracees_changed(int delta);
void darwin_mailbox_changed(void);
void darwin_mailbox_wait(uint32_t seen, uint64_t timeout_ns);

#endif
