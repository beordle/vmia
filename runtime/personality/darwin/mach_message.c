// Messages in one process: the packets and their pool, each port's queue, and the waits of the threads
// that send to and receive from it. A message that crosses processes is mach_channel.c's.

#include "personality/darwin/mach.h"
#include "personality/darwin/windowserver.h"
#include "personality/darwin/workqueue.h"
#include "core/linux_errno.h"
#include "core/event/kernel_lock.h"
#include "core/event/waiter.h"
#include "core/instance/instance.h"
#include "core/task/clock.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

enum { DARWIN_MACH_PKT_POOL_BODY = 512, DARWIN_MACH_PKT_POOL_MAX = 32 };

DarwinMachPacket *darwin_mach_packet_alloc(DarwinAbiState *state, size_t body_bytes) {
    if (body_bytes <= DARWIN_MACH_PKT_POOL_BODY) {
        if (state && state->pkt_pool) {
            DarwinMachPacket *p = state->pkt_pool;
            state->pkt_pool = p->next;
            --state->pkt_pool_count;
            memset(p, 0, sizeof(*p));
            p->pooled = 1;
            return p;
        }
        DarwinMachPacket *p = calloc(1, sizeof(*p) + DARWIN_MACH_PKT_POOL_BODY);
        if (p) p->pooled = 1;
        return p;
    }
    return calloc(1, sizeof(DarwinMachPacket) + body_bytes);
}

void darwin_mach_packet_free(DarwinAbiState *state, DarwinMachPacket *packet) {
    if (!packet) return;
    if (packet->pooled && state && state->pkt_pool_count < DARWIN_MACH_PKT_POOL_MAX) {
        packet->next = state->pkt_pool;
        state->pkt_pool = packet;
        ++state->pkt_pool_count;
        return;
    }
    free(packet);
}

KernelThreadBlocker *darwin_task_blocker(KernelTask *task) {
    if (!task) return NULL;
    KernelThreadBlocker *b = kernel_darwin_thread(task)->wait_blocker;
    if (!b) {
        b = malloc(sizeof(*b));
        if (!b) return NULL;
        kernel_blocker_init(b);
        kernel_darwin_thread(task)->wait_blocker = b;
    } else {
        b->wake_cb = NULL;
        b->wake_ctx = NULL;
        kernel_blocker_reset(b);
    }
    return b;
}

void darwin_mach_pop(DarwinAbiState *state, const DarwinHost *darwin, DarwinPort *port) {
    DarwinMachPacket *packet = port->messages;
    port->messages = packet->next;
    if (!port->messages) {
        port->last_message = NULL;
        darwin_port_clear_ready(state, port->slot);
    }
    --port->message_count;
    if (port->senders) kernel_blocker_signal(port->senders->blocker, 0);
    // Removing a packet only creates queue capacity. Mark just this channel's bit in the
    // per-PID ready bitmap instead of setting mach_refill (which forces an O(N) full scan).
    if (port->channel_owner && port->channel && state->channels &&
        (port->no_senders_notify || kernel_channel_may_receive(state->channels, port->channel))) {
        size_t cidx = (port->channel & KERNEL_CHANNEL_HANDLE_INDEX_MASK) - 1u;
        kernel_channels_pid_ready_set(state->channels, port->channel_owner, cidx);
        state->mach_bitmap_dirty = 1;
    }
    darwin_mach_release_objects(state, &packet->objects);
    if (packet->ext_objects) {
        if (state->channels && state->channels->objects) {
            for (uint32_t i = 0; i < packet->ext_obj_count; ++i)
                kernel_object_receipt_drop(state->channels->objects, packet->ext_objects[i]);
            kernel_instance_reap_backings(state->memory_instance);
        }
        free(packet->ext_objects);
        packet->ext_objects = NULL;
        packet->ext_obj_count = 0;
    }
    if (packet->forwarded) {
        if (darwin->service_discard) darwin->service_discard(packet->forwarded);
        free(packet->forwarded);
    }
    darwin_mach_packet_free(state, packet);
}

void darwin_mach_drop_reply(DarwinAbiState *state, const DarwinMachHeader *header, int notify) {
    DarwinPort *reply = darwin_port(state, header->remote_port);
    if (!reply) return;
    if ((header->bits & 255) == MACH_MOVE_SEND_ONCE && reply->send_once_refs) {
        if (notify) darwin_mach_send_once_notify(state, reply);
        --reply->send_once_refs;
        darwin_mach_forget_unreferenced(state, reply);
    } else if ((header->bits & 255) == MACH_MOVE_SEND && reply->send_refs) {
        --reply->send_refs;
        darwin_mach_forget_unreferenced(state, reply);
    }
}

static void darwin_mach_discard_packet(DarwinAbiState *state, const DarwinHost *darwin, DarwinPort *port) {
    DarwinMachPacket *packet = port->messages;
    if (packet->from_channel && (packet->header.bits & 0x80000000u))
        darwin_mach_discard_moves(state, port->channel, packet->body, packet->header.size - sizeof(packet->header));
    darwin_mach_drop_reply(state, &packet->header, 1);
    darwin_mach_pop(state, darwin, port);
}

