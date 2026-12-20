// What System V IPC and POSIX message queues share (ipc_area.h).

#include "core/ipc/ipc_area.h"
#include "core/linux_errno.h"
#include "core/event/kernel_lock.h"
#include "core/event/park.h"
#include "core/instance/instance.h"
#include "core/task/clock.h"
#include "core/task/task.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

// Where a process finds the records: its instance's, or, without an instance's shared memory, its
// own (made at the first call; its wake-ups stay in the process).
static struct {
    KernelMutex lock;
    _Atomic int ready;
    KernelSysvArea *area;
    KernelWake wake;
} own;

int kernel_ipc_space(Instance *instance, KernelIpcSpace *space) {
    if (instance && instance->sysv) {
        *space = (KernelIpcSpace){.area = instance->sysv, .instance = instance, .table = instance->processes,
                         .wake = instance->wake};
        return 0;
    }
    if (!atomic_load_explicit(&own.ready, memory_order_acquire)) {
        static _Atomic int claimed;
        if (atomic_exchange(&claimed, 1)) {
            while (!atomic_load_explicit(&own.ready, memory_order_acquire)) {
            }
        } else {
            KernelSysvArea *area = calloc(1, sizeof(*area));
            if (!area) {
                atomic_store(&claimed, 0);
                return -LINUX_ENOMEM;
            }
            kernel_sysv_format(area);
            kernel_mutex_init(&own.lock);
            kernel_wake_init(&own.wake, NULL, NULL, NULL, NULL);
            own.area = area;
            atomic_store_explicit(&own.ready, 1, memory_order_release);
        }
    }
    *space = (KernelIpcSpace){.area = own.area, .wake = &own.wake};
    return 0;
}

void kernel_ipc_lock(const KernelIpcSpace *space) {
    if (space->table) kernel_ptable_lock_word(space->table, &space->area->lock);
    else kernel_mutex_lock(&own.lock);
}

void kernel_ipc_unlock(const KernelIpcSpace *space) {
    if (space->table) kernel_ptable_unlock_word(&space->area->lock);
    else kernel_mutex_unlock(&own.lock);
}

KernelWakePoint *kernel_ipc_point(const KernelIpcSpace *space, unsigned kind, uint32_t index) {
    return &space->area->wakes[(index * KERNEL_IPC_KINDS + kind) % KERNEL_SYSV_WAKES];
}

// What a sleeper of `kind` `index` waits for changed. With the lock released.
void kernel_ipc_notify(const KernelIpcSpace *space, unsigned kind, uint32_t index) {
    kernel_wake_notify(space->wake, kernel_ipc_point(space, kind, index), GUEST_EVENT_IN);
}


// The park lets go of a parked sleep: its record, if the process is the one that made it; its
// watch; itself.
// As the park lets go of a parked semop: its record no longer counts the thread.
static void sleep_release(KernelPointSleep *sleep) {
    KernelIpcSleep *sleeper = (KernelIpcSleep *)sleep;
    const KernelIpcSpace *space = &sleeper->space;
    if (sleeper->record && (!space->table || space->table->self == sleeper->pid)) {
        kernel_ipc_lock(space);
        KernelSysvWaiter *record = &space->area->waiters[sleeper->record - 1];
        if (record->pid == sleeper->pid) record->set = 0;
        kernel_ipc_unlock(space);
    }
}

KernelIpcSleep *kernel_ipc_sleep_begin(const KernelIpcSpace *space, KernelTask *task, KernelIpcSleep *stack,
                                       unsigned kind, uint32_t index) {
    KernelIpcSleep *sleeper = (KernelIpcSleep *)kernel_point_sleep_begin(
        space->wake, kernel_ipc_point(space, kind, index), task, &stack->sleep, sizeof(*stack));
    sleeper->space = *space;
    sleeper->pid = task && task->process ? task->process->pid : 0;
    return sleeper;
}

void kernel_ipc_sleep_arm(const KernelIpcSpace *space, KernelIpcSleep *sleeper) {
    (void)space;
    kernel_point_sleep_arm(&sleeper->sleep);
}

int64_t kernel_ipc_sleep_wait(KernelIpcSleep *sleeper, KernelTask *task, int64_t deadline, uint32_t record) {
    int64_t result = kernel_point_sleep_wait(&sleeper->sleep, task, deadline);
    if (result == KERNEL_PARK) {
        sleeper->record = record;
        sleeper->sleep.release = record ? sleep_release : NULL;
    }
    return result == -LINUX_ETIMEDOUT ? -LINUX_EAGAIN : result;
}

void kernel_ipc_sleep_end(const KernelIpcSpace *space, KernelIpcSleep *sleeper, const KernelIpcSleep *stack) {
    (void)space;
    kernel_point_sleep_end(&sleeper->sleep, &stack->sleep);
}

static void free_units(KernelSysvArea *area, uint32_t first) {
    while (first) {
        uint32_t next = area->unit_next[first - 1];
        area->unit_next[first - 1] = area->free_unit;
        area->free_unit = first;
        first = next;
    }
}

static uint32_t take_unit(KernelSysvArea *area) {
    uint32_t unit = area->free_unit;
    if (unit) area->free_unit = area->unit_next[unit - 1];
    else if (area->units_used < KERNEL_SYSV_UNITS) unit = ++area->units_used;
    if (unit) area->unit_next[unit - 1] = 0;
    return unit;
}

// A message of `size` bytes of `text`, not yet on a queue (index + 1), or 0 when the pools are full.
uint32_t kernel_ipc_message_new(KernelSysvArea *area, int64_t type, const unsigned char *text, uint32_t size) {
    uint32_t index = area->free_message;
    if (index) area->free_message = area->messages[index - 1].next;
    else if (area->messages_used < KERNEL_SYSV_MESSAGES) index = ++area->messages_used;
    if (!index) return 0;
    KernelSysvMessage *message = &area->messages[index - 1];
    *message = (KernelSysvMessage){.type = type, .size = size};
    uint32_t *link = &message->first;
    for (uint32_t done = 0; done < size; done += KERNEL_SYSV_UNIT) {
        uint32_t unit = take_unit(area);
        if (!unit) {
            free_units(area, message->first);
            message->next = area->free_message;
            area->free_message = index;
            return 0;
        }
        uint32_t count = size - done < KERNEL_SYSV_UNIT ? size - done : KERNEL_SYSV_UNIT;
        memcpy(area->units[unit - 1], text + done, count);
        *link = unit;
        link = &area->unit_next[unit - 1];
    }
    return index;
}

void kernel_ipc_message_read(const KernelSysvArea *area, const KernelSysvMessage *message, unsigned char *out,
                         uint32_t size) {
    uint32_t unit = message->first;
    for (uint32_t done = 0; done < size && unit; done += KERNEL_SYSV_UNIT, unit = area->unit_next[unit - 1])
        memcpy(out + done, area->units[unit - 1], size - done < KERNEL_SYSV_UNIT ? size - done : KERNEL_SYSV_UNIT);
}

void kernel_ipc_message_free(KernelSysvArea *area, uint32_t index) {
    KernelSysvMessage *message = &area->messages[index - 1];
    free_units(area, message->first);
    message->first = 0;
    message->next = area->free_message;
    area->free_message = index;
}

