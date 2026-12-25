// Darwin personality snapshot save/restore (ports, kevents, registrations, workqueue state).
// Split from core/task/darwin_syscall.c (shared internal helpers in core/task/darwin_internal.h).

#include "core/task/darwin_internal.h"
#include "core/instance/instance.h"
#include "core/snapshot/session_coord.h"
#include "core/snapshot/snapshot.h"
#include "core/linux_errno.h"
#include "core/task/task.h"

#include <stdlib.h>
#include <string.h>

// Versions 1-3 used the client tags before the two VP registry entries
// were inserted. Decode their swapped LIFS/APFS tags before shifting clients.
static uint16_t darwin_snapshot_iokit_tag(uint16_t object) {
    _Static_assert(IO_LIFS == 31 && IO_APFS_CONTAINER == 32 && IO_APPLE_KEYSTORE == 33,
                   "stable IOKit snapshot tags");
    if (object == IO_LIFS) return IO_SURFACE_CLIENT;
    if (object == IO_APFS_CONTAINER) return IO_FRAMEBUFFER_CLIENT;
    if (object == IO_SURFACE_CLIENT - 2) return IO_LIFS;
    if (object == IO_FRAMEBUFFER_CLIENT - 2) return IO_APFS_CONTAINER;
    return object >= 33 ? object + 2 : object;
}