void darwin_mach_clear(DarwinAbiState *state, const DarwinHost *darwin, DarwinPort *port) {
    if (port->receiver && darwin->service_receiver_close) darwin->service_receiver_close(port->receiver);
    int need_reap = 0;
    while (port->messages) {
        if (port->messages->objects.count || port->messages->ext_obj_count) need_reap = 1;
        darwin_mach_discard_packet(state, darwin, port);
    }
    if (port->channel_owner && state->channels && port->channel_owner == state->channels->table->self) {
        if (darwin_mach_drain_channel_send_once(state, port->channel)) need_reap = 1;
        kernel_channel_release(state->channels, port->channel, port->channel_owner);
    }
    if (need_reap) kernel_instance_reap_backings(state->memory_instance);
    if (port->members) {
        for (size_t word = 0; word < DARWIN_PORT_WORDS; ++word)
            for (uint64_t members = port->members[word]; members; members &= members - 1)
                --darwin_port_at(state, 64 * word + __builtin_ctzll(members))->sets;
        darwin_port_unlink_set(state, port);
        free(port->members);
        port->members = NULL;
    } else if (port->sets) {
        size_t slot = port->slot;
        uint64_t member = UINT64_C(1) << (slot % 64);
        for (uint16_t cur = state->port_set_head; cur;) {
            DarwinPort *set = darwin_port_at(state, (size_t)(cur - 1u));
            cur = set->set_next;
            if (set->members) set->members[slot / 64] &= ~member;
        }
    }
    for (DarwinMachWait *wait = port->receivers; wait; wait = wait->next) {
        wait->result = MACH_RECEIVE_PORT_DIED;
        kernel_blocker_signal(wait->blocker, 0);
    }
    for (DarwinMachWait *wait = port->senders; wait; wait = wait->next) {
        wait->result = DARWIN_MACH_SEND_INVALID_DEST;
        kernel_blocker_signal(wait->blocker, 0);
    }
    if (state->workqueue.event_high_water) kernel_darwin_workqueue_mach_removed(state, port->name);
    int had_kevent = 0;
    if (state->kevent_virtual_count) {
        uint16_t cur = state->kevent_ident_head[kevent_ident_bucket(port->name)];
        while (cur) {
            size_t s = (size_t)(cur - 1);
            cur = state->kevents[s].ident_next;
            if (state->kevents[s].active && state->kevents[s].filter == -8 /* EVFILT_MACHPORT */ &&
                state->kevents[s].ident == port->name) {
                kevent_deactivate(state, s);
                had_kevent = 1;
            }
        }
    }
    if (had_kevent) darwin_kevent_wake_all(state, -1);
}

static uint32_t darwin_mach_trailer_size(const DarwinMachPacket *packet, uint32_t aligned, uint32_t options) {
    uint32_t len = 8;
    switch ((options >> 24) & 15) {
    case 1: len = 12; break;
    case 2: len = 20; break;
    case 3: len = 52; break;
    case 4: len = 60; break;
    case 5: len = 64; break;
    case 6: case 7: len = 68; break;
    }
    if (packet->forwarded) memcpy(&len, packet->forwarded + aligned + 4, sizeof(len));
    return len;
}

uint32_t kernel_darwin_peek_message_size(const DarwinPort *port, uint32_t options) {
    const DarwinMachPacket *packet = port ? port->messages : NULL;
    if (!packet) return 0;
    uint32_t aligned = (packet->header.size + 3u) & ~3u;
    return aligned + darwin_mach_trailer_size(packet, aligned, options);
}

