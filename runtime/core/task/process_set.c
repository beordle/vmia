// The guest processes of one host process (process_set.h).

#include "core/task/process_set.h"
#include "core/instance/instance.h"
#include "core/task/sys_signal.h"

#include <stdlib.h>

void kernel_process_set_init(KernelProcessSet *set, KernelProcess *root) {
    *set = (KernelProcessSet){.root = root, .first = root, .count = 1};
    kernel_mutex_init(&set->lock);
    root->set_next = NULL;
}

void kernel_process_set_add(KernelProcessSet *set, KernelProcess *process) {
    kernel_mutex_lock(&set->lock);
    process->set_next = set->first;
    set->first = process;
    ++set->count;
    kernel_mutex_unlock(&set->lock);
}

unsigned kernel_process_set_remove(KernelProcessSet *set, KernelProcess *process) {
    kernel_mutex_lock(&set->lock);
    for (KernelProcess **link = &set->first; *link; link = &(*link)->set_next)
        if (*link == process) {
            *link = process->set_next;
            process->set_next = NULL;
            --set->count;
            break;
        }
    while (set->relaying) {
        kernel_mutex_unlock(&set->lock);
        kernel_mutex_lock(&set->lock);
    }
    unsigned count = set->count;
    kernel_mutex_unlock(&set->lock);
    return count;
}

unsigned kernel_process_set_count(KernelProcessSet *set) {
    kernel_mutex_lock(&set->lock);
    unsigned count = set->count;
    kernel_mutex_unlock(&set->lock);
    return count;
}

int32_t kernel_process_set_other(KernelProcessSet *set, const KernelProcess *process) {
    kernel_mutex_lock(&set->lock);
    int32_t pid = 0;
    for (KernelProcess *other = set->first; other && !pid; other = other->set_next)
        if (other != process) pid = other->pid;
    kernel_mutex_unlock(&set->lock);
    return pid;
}

void kernel_process_set_relay(void *argument) {
    KernelProcessSet *set = argument;
    uint64_t typed = atomic_exchange(&set->terminal_signals, 0);
    uint32_t terminal = atomic_load(&set->terminal);
    kernel_mutex_lock(&set->lock);
    KernelProcess **processes = malloc(set->count * sizeof(*processes));
    size_t count = 0;
    for (KernelProcess *process = set->first; processes && process; process = process->set_next)
        processes[count++] = process;
    ++set->relaying;
    kernel_mutex_unlock(&set->lock);
    for (size_t i = 0; i < count; ++i) {
        KernelProcess *process = processes[i];
        if (typed) { // as kernel_signal_from_terminal does, for the relay to take over
            atomic_store_explicit(&process->terminal, terminal, memory_order_release);
            atomic_fetch_or_explicit(&process->terminal_signals, typed, memory_order_acq_rel);
        }
        kernel_signal_relay(process);
    }
    free(processes);
    kernel_mutex_lock(&set->lock);
    --set->relaying;
    kernel_mutex_unlock(&set->lock);
}

void kernel_process_set_terminal(KernelProcessSet *set, KernelProcess *any, uint32_t terminal, int signal) {
    if (signal < 1 || signal > 64) return;
    atomic_store_explicit(&set->terminal, terminal, memory_order_release);
    atomic_fetch_or_explicit(&set->terminal_signals, UINT64_C(1) << (signal - 1), memory_order_acq_rel);
    if (any && any->instance && any->instance->wake) kernel_wake_ring_self(any->instance->wake);
}
