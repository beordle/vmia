#ifndef VMIA_CORE_TASK_POLICY_H
#define VMIA_CORE_TASK_POLICY_H

// Asking the calling process's own policy (core/policy.h, where the questions and answers are).

#include "core/linux_errno.h"
#include "core/personality.h"
#include "core/policy.h"
#include "core/task/task.h"

static inline const KernelPolicy *kernel_policy_of(const KernelProcess *process) {
    const KernelPersonality *personality = process ? process->personality : NULL;
    return personality ? personality->policy : NULL;
}

// The calling process's, NULL for none (or outside a guest's call).
static inline const KernelPolicy *kernel_policy_current(void) {
    return kernel_current ? kernel_policy_of(kernel_current->process) : NULL;
}

// The calling process's policy's answers, 0 without one. As a system call returns them:
// kernel_policy_errno.
static inline int kernel_policy_operation(KernelPolicyOp op) {
    const KernelPolicy *policy = kernel_policy_current();
    return policy ? policy->operation(kernel_current->process, op) : 0;
}

static inline int kernel_policy_file(KernelPolicyFileOp op, const KernelPolicyFile *file) {
    const KernelPolicy *policy = kernel_policy_current();
    return policy ? policy->file(kernel_current->process, op, file) : 0;
}

static inline int kernel_policy_shm(KernelPolicyShmOp op, const char *name) {
    const KernelPolicy *policy = kernel_policy_current();
    return policy ? policy->shm(kernel_current->process, op, name) : 0;
}

static inline int kernel_policy_process(int32_t target, KernelPolicyProcessOp op) {
    const KernelPolicy *policy = kernel_policy_current();
    return policy ? policy->process(kernel_current->process, target, op) : 0;
}

static inline int kernel_policy_errno(int answer) { return answer > 0 ? -LINUX_EPERM : answer; }

#endif