int kernel_darwin_receive_message(KernelTask *task, const DarwinHost *darwin,
                                   DarwinPort *port, uint64_t address,
                                   uint32_t capacity, uint32_t options, uint32_t *size) {
    assert(darwin); // the host's table: kernel_darwin_syscall's caller always passes one
    DarwinMachPacket *packet = port->messages;
    if (!packet) return MACH_RECEIVE_TIMED_OUT;
    const GuestMemory *memory = task->process->memory;
    uint32_t aligned = (packet->header.size + 3) & ~3u;
    uint32_t trailer[17] = {0, darwin_mach_trailer_size(packet, aligned, options), port->sequence, 0, 0};
    memcpy(trailer + 5, packet->audit, sizeof(packet->audit));
    memcpy(trailer + 13, &port->guard, sizeof(port->guard));
    *size = aligned + trailer[1];
    if (capacity < *size) {
        if (options & MACH_RECEIVE_LARGE) {
            DarwinMachHeader header = {.size = packet->header.size};
            if (options & 8) header.local_port = port->name;
            if (capacity >= sizeof(header)) {
                unsigned held = task->locks_held;
                kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
                int error = guest_copy_out(memory, address, &header, sizeof(header));
                kernel_lock_narrow(task, held);
                if (error) return MACH_RECEIVE_INVALID_DATA;
            }
        } else {
            darwin_mach_discard_packet(kernel_darwin_state(task->process), darwin, port);
        }
        return MACH_RECEIVE_TOO_LARGE;
    }
    if (packet->forwarded) {
        // Mapping out-of-line data may drop the ABI lock. Claim the packet
        // before copyout so another receiver cannot destroy its host mappings.
        unsigned char *forwarded = packet->forwarded;
        packet->forwarded = NULL;
        uint32_t name = port->name, flags = port->service_flags;
        darwin_mach_pop(kernel_darwin_state(task->process), darwin, port);
        int result = darwin_service_reply(task, darwin, flags, forwarded, name, address, capacity);
        if (darwin->service_discard) darwin->service_discard(forwarded);
        free(forwarded);
        if (!result && port->name == name) ++port->sequence;
        return result;
    }
    if (packet->from_channel && (packet->header.bits & 0x80000000u)) {
        if (guest_memory_prefix(memory, (GuestAddress){address}, *size, GUEST_WRITE) != *size)
            return MACH_RECEIVE_INVALID_DATA;
        int error = darwin_mach_copyout_channel(task, darwin, port->channel, packet, address,
                                               aligned - sizeof(packet->header), trailer);
        if (error) return error;
    } else {
        // The ABI lock pins the queued packet, not the region table. Keep
        // validation and all three inline copies in one MM read transaction.
        // Never hold this extra lock while waiting, mapping OOL data or polling.
        unsigned held = task->locks_held;
        kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
        int error = guest_memory_prefix(memory, (GuestAddress){address}, *size, GUEST_WRITE) != *size ||
                    guest_copy_out(memory, address, &packet->header, sizeof(packet->header)) ||
                    guest_copy_out(memory, address + sizeof(packet->header), packet->body, aligned - sizeof(packet->header)) ||
                    guest_copy_out(memory, address + aligned, trailer, trailer[1]);
        kernel_lock_narrow(task, held);
        if (error) return MACH_RECEIVE_INVALID_DATA;
    }
    if (task->record.log)
        record_ipc(task, REC_MACH_RECEIVE, port->channel, packet->record_sequence,
                   port->name, 0, 0, (uint32_t)packet->header.id, 0, 0);
    ++port->sequence;
    darwin_mach_pop(kernel_darwin_state(task->process), darwin, port);
    if (port->channel_owner) kernel_darwin_poll_mach(task, darwin);
    return DARWIN_KERN_SUCCESS;
}

void darwin_mach_signal_receivers(DarwinAbiState *state, DarwinPort *port) {
    if (port->receivers) kernel_blocker_signal(port->receivers->blocker, 0);
    if (port->sets) {
        size_t slot = port->slot;
        uint64_t member = UINT64_C(1) << (slot % 64);
        for (uint16_t cur = state->port_set_head; cur;) {
            DarwinPort *set = darwin_port_at(state, (size_t)(cur - 1u));
            cur = set->set_next;
            if (set->members && (set->members[slot / 64] & member) && set->receivers)
                kernel_blocker_signal(set->receivers->blocker, 0);
        }
    }
}

void darwin_mach_enqueue(KernelTask *task, const DarwinHost *darwin,
                                DarwinPort *port, DarwinMachPacket *packet) {
    // Polling a channel moves a message into the port. The receiver can be
    // a different thread and is known only after a successful copyout.
    if (task && task->record.log) {
        if (!packet->from_channel)
            packet->record_sequence = (UINT64_C(1) << 62) |
                __atomic_add_fetch(&task->record.log->local_mach, 1, __ATOMIC_RELAXED);
        record_ipc(task, packet->from_channel ? REC_MACH_ROUTE : REC_MACH_SEND,
                   port->channel, packet->record_sequence, port->name, task->process->pid,
                   0, (uint32_t)packet->header.id, 0, 0);
    }
    if (port->last_message) port->last_message->next = packet;
    else {
        port->messages = packet;
        darwin_port_mark_ready(kernel_darwin_state(task->process), port->slot);
    }
    port->last_message = packet;
    ++port->message_count;
    darwin_mach_signal_receivers(kernel_darwin_state(task->process), port);
    darwin_kevent_wake_machport(kernel_darwin_state(task->process), port);
    DarwinAbiState *state = kernel_darwin_state(task->process);
    if (port->sets) {
        size_t slot = port->slot;
        uint64_t member = UINT64_C(1) << (slot % 64);
        for (uint16_t cur = state->port_set_head; cur;) {
            DarwinPort *set = darwin_port_at(state, (size_t)(cur - 1u));
            cur = set->set_next;
            if (set->members && (set->members[slot / 64] & member))
                kernel_darwin_workqueue_mach_mark_pending(state, set->name);
        }
    }
    kernel_darwin_workqueue_mach_ready(task, darwin, port->name);
}