void kernel_darwin_snapshot_save(SnapshotWriter *out, const KernelProcess *process) {
    if (!out || !process) return;
    const DarwinAbiState *st = kernel_darwin_state(process);
    // Version 2 stores only the process identity. Never restore a restricted
    // worker with the process's potentially more privileged credentials.
    for (const KernelTask *t = process->tasks; t; t = t->next_task) {
        if (t->cred_override) {
            if (!out->error) out->error = -LINUX_ENOTSUP;
            return;
        }
    }
    // Version 4 widened the IOKit masks. Only add a third pending
    // pool (version 5) when a cooperative request needs to survive.
    unsigned version = 4;
    for (unsigned q = 1; q <= 6; ++q)
        if (st->workqueue.pending[DARWIN_WORKQ_COOPERATIVE][q]) version = 5;
    snapshot_begin(out, SNAPSHOT_DARWIN_PROCESS, SNAPSHOT_REQUIRED | SNAPSHOT_VERSION(version));
    snapshot_put_u64(out, st->shared_cache_base);
    snapshot_put_u32(out, (uint32_t)st->platform_code);
    snapshot_put_u32(out, st->next_port);
    snapshot_put_u32(out, st->host_refs);
    snapshot_put_u32(out, st->bootstrap_refs);
    snapshot_put_u32(out, st->bootstrap.channel);
    snapshot_put_u32(out, (uint32_t)st->bootstrap.cleared);
    snapshot_put_u32(out, st->task_access_channel);
    snapshot_put_u32(out, st->debug_control_channel);
    snapshot_put_u32(out, st->clock_refs[0]);
    snapshot_put_u32(out, st->clock_refs[1]);
    snapshot_put_u32(out, st->registered_ports[0]);
    snapshot_put_u32(out, st->registered_ports[1]);
    snapshot_put_u32(out, st->registered_ports[2]);
    snapshot_put_u32(out, st->restartable_count);
    snapshot_put_u32(out, st->restartable_sync);
    snapshot_put_u32(out, st->audit_graphics);
    snapshot_put_u32(out, st->audit_refs);
    snapshot_put_u32(out, st->last_activity_id);
    snapshot_put_u32(out, (uint32_t)st->storage_folders);
    snapshot_put_bytes(out, st->executable_uuid, sizeof(st->executable_uuid));
    for (int hi = 0; hi < 3; ++hi) {
        snapshot_put_u32(out, st->hid_queues[hi].wake_port);
        snapshot_put_u32(out, st->hid_queues[hi].queue_size);
        snapshot_put_u64(out, st->hid_queues[hi].queue_addr);
        snapshot_put_u64(out, st->hid_queues[hi].last_raw);
        snapshot_put_u32(out, (uint32_t)st->hid_queues[hi].has_last);
    }
    if (st->restartable_count <= 64) {
        for (uint32_t i = 0; i < st->restartable_count; ++i) {
            snapshot_put_u64(out, st->restartable[i].location);
            snapshot_put_u16(out, st->restartable[i].length);
            snapshot_put_u16(out, st->restartable[i].recovery_offset);
            snapshot_put_u32(out, st->restartable[i].flags);
        }
    }
    // Active Darwin ports + queued in-process Mach packets.
    uint32_t active_ports = 0;
    for (uint32_t i = 0; i < st->port_slots; ++i) {
        const DarwinPort *p = darwin_port_at((DarwinAbiState *)st, i);
        if (p && p->name) ++active_ports;
    }
    snapshot_put_u32(out, st->port_slots);
    snapshot_put_u32(out, active_ports);
    for (uint32_t i = 0; i < st->port_slots; ++i) {
        const DarwinPort *p = darwin_port_at((DarwinAbiState *)st, i);
        if (!p || !p->name) continue;
        snapshot_put_u32(out, i);
        snapshot_put_u64(out, p->guard);
        snapshot_put_u64(out, p->watch_identity);
        snapshot_put_u32(out, (uint32_t)p->watch_pid);
        snapshot_put_u32(out, p->name);
        snapshot_put_u32(out, p->options);
        snapshot_put_u32(out, p->queue_limit);
        snapshot_put_u32(out, p->send_refs);
        snapshot_put_u32(out, p->send_once_refs);
        snapshot_put_u32(out, p->kind);
        snapshot_put_u32(out, p->slot);
        snapshot_put_u32(out, p->dead_refs);
        snapshot_put_u32(out, p->endpoint);
        snapshot_put_u32(out, p->sequence);
        snapshot_put_u32(out, p->channel);
        snapshot_put_u32(out, (uint32_t)p->channel_owner);
        snapshot_put_u32(out, p->sets);
        snapshot_put_u32(out, p->timer);
        snapshot_put_u64(out, p->timer_expiration);
        snapshot_put_u64(out, (uint64_t)p->timer_deadline);
        snapshot_put_u32(out, p->service_flags);
        snapshot_put_u16(out, p->iokit_object);
        snapshot_put_u64(out, p->iokit_matches);
        snapshot_put_u64(out, p->iokit_remaining);
        snapshot_put_u32(out, p->object.index);
        snapshot_put_u32(out, p->object.generation);
        snapshot_put_u32(out, (uint32_t)p->count);
        snapshot_put_u32(out, p->make_send_count);
        snapshot_put_u32(out, p->dead_name_notify);
        snapshot_put_u32(out, p->no_senders_notify);
        snapshot_put_u32(out, p->no_senders_sync);
        snapshot_put_u32(out, p->send_possible_notify);
        snapshot_put_u8(out, p->send_possible_armed);
        snapshot_put_u8(out, p->counted_sender);
        snapshot_put_u8(out, p->members ? 1 : 0);
        if (p->members) snapshot_put_bytes(out, p->members, DARWIN_PORT_WORDS * sizeof(uint64_t));
        uint32_t pkt_count = 0;
        for (const DarwinMachPacket *pkt = p->messages; pkt; pkt = pkt->next) ++pkt_count;
        snapshot_put_u32(out, pkt_count);
        for (const DarwinMachPacket *pkt = p->messages; pkt; pkt = pkt->next) {
            uint32_t body_len = pkt->header.size >= sizeof(DarwinMachHeader)
                                    ? pkt->header.size - (uint32_t)sizeof(DarwinMachHeader)
                                    : 0;
            snapshot_put_u32(out, (uint32_t)pkt->from_channel);
            snapshot_put_bytes(out, &pkt->header, sizeof(pkt->header));
            snapshot_put_bytes(out, pkt->audit, sizeof(pkt->audit));
            snapshot_put_u32(out, pkt->backup_name);
            snapshot_put_u64(out, pkt->backup_guard);
            snapshot_put_u32(out, body_len);
            if (body_len) snapshot_put_bytes(out, pkt->body, body_len);
        }
    }
    // Workqueue state (events & workloops; hashes & bitsets rebuilt on restore).
    const DarwinWorkqueue *wq = &st->workqueue;
    snapshot_put_u64(out, wq->pthread_entry);
    snapshot_put_u64(out, wq->workqueue_entry);
    snapshot_put_bytes(out, &wq->registration, sizeof(wq->registration));
    snapshot_put_bytes(out, &wq->config, sizeof(wq->config));
    snapshot_put_u32(out, wq->pthread_size);
    snapshot_put_u32(out, wq->opened);
    snapshot_put_u32(out, wq->workers);
    snapshot_put_u32(out, wq->memory_pressure_started);
    snapshot_put_bytes(out, wq->pending, version >= 5 ? sizeof(wq->pending) : 2 * sizeof(wq->pending[0]));
    uint32_t wl_count = 0;
    for (size_t i = 0; i < DARWIN_WORKQ_WORKLOOPS_MAX; ++i)
        if (wq->workloops[i].id) ++wl_count;
    snapshot_put_u32(out, wl_count);
    for (size_t i = 0; i < DARWIN_WORKQ_WORKLOOPS_MAX; ++i) {
        if (!wq->workloops[i].id) continue;
        snapshot_put_u64(out, wq->workloops[i].id);
        snapshot_put_u32(out, wq->workloops[i].event_count);
    }
    uint32_t ev_count = 0;
    for (size_t i = 0; i < wq->event_high_water && i < DARWIN_WORKQ_EVENTS_MAX; ++i)
        if (wq->events[i].event.filter) ++ev_count;
    snapshot_put_u32(out, ev_count);
    for (size_t i = 0; i < wq->event_high_water && i < DARWIN_WORKQ_EVENTS_MAX; ++i) {
        if (!wq->events[i].event.filter) continue;
        snapshot_put_u32(out, (uint32_t)i);
        snapshot_put_bytes(out, &wq->events[i], sizeof(wq->events[i]));
    }
    // Per-thread Darwin state.
    uint32_t tcount = 0;
    for (const KernelTask *t = process->tasks; t; t = t->next_task) ++tcount;
    snapshot_put_u32(out, tcount);
    for (const KernelTask *t = process->tasks; t; t = t->next_task) {
        snapshot_put_u32(out, (uint32_t)t->tid);
        snapshot_put_u64(out, kernel_darwin_thread(t)->stack_bottom);
        snapshot_put_u64(out, kernel_darwin_thread(t)->pthread);
        snapshot_put_u64(out, kernel_darwin_thread(t)->workloop);
        snapshot_put_u32(out, kernel_darwin_thread(t)->self_port);
        snapshot_put_u32(out, kernel_darwin_thread(t)->special_reply_port);
        snapshot_put_u32(out, kernel_darwin_thread(t)->priority);
        snapshot_put_u32(out, kernel_darwin_thread(t)->voucher);
        snapshot_put_u32(out, kernel_darwin_thread(t)->restart_pending);
        snapshot_put_u32(out, kernel_darwin_thread(t)->event_manager);
    }
    snapshot_end(out);
}