int darwin_mach_send_wait(KernelTask *task, const DarwinHost *darwin,
                          DarwinPort *port, uint64_t address, DarwinMachHeader header,
                          uint32_t options, uint32_t timeout) {
    if (header.size < sizeof(header) || header.size > MACH_MESSAGE_MAX) return MACH_SEND_INVALID_DATA;
    size_t length = header.size - sizeof(header);
    int complex = length && (header.bits & 0x80000000u);
    size_t need = complex ? 2 * length : length;
    unsigned char stack_buf[4096];
    unsigned char *heap_buf = NULL;
    // Copy the user message once. A complex body needs scratch space to translate its descriptors.
    unsigned char *original = NULL;
    if (length) {
        if (need <= sizeof(stack_buf)) {
            original = stack_buf;
        } else {
            heap_buf = malloc(need);
            if (!heap_buf) return DARWIN_KERN_NO_SPACE;
            original = heap_buf;
        }
    }
    if (length && guest_copy_in(task->process->memory, address + sizeof(header), original, length)) {
        free(heap_buf);
        return MACH_SEND_INVALID_DATA;
    }
    void *body = complex ? memcpy(original + length, original, length) : original;
    int result = darwin_mach_send_channel(task, darwin, port, header, body, length);
    if (result != -LINUX_EAGAIN) goto out;
    Instance *instance = task->process->instance;
    if (!instance || !instance->events || !instance->wake || !darwin || !darwin->unlock_before_wait || !darwin->lock_after_wait)
        goto out;

    // XNU semantics: MACH_SEND_TIMEOUT with timeout=0 returns MACH_SEND_TIMED_OUT
    // immediately on full queues (e.g. non-blocking os_log) instead of stalling callers;
    // when MACH_SEND_NOTIFY (0x80) is set, arm MACH_NOTIFY_SEND_POSSIBLE on the port.
    if ((options & MACH_SEND_TIMEOUT) && !timeout) {
        if ((options & 0x80u) && port->send_possible_notify) {
            port->send_possible_armed = 1;
            darwin_watch_writable(task, kernel_darwin_state(task->process), 1);
            ++kernel_darwin_state(task->process)->notify_watch_count;
            darwin_track_channel_port(kernel_darwin_state(task->process), port);
            kernel_darwin_state(task->process)->mach_refill = 1;
            darwin_sync_channel_notify_arm(task, kernel_darwin_state(task->process));
        }
        goto out;
    }
    const int64_t deadline = options & MACH_SEND_TIMEOUT ? kernel_clock_monotonic_ns() + (int64_t)timeout * 1000000 : -1;
    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    KernelWaiter waiter = {.blocker = &blocker, .interest_mask = GUEST_EVENT_OUT};
    KernelWakePoint *space = &instance->events->channel_space;
    KernelWakeWatch watch;
    kernel_wake_watch_call(instance->wake, &watch, space);
    kernel_wq_add(&watch.queue, &waiter);
    for (;;) {
        kernel_blocker_reset(&blocker);
        kernel_wake_arm(instance->wake, space);
        // Another thread may have moved or dropped the destination while this sender slept.
        port = darwin_port(kernel_darwin_state(task->process), header.remote_port);
        if (!port || (port->kind != DARWIN_PORT_RECEIVE && port->kind != DARWIN_PORT_REMOTE)) {
            result = DARWIN_MACH_SEND_INVALID_DEST;
            break;
        }
        if (complex) memcpy(body, original, length);
        result = darwin_mach_send_channel(task, darwin, port, header, body, length);
        if (result != -LINUX_EAGAIN) break;
        if (deadline >= 0 && kernel_clock_monotonic_ns() >= deadline) break;
        kernel_darwin_wait_unlock(kernel_current, darwin);
        int woke = (options & MACH_SEND_INTERRUPT)
                       ? kernel_blocker_wait_interruptible(&blocker, deadline)
                       : kernel_blocker_wait_control(&blocker, deadline);
        if (woke == -LINUX_EINTR && !(options & MACH_SEND_INTERRUPT))
            kernel_signal_recalc(task);
        kernel_darwin_wait_lock(kernel_current, darwin);
        if (woke) {
            if (woke == -LINUX_ETIMEDOUT) { result = MACH_SEND_TIMED_OUT; break; }
            if (options & MACH_SEND_INTERRUPT) { result = MACH_SEND_INTERRUPTED; break; }
            if (atomic_load_explicit(&task->process->freezing, memory_order_acquire) ||
                __atomic_load_n(&task->exiting, __ATOMIC_ACQUIRE)) {
                result = -LINUX_ERESTARTNOINTR;
                break;
            }
        }
    }
    kernel_wq_remove(&watch.queue, &waiter);
    kernel_wake_unwatch_and_disarm(instance->wake, &watch);
    kernel_blocker_destroy(&blocker);
out:
    free(heap_buf);
    return result == -LINUX_EAGAIN ? MACH_SEND_TIMED_OUT : result;
}

int kernel_darwin_ingest_mach(KernelTask *task, const DarwinHost *darwin,
                              uint32_t name, uintptr_t receiver, const void *raw, uint32_t capacity) {
    DarwinPort *port = kernel_darwin_receive_port(kernel_darwin_state(task->process), name);
    if (!port || port->receiver != receiver) return 0;
    DarwinMachHeader header;
    if (capacity < sizeof(header)) return 0;
    memcpy(&header, raw, sizeof(header));
    // XNU ipc_mqueue_send semantics: send-once replies (e.g. libxpc async replies to
    // MPO_QLIMIT=0 reply ports) always bypass queue_limit.
    int bypass_qlimit = (((header.bits >> 8) & 255u) == MACH_MOVE_SEND_ONCE);
    if (!bypass_qlimit && port->message_count >= port->queue_limit) return 0;
    unsigned rdisp = header.bits & 255u;
    if (header.size < sizeof(header) || header.size > capacity || header.size > MACH_MESSAGE_MAX) return 0;
    if (header.remote_port && rdisp != MACH_MOVE_SEND && rdisp != MACH_MOVE_SEND_ONCE) return 0;
    header.local_port = name;
    size_t length = header.size - sizeof(header);
    size_t padded = (length + 3) & ~(size_t)3;
    const unsigned char *bytes = raw;
    size_t trailer = sizeof(header) + padded;
    uint32_t trailer_size;
    if (trailer + 8 > capacity) return 0;
    memcpy(&trailer_size, bytes + trailer + 4, sizeof(trailer_size));
    if (trailer_size < 8 || trailer_size > 128 || trailer + trailer_size > capacity) return 0;
    if ((header.bits & 0x80000000u) || header.remote_port || header.voucher) {
        DarwinMachPacket *packet = darwin_mach_packet_alloc(kernel_darwin_state(task->process), 0);
        if (!packet) return 0;
        packet->forwarded = malloc(trailer + trailer_size);
        if (!packet->forwarded) { darwin_mach_packet_free(kernel_darwin_state(task->process), packet); return 0; }
        memcpy(packet->forwarded, raw, trailer + trailer_size);
        packet->header = header;
        darwin_mach_enqueue(task, darwin, port, packet);
        return 1;
    }
    DarwinMachPacket *packet = darwin_mach_packet_alloc(kernel_darwin_state(task->process), padded);
    if (!packet) return 0;
    packet->header = header;
    memcpy(packet->body, bytes + sizeof(header), length);
    if (padded > length) memset(packet->body + length, 0, padded - length);
    if (trailer_size >= 52) memcpy(packet->audit, bytes + trailer + 20, sizeof(packet->audit));
    darwin_mach_enqueue(task, darwin, port, packet);
    return 0;
}