int kernel_darwin_snapshot_restore(SnapshotReader *in, unsigned version, KernelProcess *process,
                                   KernelTask *const *tasks, size_t task_count) {
    if (!in || !process) return 0;
    if (kernel_darwin_attach(process)) return -LINUX_ENOMEM;
    DarwinAbiState *st = kernel_darwin_state(process);
    if (!st->channels && process->instance) st->channels = process->instance->channels;
    st->shared_cache_base = snapshot_get_u64(in);
    st->platform_code = (enum DarwinPlatformCode)snapshot_get_u32(in);
    st->next_port = snapshot_get_u32(in);
    st->host_refs = snapshot_get_u32(in);
    st->bootstrap_refs = snapshot_get_u32(in);
    st->bootstrap.channel = snapshot_get_u32(in);
    st->bootstrap.cleared = (int)snapshot_get_u32(in);
    st->task_access_channel = snapshot_get_u32(in);
    if (version >= 3) st->debug_control_channel = snapshot_get_u32(in);
    st->clock_refs[0] = snapshot_get_u32(in);
    st->clock_refs[1] = snapshot_get_u32(in);
    st->registered_ports[0] = snapshot_get_u32(in);
    st->registered_ports[1] = snapshot_get_u32(in);
    st->registered_ports[2] = snapshot_get_u32(in);
    st->restartable_count = snapshot_get_u32(in);
    st->restartable_sync = snapshot_get_u32(in);
    st->audit_graphics = snapshot_get_u32(in);
    st->audit_refs = snapshot_get_u32(in);
    st->last_activity_id = snapshot_get_u32(in);
    st->storage_folders = (int)snapshot_get_u32(in);
    snapshot_get_bytes(in, st->executable_uuid, sizeof(st->executable_uuid));
    for (int hi = 0; hi < 3; ++hi) {
        st->hid_queues[hi].wake_port = snapshot_get_u32(in);
        st->hid_queues[hi].queue_size = snapshot_get_u32(in);
        st->hid_queues[hi].queue_addr = snapshot_get_u64(in);
        st->hid_queues[hi].last_raw = snapshot_get_u64(in);
        st->hid_queues[hi].has_last = (int)snapshot_get_u32(in);
    }
    if (st->restartable_count > 64) return -LINUX_EINVAL;
    for (uint32_t i = 0; i < st->restartable_count; ++i) {
        st->restartable[i].location = snapshot_get_u64(in);
        st->restartable[i].length = snapshot_get_u16(in);
        st->restartable[i].recovery_offset = snapshot_get_u16(in);
        st->restartable[i].flags = snapshot_get_u32(in);
    }
    uint32_t port_slots = snapshot_get_u32(in);
    uint32_t active_ports = snapshot_get_u32(in);
    if (port_slots > DARWIN_PORTS || active_ports > port_slots) return -LINUX_EINVAL;
    for (uint32_t pg = 0; pg * DARWIN_PORT_PAGE < port_slots; ++pg) {
        if (!st->port_pages[pg]) {
            st->port_pages[pg] = calloc(DARWIN_PORT_PAGE, sizeof(DarwinPort));
            if (!st->port_pages[pg]) return -LINUX_ENOMEM;
        }
    }
    st->port_slots = port_slots;
    for (uint32_t n = 0; n < active_ports; ++n) {
        uint32_t idx = snapshot_get_u32(in);
        if (idx >= port_slots || in->error) return -LINUX_EINVAL;
        DarwinPort *p = darwin_port_at(st, idx);
        memset(p, 0, sizeof(*p));
        p->guard = snapshot_get_u64(in);
        p->watch_identity = snapshot_get_u64(in);
        p->watch_pid = (int32_t)snapshot_get_u32(in);
        p->name = snapshot_get_u32(in);
        p->options = snapshot_get_u32(in);
        p->queue_limit = snapshot_get_u32(in);
        p->send_refs = snapshot_get_u32(in);
        p->send_once_refs = snapshot_get_u32(in);
        p->kind = snapshot_get_u32(in);
        p->slot = snapshot_get_u32(in);
        p->dead_refs = snapshot_get_u32(in);
        p->endpoint = snapshot_get_u32(in);
        p->sequence = snapshot_get_u32(in);
        p->channel = snapshot_get_u32(in);
        p->channel_owner = (int32_t)snapshot_get_u32(in);
        p->sets = snapshot_get_u32(in);
        p->timer = snapshot_get_u32(in);
        p->timer_expiration = snapshot_get_u64(in);
        p->timer_deadline = (int64_t)snapshot_get_u64(in);
        p->service_flags = snapshot_get_u32(in);
        uint16_t saved_iokit_object = snapshot_get_u16(in);
        p->iokit_object = version >= 4 ? saved_iokit_object : darwin_snapshot_iokit_tag(saved_iokit_object);
        if (version >= 2) {
            p->iokit_matches = version >= 4 ? snapshot_get_u64(in) : snapshot_get_u32(in);
            p->iokit_remaining = version >= 4 ? snapshot_get_u64(in) : snapshot_get_u32(in);
            uint32_t obj_idx = snapshot_get_u32(in);
            uint32_t obj_gen = snapshot_get_u32(in);
            if (obj_idx && process->instance && process->instance->objects && process->instance->snapshot_coord &&
                (p->kind == DARWIN_PORT_MEMORY_ENTRY || p->kind == DARWIN_PORT_SURFACE)) {
                const KernelSnapshotDarwinBacking *b =
                    snapshot_coord_find_darwin_backing(process->instance->snapshot_coord, obj_idx, obj_gen);
                if (b && kernel_object_darwin_backing_attach(process->instance->objects, b->new_id) == 0)
                    p->object = b->new_id;
            }
        } else {
            p->iokit_matches = snapshot_get_u16(in);
            p->iokit_remaining = snapshot_get_u16(in);
        }
        p->count = (int32_t)snapshot_get_u32(in);
        p->make_send_count = snapshot_get_u32(in);
        p->dead_name_notify = snapshot_get_u32(in);
        p->no_senders_notify = snapshot_get_u32(in);
        p->no_senders_sync = snapshot_get_u32(in);
        p->send_possible_notify = snapshot_get_u32(in);
        p->send_possible_armed = snapshot_get_u8(in);
        p->counted_sender = snapshot_get_u8(in);
        uint8_t has_members = snapshot_get_u8(in);
        if (has_members) {
            p->members = calloc(DARWIN_PORT_WORDS, sizeof(uint64_t));
            if (!p->members) return -LINUX_ENOMEM;
            snapshot_get_bytes(in, p->members, DARWIN_PORT_WORDS * sizeof(uint64_t));
        }
        uint32_t pkt_count = snapshot_get_u32(in);
        for (uint32_t k = 0; k < pkt_count; ++k) {
            int from_ch = (int)snapshot_get_u32(in);
            DarwinMachHeader hdr;
            uint32_t audit[8];
            snapshot_get_bytes(in, &hdr, sizeof(hdr));
            snapshot_get_bytes(in, audit, sizeof(audit));
            uint32_t bname = snapshot_get_u32(in);
            uint64_t bguard = snapshot_get_u64(in);
            uint32_t body_len = snapshot_get_u32(in);
            if (body_len > MACH_MESSAGE_MAX || in->error) return -LINUX_EINVAL;
            DarwinMachPacket *pkt = calloc(1, sizeof(*pkt) + ((body_len + 3u) & ~3u));
            if (!pkt) return -LINUX_ENOMEM;
            pkt->from_channel = from_ch;
            pkt->header = hdr;
            memcpy(pkt->audit, audit, sizeof(audit));
            pkt->backup_name = bname;
            pkt->backup_guard = bguard;
            if (body_len) snapshot_get_bytes(in, pkt->body, body_len);
            if (p->last_message) p->last_message->next = pkt;
            else p->messages = pkt;
            p->last_message = pkt;
            ++p->message_count;
        }
    }
    darwin_rebuild_port_indices(st);
    DarwinWorkqueue *wq = &st->workqueue;
    memset(wq, 0, sizeof(*wq));
    wq->pthread_entry = snapshot_get_u64(in);
    wq->workqueue_entry = snapshot_get_u64(in);
    snapshot_get_bytes(in, &wq->registration, sizeof(wq->registration));
    snapshot_get_bytes(in, &wq->config, sizeof(wq->config));
    wq->pthread_size = snapshot_get_u32(in);
    wq->opened = snapshot_get_u32(in);
    wq->workers = snapshot_get_u32(in);
    wq->memory_pressure_started = snapshot_get_u32(in);
    snapshot_get_bytes(in, wq->pending, version >= 5 ? sizeof(wq->pending) : 2 * sizeof(wq->pending[0]));
    uint32_t wl_count = snapshot_get_u32(in);
    if (wl_count > DARWIN_WORKQ_WORKLOOPS_MAX) return -LINUX_EINVAL;
    for (uint32_t i = 0; i < wl_count; ++i) {
        wq->workloops[i].id = snapshot_get_u64(in);
        wq->workloops[i].event_count = snapshot_get_u32(in);
    }
    uint32_t ev_count = snapshot_get_u32(in);
    if (ev_count > DARWIN_WORKQ_EVENTS_MAX) return -LINUX_EINVAL;
    for (uint32_t i = 0; i < ev_count; ++i) {
        uint32_t idx = snapshot_get_u32(in);
        if (idx >= DARWIN_WORKQ_EVENTS_MAX || in->error) return -LINUX_EINVAL;
        snapshot_get_bytes(in, &wq->events[idx], sizeof(wq->events[idx]));
        if (wq->events[idx].event.filter == -8) { // EVFILT_MACHPORT: resync pending with restored queue
            const DarwinPort *port = kernel_darwin_receive_port(st, (uint32_t)wq->events[idx].event.ident);
            wq->events[idx].pending = (port && port->message_count) ? 1u : 0u;
        }
    }
    kernel_darwin_workqueue_rebuild_index(wq);
    uint32_t tcount = snapshot_get_u32(in);
    for (uint32_t i = 0; i < tcount; ++i) {
        int32_t tid = (int32_t)snapshot_get_u32(in);
        uint64_t sb = snapshot_get_u64(in);
        uint64_t pt = snapshot_get_u64(in);
        uint64_t wl = snapshot_get_u64(in);
        uint32_t sp = snapshot_get_u32(in);
        uint32_t srp = snapshot_get_u32(in);
        uint32_t prio = snapshot_get_u32(in);
        uint32_t vch = snapshot_get_u32(in);
        uint32_t rp = snapshot_get_u32(in);
        uint32_t em = snapshot_get_u32(in);
        KernelTask *matched = NULL;
        for (size_t j = 0; j < task_count; ++j) {
            if (tasks[j] && tasks[j]->tid == tid) {
                matched = tasks[j];
                break;
            }
        }
        if (!matched) {
            for (KernelTask *t = process->tasks; t; t = t->next_task) {
                if (t->tid == tid) {
                    matched = t;
                    break;
                }
            }
        }
        if (matched) {
            if (kernel_darwin_thread_attach(matched, NULL)) return -LINUX_ENOMEM;
            DarwinAbiThread *thread = kernel_darwin_thread(matched);
            thread->stack_bottom = sb;
            thread->pthread = pt;
            thread->workloop = wl;
            thread->self_port = sp;
            thread->special_reply_port = srp;
            thread->priority = prio;
            thread->voucher = vch;
            thread->restart_pending = rp;
            thread->event_manager = em;
        }
    }
    st->mach_poll_dirty = 1;
    return in->error;
}