int darwin_mach_send_local(KernelTask *task, const DarwinHost *darwin,
                           DarwinPort *port, uint64_t address, DarwinMachHeader header,
                           uint32_t options, uint32_t timeout) {
    unsigned disposition = header.bits & 255;
    if (port->kind == DARWIN_PORT_DEAD) {
        if ((disposition == MACH_COPY_SEND || disposition == MACH_MOVE_SEND || disposition == MACH_MOVE_SEND_ONCE) &&
            port->dead_refs)
            return DARWIN_MACH_SEND_INVALID_DEST;
        return MACH_SEND_INVALID_RIGHT;
    }
    if (disposition == MACH_MAKE_SEND || disposition == MACH_MAKE_SEND_ONCE) {
        if (port->kind != DARWIN_PORT_RECEIVE) return MACH_SEND_INVALID_RIGHT;
    } else if (disposition == MACH_MOVE_SEND_ONCE ? !port->send_once_refs :
        (!port->send_refs || (disposition != MACH_COPY_SEND && disposition != MACH_MOVE_SEND)))
        return MACH_SEND_INVALID_RIGHT;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    if ((header.bits & 0x80000000u) || !kernel_darwin_voucher_valid(state, header.voucher) ||
        header.size < sizeof(header) || header.size > MACH_MESSAGE_MAX) return MACH_SEND_INVALID_DATA;

    // XNU ipc_mqueue_send semantics: send-once rights and MACH_SEND_ALWAYS bypass qlimit.
    int bypass_qlimit = (disposition == MACH_MOVE_SEND_ONCE || disposition == MACH_MAKE_SEND_ONCE ||
                         (options & 0x10000u /* MACH_SEND_ALWAYS */));
    if (!bypass_qlimit && port->message_count >= port->queue_limit) {
        if ((options & MACH_SEND_TIMEOUT) && !timeout) {
            if ((options & 0x80u /* MACH_SEND_NOTIFY */) && port->send_possible_notify) {
                port->send_possible_armed = 1;
                darwin_watch_writable(task, state, 1);
                ++state->notify_watch_count;
                darwin_track_channel_port(state, port);
                state->mach_refill = 1;
                darwin_sync_channel_notify_arm(task, state);
            }
            return MACH_SEND_TIMED_OUT;
        }
        if (!darwin || !darwin->unlock_before_wait || !darwin->lock_after_wait) return MACH_SEND_TIMED_OUT;
        const int64_t deadline = (options & MACH_SEND_TIMEOUT)
                                     ? kernel_clock_monotonic_ns() + (int64_t)timeout * 1000000
                                     : -1;
        KernelThreadBlocker *send_blocker = darwin_task_blocker(task);
        if (!send_blocker) return DARWIN_KERN_NO_SPACE;
        DarwinMachWait wait = {.blocker = send_blocker};
        int wait_err = 0;
        for (;;) {
            if (__atomic_load_n(&task->exiting, __ATOMIC_ACQUIRE)) {
                wait_err = MACH_SEND_INTERRUPTED;
                break;
            }
            port = kernel_darwin_receive_port(state, header.remote_port);
            if (!port) { wait_err = DARWIN_MACH_SEND_INVALID_DEST; break; }
            if (port->message_count < port->queue_limit) break;
            if (deadline >= 0 && kernel_clock_monotonic_ns() >= deadline) {
                wait_err = MACH_SEND_TIMED_OUT;
                break;
            }
            kernel_blocker_reset(send_blocker);
            wait.result = 0;
            wait.next = port->senders;
            port->senders = &wait;
            kernel_darwin_wait_unlock(kernel_current, darwin);
            int woke = (options & MACH_SEND_INTERRUPT)
                           ? kernel_blocker_wait_interruptible(send_blocker, deadline)
                           : kernel_blocker_wait_control(send_blocker, deadline);
            if (woke == -LINUX_EINTR && !(options & MACH_SEND_INTERRUPT))
                kernel_signal_recalc(task);
            kernel_darwin_wait_lock(kernel_current, darwin);
            DarwinPort *still = kernel_darwin_receive_port(state, header.remote_port);
            if (still) {
                DarwinMachWait **link = &still->senders;
                while (*link && *link != &wait) link = &(*link)->next;
                if (*link == &wait) *link = wait.next;
            }
            if (wait.result) { wait_err = wait.result; break; }
            if (woke) {
                if (woke == -LINUX_ETIMEDOUT) { wait_err = MACH_SEND_TIMED_OUT; break; }
                if (options & MACH_SEND_INTERRUPT) { wait_err = MACH_SEND_INTERRUPTED; break; }
                if (atomic_load_explicit(&task->process->freezing, memory_order_acquire) ||
                    __atomic_load_n(&task->exiting, __ATOMIC_ACQUIRE)) {
                    wait_err = -LINUX_ERESTARTNOINTR;
                    break;
                }
            }
        }
        if (wait_err) return wait_err;
        if (disposition == MACH_MAKE_SEND || disposition == MACH_MAKE_SEND_ONCE) {
            if (port->kind != DARWIN_PORT_RECEIVE) return MACH_SEND_INVALID_RIGHT;
        } else if (disposition == MACH_MOVE_SEND_ONCE ? !port->send_once_refs :
            (!port->send_refs || (disposition != MACH_COPY_SEND && disposition != MACH_MOVE_SEND)))
            return MACH_SEND_INVALID_RIGHT;
    }

    unsigned reply_disposition = (header.bits >> 8) & 255;
    DarwinPort *reply = NULL;
    unsigned local_out_disp = 0;
    if (header.local_port) {
        if (reply_disposition == MACH_MAKE_SEND_ONCE) {
            reply = kernel_darwin_receive_port(state, header.local_port);
            if (!reply || reply->send_once_refs == UINT16_MAX) return MACH_SEND_INVALID_RIGHT;
            local_out_disp = MACH_MOVE_SEND_ONCE;
        } else if (reply_disposition == MACH_MAKE_SEND) {
            reply = kernel_darwin_receive_port(state, header.local_port);
            if (!reply || reply->send_refs == UINT16_MAX) return MACH_SEND_INVALID_RIGHT;
            local_out_disp = MACH_MOVE_SEND;
        } else if (reply_disposition == MACH_COPY_SEND || reply_disposition == MACH_MOVE_SEND) {
            reply = darwin_port(state, header.local_port);
            if (!reply || !reply->send_refs || (reply_disposition == MACH_COPY_SEND && reply->send_refs == UINT16_MAX))
                return MACH_SEND_INVALID_RIGHT;
            local_out_disp = MACH_MOVE_SEND;
        } else {
            return MACH_SEND_INVALID_RIGHT;
        }
    }
    size_t length = header.size - sizeof(header);
    size_t padded = (length + 3) & ~(size_t)3;
    DarwinMachPacket *packet = darwin_mach_packet_alloc(state, padded);
    if (!packet) return DARWIN_KERN_NO_SPACE;
    if (length && guest_copy_in(task->process->memory, address + sizeof(header), packet->body, length)) {
        darwin_mach_packet_free(state, packet);
        return MACH_SEND_INVALID_DATA;
    }
    if (padded > length) memset(packet->body + length, 0, padded - length);
    unsigned recv_disp = (disposition == MACH_MOVE_SEND_ONCE || disposition == MACH_MAKE_SEND_ONCE)
                             ? MACH_MOVE_SEND_ONCE : MACH_MOVE_SEND;
    packet->header = (DarwinMachHeader){.bits = recv_disp << 8, .size = header.size,
                                        .local_port = port->name, .id = header.id};
    if (disposition == MACH_COPY_SEND) packet->header.bits = MACH_MOVE_SEND << 8;
    if (reply) {
        if (local_out_disp == MACH_MOVE_SEND_ONCE) ++reply->send_once_refs;
        else if (reply_disposition != MACH_MOVE_SEND) ++reply->send_refs;
        packet->header.remote_port = reply->name;
        packet->header.bits |= local_out_disp;
    }
    darwin_audit_token(task, packet->audit);
    if (disposition == MACH_MOVE_SEND) --port->send_refs;
    if (disposition == MACH_MOVE_SEND_ONCE) --port->send_once_refs;
    darwin_mach_enqueue(task, darwin, port, packet);
    return DARWIN_KERN_SUCCESS;
}

DarwinPort *darwin_mach_ready_port(DarwinAbiState *state, DarwinPort *port) {
    if (port->kind == DARWIN_PORT_RECEIVE) return port->messages ? port : NULL;
    if (!port->members || !state->port_slots || !state->ready_port_count) return NULL;
    size_t total_words = (state->port_slots + 63) / 64;
    if (total_words > DARWIN_PORT_WORDS) total_words = DARWIN_PORT_WORDS;
    size_t start_slot = port->sequence % state->port_slots;
    size_t start_word = start_slot / 64;
    size_t start_bit = start_slot % 64;
    for (size_t pass = 0; pass <= total_words; ++pass) {
        size_t word = (start_word + pass) % total_words;
        uint64_t members = port->members[word] & state->ready_ports[word];
        if (!members) continue;
        if (pass == 0 && start_bit) members &= ~((UINT64_C(1) << start_bit) - 1);
        else if (pass == total_words) {
            if (!start_bit) break;
            members &= (UINT64_C(1) << start_bit) - 1;
        }
        for (; members; members &= members - 1) {
            size_t slot = 64 * word + (size_t)__builtin_ctzll(members);
            if (slot >= state->port_slots) break;
            DarwinPort *member = darwin_port_at(state, slot);
            if (member->messages) {
                port->sequence = (uint32_t)((slot + 1) % state->port_slots);
                return member;
            }
        }
    }
    return NULL;
}

DarwinPort *kernel_darwin_machport_ready(DarwinAbiState *state, uint32_t name) {
    DarwinPort *port = kernel_darwin_machport_target(state, name);
    return port ? darwin_mach_ready_port(state, port) : NULL;
}

int kernel_darwin_machport_has_messages(DarwinAbiState *state, uint32_t name) {
    DarwinPort *port = kernel_darwin_machport_target(state, name);
    if (!port) return 0;
    if (port->kind == DARWIN_PORT_RECEIVE) return port->messages != NULL;
    if (!port->members || !state->port_slots || !state->ready_port_count) return 0;
    size_t total_words = (state->port_slots + 63) / 64;
    if (total_words > DARWIN_PORT_WORDS) total_words = DARWIN_PORT_WORDS;
    for (size_t w = 0; w < total_words; ++w) {
        uint64_t members = port->members[w] & state->ready_ports[w];
        for (; members; members &= members - 1) {
            size_t slot = 64 * w + (size_t)__builtin_ctzll(members);
            if (slot >= state->port_slots) break;
            if (darwin_port_at(state, slot)->messages) return 1;
        }
    }
    return 0;
}

// The ABI lock protects the receiver list and local delivery. Publish the
// interrupt callback before dropping it, and leave the task's sleeping slot
// before clearing the callback. A sender can win before the host wait starts.
// Distinguish returning from the host wait from resuming under the ABI
// lock. Keep the original wait identity and never dereference a port
// while unlocked. The existing sched.unblock marks entry to the ABI lock.
static void darwin_mach_relock(KernelTask *task, const DarwinHost *darwin, uint32_t channel, int direct) {
    if (task->record.log) record_ipc(task, REC_MACH_WAKE, channel, 0, 0, 0, 0, direct, 0, 0);
    kernel_darwin_wait_lock(task, darwin);
    if (task->record.log) record_ipc(task, REC_MACH_LOCKED, channel, 0, 0, 0, 0, direct, 0, 0);
}

static int darwin_mach_wait_channel(KernelTask *task, const DarwinHost *darwin, KernelThreadBlocker *blocker,
                                    KernelChannelWait *direct, int64_t deadline) {
    blocker->wake_cb = kernel_wake_channel_interrupt;
    blocker->wake_ctx = direct;
    kernel_blocker_enter_interruptible(blocker);
    // An arrival before arming went to the relay. Recheck the shared queue
    // while the private port queue is still protected by the ABI lock.
    int ready = kernel_channel_ready(kernel_darwin_state(task->process)->channels, direct->channel);
    kernel_darwin_wait_unlock(kernel_current, darwin);
    if (!ready && !kernel_signal_deliverable(task)) {
        // Bound the race with a host signal delivered just before sleeping.
        // A long or interrupted receive resumes on the ordinary blocker.
        int64_t limit = kernel_clock_monotonic_ns() + 100000000;
        kernel_wake_channel_wait(direct, deadline < 0 || deadline > limit ? limit : deadline);
    }
    int interrupted = kernel_signal_deliverable(task) != 0;
    kernel_blocker_leave_interruptible();
    darwin_mach_relock(kernel_current, darwin, direct->channel, 1);
    kernel_wake_channel_disarm(direct);
    blocker->wake_cb = NULL;
    blocker->wake_ctx = NULL;
    if (interrupted) return -LINUX_EINTR;
    return deadline >= 0 && kernel_clock_monotonic_ns() >= deadline ? -LINUX_ETIMEDOUT : 0;
}

int darwin_mach_receive_wait(KernelTask *task, const DarwinHost *darwin,
                                    uint32_t name, uint64_t address,
                                    uint32_t capacity, uint32_t options, uint32_t timeout) {
    assert(darwin); // the host's table: kernel_darwin_syscall's caller always passes one
    DarwinAbiState *state = kernel_darwin_state(task->process);
    DarwinPort *port = darwin_port(state, name);
    if (!port || (port->kind != DARWIN_PORT_RECEIVE && port->kind != DARWIN_PORT_SET)) return MACH_RECEIVE_INVALID_NAME;
    // Modern XNU allows receiving directly from a member port even while it belongs to a
    // port set (MACH_RCV_IN_SET is no longer returned). QuartzCore's CA::Render::Server
    // relies on this after MACH_RCV_TOO_LARGE | MACH_RCV_LARGE_IDENTITY hands back the
    // member port name and it immediately retries mach_msg directly on that member port.
    uint32_t size = 0;
    int64_t deadline = -1;
    if (options & MACH_RECEIVE_TIMEOUT) deadline = kernel_clock_monotonic_ns() + (int64_t)timeout * 1000000;
    int64_t wake_at = darwin_mach_check_timers(task, darwin, port, deadline);
    kernel_darwin_poll_mach(task, darwin);
    DarwinPort *ready = darwin_mach_ready_port(state, port);
    if (ready) return kernel_darwin_receive_message(task, darwin, ready, address, capacity, options, &size);
    if ((options & MACH_RECEIVE_TIMEOUT) && !timeout) return MACH_RECEIVE_TIMED_OUT;
    if (!darwin->unlock_before_wait || !darwin->lock_after_wait) return DARWIN_KERN_NOT_SUPPORTED;
    uint32_t port_name = port->name;
    if (task->record.log)
        record_ipc(task, REC_MACH_WAIT, port->channel, 0, 0, 0, 0, port_name, 0, 0);
    KernelThreadBlocker *recv_blocker = darwin_task_blocker(task);
    if (!recv_blocker) return DARWIN_KERN_NO_SPACE;
    DarwinMachWait wait = {.next = port->receivers, .blocker = recv_blocker};
    port->receivers = &wait;
    Instance *instance = task->process->instance;
    // Only the first waiter on a single exported receive right (not in a port set) can
    // take over the relay's poll. Other threads and port sets keep using it.
    int try_direct = !wait.next && port->kind == DARWIN_PORT_RECEIVE && !port->sets && state->channels &&
                     port->channel_owner == task->process->pid && instance && instance->wake &&
                     instance->wake->pid == task->process->pid;
    int result;
    for (;;) {
        darwin_process_remote_maps(task, darwin);
        recv_blocker->wake_cb = NULL;
        recv_blocker->wake_ctx = NULL;
        kernel_blocker_reset(recv_blocker);
        int64_t sleep_at = wake_at;
        if (darwin_windowserver_has_event_port(state)) {
            int64_t vws_poll = kernel_clock_monotonic_ns() + 8000000LL;
            if (sleep_at < 0 || sleep_at > vws_poll) sleep_at = vws_poll;
        }
        if (atomic_load_explicit(&task->process->freezing, memory_order_acquire) ||
            __atomic_load_n(&task->exiting, __ATOMIC_ACQUIRE)) {
            result = -LINUX_ERESTARTNOINTR;
            break;
        }
        KernelChannelWait direct;
        int woke;
        int armed = try_direct && kernel_wake_channel_arm(instance->wake, port->channel, &direct);
        if (armed) {
            woke = darwin_mach_wait_channel(task, darwin, recv_blocker, &direct, sleep_at);
        } else {
            uint32_t channel = port->channel;
            kernel_darwin_wait_unlock(kernel_current, darwin);
            woke = (options & MACH_RECEIVE_INTERRUPT)
                       ? kernel_blocker_wait_interruptible(recv_blocker, sleep_at)
                       : kernel_blocker_wait_control(recv_blocker, sleep_at);
            if (woke == -LINUX_EINTR && !(options & MACH_RECEIVE_INTERRUPT))
                kernel_signal_recalc(task);
            darwin_mach_relock(kernel_current, darwin, channel, 0);
        }
        try_direct = 0;
        if (__atomic_load_n(&task->exiting, __ATOMIC_ACQUIRE)) {
            if (armed) kernel_wake_ring_self(instance->wake);
            result = -LINUX_ERESTARTNOINTR;
            break;
        }
        darwin_process_remote_maps(task, darwin);
        if (wait.result) { result = wait.result; break; }
        kernel_darwin_poll_mach(task, darwin);
        // poll_mach may drop/reacquire abi_lock via workqueue spawn_worker; re-check port liveness.
        if (wait.result) { result = wait.result; break; }
        if (darwin_port(state, port_name) != port) { result = MACH_RECEIVE_PORT_DIED; break; }
        wake_at = darwin_mach_check_timers(task, darwin, port, deadline);
        ready = darwin_mach_ready_port(state, port);
        if (ready) {
            result = kernel_darwin_receive_message(task, darwin, ready, address, capacity, options, &size);
            break;
        }
        if (atomic_load_explicit(&task->process->freezing, memory_order_acquire)) {
            result = -LINUX_ERESTARTNOINTR;
            break;
        }
        if (woke == -LINUX_ETIMEDOUT && deadline >= 0 && kernel_clock_monotonic_ns() >= deadline) {
            result = MACH_RECEIVE_TIMED_OUT;
            break;
        }
        if (woke && woke != -LINUX_ETIMEDOUT) {
            if (options & MACH_RECEIVE_INTERRUPT) { result = MACH_RECEIVE_INTERRUPTED; break; }
        }
    }
    if (wait.result != MACH_RECEIVE_PORT_DIED) {
        DarwinMachWait **entry = &port->receivers;
        while (*entry != &wait) entry = &(*entry)->next;
        *entry = wait.next;
        if (port->receivers && darwin_mach_ready_port(state, port)) kernel_blocker_signal(port->receivers->blocker, 0);
    }
    return result;
}
