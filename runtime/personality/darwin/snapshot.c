// Darwin personality snapshot save/restore (ports, kevents, registrations, workqueue state).
// Split from personality/darwin/syscall.c (shared internal helpers in personality/darwin/internal.h).

#include "personality/darwin/internal.h"
#include "personality/darwin/surface.h"
#include "core/instance/instance.h"
#include "core/snapshot/session_coord.h"
#include "core/snapshot/format.h"
#include "core/snapshot/lazy.h"
#include "core/snapshot/personality.h"
#include "core/snapshot/snapshot.h"
#include "core/snapshot/snapshot_process_table.h"
#include "core/fd/files.h"
#include "core/host_memory.h"
#include "core/task/sys_process.h"
#include "core/instance/channel.h"
#include "abi/darwin/cache.h"
#include "core/linux_errno.h"
#include "core/task/task.h"

#include <stdio.h>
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
    // pool (version 5) when a cooperative request needs to survive,
    // and version 6 when Darwin surfaces or GPU state need to survive.
    unsigned version = 4;
    for (unsigned q = 1; q <= 6; ++q)
        if (st->workqueue.pending[DARWIN_WORKQ_COOPERATIVE][q]) version = 5;
    if (st->surfaces || st->gpu_ready || st->workqueue.workloop_high) version = 6;
    snapshot_begin(out, SNAPSHOT_PERSONALITY_PROCESS, SNAPSHOT_REQUIRED | SNAPSHOT_VERSION(version));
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
        if (version >= 6) snapshot_put_u64(out, wq->workloops[i].dq_addr);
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
        snapshot_put_u32(out, kernel_darwin_thread(t)->event_manager |
                                  (kernel_darwin_thread(t)->mach_send_done ? 0x80000000u : 0u));
    }
    if (version >= 6) {
        kernel_darwin_surfaces_snapshot_save(out, st);
        snapshot_put_u8(out, st->gpu_ready ? 1 : 0);
        if (st->gpu_ready) kernel_gpu_snapshot_save((KernelGpuContext *)&st->gpu, out);
        KernelProcessTable *ptable = kernel_process_table(process);
        KernelDarwinEntitlements *ent = calloc(1, sizeof(*ent));
        uint32_t audit_ver = 0;
        int has_ent = ent && ptable &&
                      kernel_ptable_darwin_get_entitlements(ptable, process->pid, ent, &audit_ver) == 0 &&
                      (audit_ver || ent->identity_verified || ent->has_cdhash || ent->identity[0] || ent->size || ent->xml_size);
        snapshot_put_u8(out, has_ent ? 1 : 0);
        if (has_ent) {
            snapshot_put_u32(out, audit_ver);
            snapshot_put_u8(out, ent->identity_verified);
            snapshot_put_u8(out, ent->has_cdhash);
            snapshot_put_bytes(out, ent->cdhash, sizeof(ent->cdhash));
            snapshot_put_string(out, ent->identity);
            snapshot_put_string(out, ent->team_id);
            uint32_t bsz = ent->size <= sizeof(ent->bytes) ? ent->size : 0;
            uint32_t xsz = ent->xml_size <= sizeof(ent->xml_bytes) ? ent->xml_size : 0;
            snapshot_put_u32(out, bsz);
            if (bsz) snapshot_put_bytes(out, ent->bytes, bsz);
            snapshot_put_u32(out, xsz);
            if (xsz) snapshot_put_bytes(out, ent->xml_bytes, xsz);
        }
        free(ent);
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
                const KernelSnapshotObjectMove *b =
                    snapshot_coord_object_moved(process->instance->snapshot_coord, obj_idx, obj_gen);
                if (b && kernel_object_backing_attach(process->instance->objects, b->new_id) == 0)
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
        if (version >= 6) wq->workloops[i].dq_addr = snapshot_get_u64(in);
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
        } else if (wq->events[idx].event.filter == DARWIN_EVFILT_PROC && wq->events[idx].process_watch) {
            // Re-register EVFILT_PROC watches in the restored KernelPidTable; saved slot indices
            // would otherwise alias newly allocated watches for post-restore processes and steal
            // their NOTE_EXEC/NOTE_EXIT notifications.
            enum {
                DARWIN_NOTE_EXIT = 0x80000000u,
                DARWIN_NOTE_FORK = 0x40000000u,
                DARWIN_NOTE_EXEC = 0x20000000u,
                DARWIN_NOTE_EXITSTATUS = 0x04000000u,
            };
            uint32_t notes = wq->events[idx].event.fflags;
            uint32_t interest = (notes & DARWIN_NOTE_FORK ? KERNEL_PROC_FORK : 0) |
                                (notes & DARWIN_NOTE_EXEC ? KERNEL_PROC_EXEC : 0) |
                                (notes & (DARWIN_NOTE_EXIT | DARWIN_NOTE_EXITSTATUS) ? KERNEL_PROC_EXIT : 0);
            KernelProcessTable *ptable = kernel_process_table(process);
            int watch = (ptable && wq->events[idx].event.ident > 0 && wq->events[idx].event.ident <= INT32_MAX)
                            ? kernel_ptable_watch(ptable, process->pid, (int32_t)wq->events[idx].event.ident,
                                                  interest, NULL, 0)
                            : -LINUX_ESRCH;
            wq->events[idx].process_watch = watch > 0 ? (unsigned)watch : 0u;
            wq->events[idx].pending = 0;
            wq->events[idx].lifecycle = (KernelProcessLifecycle){0};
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
            thread->event_manager = em & ~0x80000000u;
            thread->mach_send_done = (em & 0x80000000u) != 0;
        }
    }
    if (version >= 6) {
        if (kernel_darwin_surfaces_snapshot_restore(in, process)) return -LINUX_EINVAL;
        uint8_t has_gpu = snapshot_get_u8(in);
        if (has_gpu) {
            if (kernel_gpu_snapshot_restore(&st->gpu, in)) return -LINUX_EINVAL;
            st->gpu_ready = 1;
        }
        uint8_t has_ent = snapshot_get_u8(in);
        if (has_ent) {
            KernelDarwinEntitlements *ent = calloc(1, sizeof(*ent));
            if (!ent) return -LINUX_ENOMEM;
            uint32_t audit_ver = snapshot_get_u32(in);
            ent->identity_verified = snapshot_get_u8(in);
            ent->has_cdhash = snapshot_get_u8(in);
            snapshot_get_bytes(in, ent->cdhash, sizeof(ent->cdhash));
            snapshot_get_string(in, ent->identity, sizeof(ent->identity));
            snapshot_get_string(in, ent->team_id, sizeof(ent->team_id));
            ent->size = snapshot_get_u32(in);
            if (ent->size > sizeof(ent->bytes) || in->error) { free(ent); return -LINUX_EINVAL; }
            if (ent->size) snapshot_get_bytes(in, ent->bytes, ent->size);
            ent->xml_size = snapshot_get_u32(in);
            if (ent->xml_size > sizeof(ent->xml_bytes) || in->error) { free(ent); return -LINUX_EINVAL; }
            if (ent->xml_size) snapshot_get_bytes(in, ent->xml_bytes, ent->xml_size);
            if (!in->error && kernel_process_table(process))
                kernel_ptable_darwin_restore_entitlements(kernel_process_table(process), process->pid, ent, audit_ver);
            free(ent);
        }
    }
    st->mach_poll_dirty = 1;
    st->cached_pid_version_pid = 0;
    return in->error;
}

// ---- What the core of the snapshot asks (core/snapshot/personality.h) ------------------------------

#define FAIL(context, error, ...) kernel_snapshot_fail((context)->message, sizeof((context)->message), error, __VA_ARGS__)

static uint64_t snapshot_identity_sign(uint64_t target, uint64_t modifier, int data_key) {
    (void)modifier;
    (void)data_key;
    return target;
}

// Steps through [cur, region.start + region.size) splitting at DarwinCacheBacking boundaries so
// coalesced dyld_shared_cache regions (read-only OR writable __DATA) emit zero-copy
// REGION_RO_FILE / REGION_RO_FILE_REBASED / REGION_RW_FILE_REBASED records.
static const DarwinCacheBacking *find_darwin_cache_piece(const KernelProcess *process, GuestRegion region,
                                                         uint64_t cur, uint64_t *piece_end,
                                                         uint64_t *out_offset) {
    uint64_t reg_end = region.start.value + region.size;
    if (!process || cur >= reg_end) {
        *piece_end = reg_end;
        return NULL;
    }
    int want_writable = (region.permissions & GUEST_WRITE) ? 1 : 0;
    uint64_t next_start = reg_end;
    uint32_t count;
    const DarwinCacheBacking *b = kernel_darwin_cache_backings(process, &count);
    for (const DarwinCacheBacking *end = b + count; b < end; ++b) {
        if (b->path[0] != '/' || !b->size || (int)b->writable != want_writable) continue;
        uint64_t b_end = b->guest_start + b->size;
        if (cur >= b->guest_start && cur < b_end) {
            // Rebased segments must match full segment bounds so v5 slide_info applies cleanly.
            if (!b->slide_info_size || (cur == b->guest_start && b_end <= reg_end)) {
                *piece_end = b_end < reg_end ? b_end : reg_end;
                if (out_offset) *out_offset = b->file_offset + (cur - b->guest_start);
                return b;
            }
        }
        if (b->guest_start > cur && b->guest_start < next_start) next_start = b->guest_start;
    }
    *piece_end = next_start;
    return NULL;
}

static int darwin_region_overlaps_cache(const KernelProcess *process, GuestRegion region) {
    uint32_t count = 0;
    const DarwinCacheBacking *b = process ? kernel_darwin_cache_backings(process, &count) : NULL;
    if (!count) return 0;
    int want_writable = (region.permissions & GUEST_WRITE) ? 1 : 0;
    uint64_t reg_start = region.start.value, reg_end = reg_start + region.size;
    for (const DarwinCacheBacking *end = b + count; b < end; ++b) {
        if (b->path[0] == '/' && b->size && (int)b->writable == want_writable &&
            b->guest_start < reg_end && b->guest_start + b->size > reg_start)
            return 1;
    }
    return 0;
}

static int darwin_piece(const KernelSnapshotSave *save, GuestRegion region, uint64_t from, KernelSnapshotPiece *out) {
    uint64_t end = region.start.value + region.size, offset = 0;
    if (darwin_region_overlaps_cache(save->process, region)) {
        const DarwinCacheBacking *cache = find_darwin_cache_piece(save->process, region, from, &end, &offset);
        int rebased = cache && (cache->writable || cache->slide_info_size);
        *out = (KernelSnapshotPiece){
            .end = end,
            .kind = !cache ? REGION_MEMORY : !rebased ? REGION_RO_FILE :
                    cache->writable ? REGION_RW_FILE_REBASED : REGION_RO_FILE_REBASED,
            .has_pages = !cache || cache->writable,
            .backing = cache,
            .offset = offset,
        };
        return 1;
    }
    KernelObjects *objects = save->memory->memory->objects;
    KernelObjectKey key = {0};
    if (!(region.permissions & GUEST_SHARED) || !kernel_object_valid(region.object) || !objects ||
        kernel_object_key(objects, region.object, &key) ||
        (key.kind != KERNEL_OBJECT_BACKED_MEMORY && key.kind != KERNEL_OBJECT_BACKED_SURFACE) ||
        !save->process->instance || !save->process->instance->fetch_handle)
        return 0;
    *out = (KernelSnapshotPiece){.end = end, .kind = REGION_PERSONALITY_OBJECT};
    return 1;
}

static void darwin_put_piece(SnapshotWriter *out, GuestRegion region, const KernelSnapshotPiece *piece) {
    if (piece->kind == REGION_PERSONALITY_OBJECT) {
        snapshot_put_u32(out, region.object.index);
        snapshot_put_u32(out, region.object.generation);
        snapshot_put_u64(out, region.offset);
        return;
    }
    const DarwinCacheBacking *cache = piece->backing;
    snapshot_put_string(out, cache->path);
    snapshot_put_u64(out, piece->offset);
    if (piece->kind == REGION_RO_FILE) return;
    snapshot_put_string(out, cache->slide_info_path);
    snapshot_put_u64(out, cache->slide_info_offset);
    snapshot_put_u64(out, cache->slide_info_size);
    snapshot_put_u64(out, cache->cache_first);
    snapshot_put_u64(out, cache->cache_guest_base);
    snapshot_put_u64(out, cache->cache_span);
}

static int read_whole(const GuestFdResource *file, unsigned char *out, size_t size, uint64_t offset) {
    for (size_t done = 0; done < size;) {
        int64_t got = file->ops && file->ops->pread
                          ? file->ops->pread(file->metadata, out + done, size - done, (int64_t)(offset + done))
                          : -LINUX_EIO;
        if (got <= 0) return got < 0 ? (int)got : -LINUX_EIO;
        done += (size_t)got;
    }
    return 0;
}

// `size` bytes at `offset` of the guest file `path`, to free; NULL with *error.
static unsigned char *read_guest_file(KernelFiles *files, const char *path, uint64_t offset, size_t size, int *error) {
    unsigned char *bytes = malloc(size);
    GuestFileDescription *file = NULL;
    *error = bytes ? kernel_files_open(files, path, KOPEN_RDONLY | KOPEN_NONBLOCK, &file) : -LINUX_ENOMEM;
    if (!*error) {
        *error = read_whole(guest_file_resource(file), bytes, size, offset);
        guest_file_release(file);
    }
    if (*error) free(bytes), bytes = NULL;
    return bytes;
}

// The pages of a writable cache segment as the file and its slide make them.
typedef struct {
    const DarwinCacheBacking *cache;
    GuestFileDescription *file;
    unsigned char *slide;
    size_t page;
    unsigned char bytes[];
} CleanCache;

static void darwin_clean_close(void *context) {
    CleanCache *clean = context;
    if (clean->file) guest_file_release(clean->file);
    free(clean->slide);
    free(clean);
}

static void *darwin_clean_open(const KernelSnapshotSave *save, const KernelSnapshotPiece *piece, size_t page) {
    const DarwinCacheBacking *cache = piece->backing;
    if (!save->files || cache->slide_info_size > (64u << 20)) return NULL;
    CleanCache *clean = calloc(1, sizeof(*clean) + page);
    if (!clean) return NULL;
    clean->cache = cache;
    clean->page = page;
    int error = kernel_files_open(save->files, cache->path, KOPEN_RDONLY | KOPEN_NONBLOCK, &clean->file);
    if (!error && cache->slide_info_size)
        clean->slide = read_guest_file(save->files, cache->slide_info_path, cache->slide_info_offset,
                                       (size_t)cache->slide_info_size, &error);
    if (!error) return clean;
    darwin_clean_close(clean);
    return NULL;
}

static const void *darwin_clean_page(void *context, uint64_t address) {
    CleanCache *clean = context;
    const DarwinCacheBacking *cache = clean->cache;
    uint64_t index = (address - cache->guest_start) / clean->page;
    if (read_whole(guest_file_resource(clean->file), clean->bytes, clean->page, cache->file_offset + index * clean->page))
        return NULL;
    if (clean->slide &&
        darwin_cache_rebase_v5_page(clean->bytes, clean->page, (uint32_t)index, clean->slide,
                                    (size_t)cache->slide_info_size, cache->cache_first,
                                   (uintptr_t)cache->cache_guest_base, cache->cache_span, snapshot_identity_sign))
        return NULL;
    return clean->bytes;
}

static int all_zero(const unsigned char *bytes, size_t size) {
    return !size || (!bytes[0] && !memcmp(bytes, bytes + 1, size - 1));
}

static int darwin_save_objects(KernelSnapshotSave *save, SnapshotWriter *out) {
    Instance *inst = save->process ? save->process->instance : NULL;
    if (!inst || !inst->objects || !inst->objects->table || !inst->fetch_handle) return 0;
    const KernelObjectTable *table = inst->objects->table;
    uint32_t limit = table->records_used;
    if (limit > KERNEL_OBJECTS) limit = KERNEL_OBJECTS;
    uint32_t count = 0;
    for (uint32_t i = 1; i < limit; ++i) {
        const KernelObjectRecord *r = &table->records[i];
        if ((r->kind != KERNEL_OBJECT_BACKED_MEMORY && r->kind != KERNEL_OBJECT_BACKED_SURFACE) ||
            !r->generation || !r->key[1])
            continue;
        if (count < SNAPSHOT_OBJECT_MOVES_MAX) ++count;
    }
    if (!count) return 0;
    unsigned char *comp_buf = malloc(65536);
    if (!comp_buf) return FAIL(save, -LINUX_ENOMEM, "out of memory saving Darwin shared backings");
    snapshot_begin(out, SNAPSHOT_PERSONALITY_OBJECTS, SNAPSHOT_REQUIRED | SNAPSHOT_VERSION(1));
    snapshot_put_u32(out, count);
    uint32_t emitted = 0;
    int error = 0;
    for (uint32_t i = 1; i < limit && emitted < count; ++i) {
        const KernelObjectRecord *r = &table->records[i];
        if ((r->kind != KERNEL_OBJECT_BACKED_MEMORY && r->kind != KERNEL_OBJECT_BACKED_SURFACE) ||
            !r->generation || !r->key[1])
            continue;
        uint64_t size = r->key[1];
        snapshot_put_u32(out, i);
        snapshot_put_u32(out, r->generation);
        snapshot_put_u32(out, r->kind);
        snapshot_put_u64(out, size);
        int64_t fd = -1;
        if (inst->fetch_handle(inst, (int64_t)r->key[0], 0, &fd) == 0 && fd >= 0) {
            uint64_t file_size = host_memory_size(fd);
            uint64_t scan_size = size < file_size ? size : file_size;
            uint64_t first = scan_size ? host_memory_next_data(fd, 0, scan_size) : scan_size;
            if (first < scan_size) {
                const unsigned char *view = host_memory_map(fd, scan_size);
                if (view) {
                    for (uint64_t off = first & ~(uint64_t)65535u; off < scan_size; ) {
                        uint64_t next_data = host_memory_next_data(fd, off, scan_size);
                        if (next_data >= scan_size) break;
                        if (next_data > off) off = next_data & ~(uint64_t)65535u;
                        uint32_t chunk = (scan_size - off > 65536u) ? 65536u : (uint32_t)(scan_size - off);
                        if (!all_zero(view + off, chunk)) {
                            size_t comp_len = 0;
                            uint8_t codec = SNAPSHOT_LAZY_CODEC_RAW;
                            const void *payload = view + off;
                            uint32_t stored_len = chunk;
                            if (snapshot_lz4_compress(view + off, chunk, comp_buf, chunk, &comp_len) == 0 &&
                                comp_len > 0 && comp_len < chunk) {
                                codec = SNAPSHOT_LAZY_CODEC_LZ4;
                                payload = comp_buf;
                                stored_len = (uint32_t)comp_len;
                            }
                            snapshot_put_u64(out, off);
                            snapshot_put_u32(out, chunk);
                            snapshot_put_u32(out, stored_len);
                            snapshot_put_u8(out, codec);
                            snapshot_put_bytes(out, payload, stored_len);
                        }
                        off += chunk;
                    }
                    host_memory_unmap((void *)view, scan_size);
                }
            }
            host_memory_close(fd);
        }
        snapshot_put_u64(out, 0);
        snapshot_put_u32(out, 0); // end-of-backing chunk sentinel
        ++emitted;
        if (out->error) {
            error = out->error;
            break;
        }
    }
    free(comp_buf);
    if (!error) snapshot_end(out);
    else snapshot_cancel(out);
    return error;
}

static void darwin_restored(Instance *inst, GuestMemory *memory) {
    KernelSnapshotCoord *coord = inst ? inst->snapshot_coord : NULL;
    if (!coord || !memory || !coord->object_move_count) return;
    uint32_t count = coord->object_move_count;
    if (count > SNAPSHOT_OBJECT_MOVES_MAX) count = SNAPSHOT_OBJECT_MOVES_MAX;
    for (uint32_t i = 0; i < count; ++i)
        kernel_objects_unlisted(memory, coord->object_moves[i].new_id);
    coord->object_move_count = 0;
    kernel_instance_reap_backings(inst);
}

static int restore_ro_file_region(KernelSnapshotRestore *restore, SnapshotReader *in, GuestRegion region) {
    char path[sizeof(((DarwinCacheBacking *)0)->path)];
    snapshot_get_string(in, path, sizeof(path));
    uint64_t file_offset = snapshot_get_u64(in);
    const MmSpace *space = restore->memory;
    GuestMemory *memory = space->memory;
    if (in->error || path[0] != '/' || file_offset % memory->page_size || file_offset > UINT64_MAX - region.size)
        return FAIL(restore, -LINUX_EINVAL, "a read-only file mapping in the snapshot is damaged");
    if (!restore->mapped_file_handle)
        return FAIL(restore, -LINUX_ENOTSUP, "this worker cannot reopen a read-only file mapping");
    GuestFileDescription *description = NULL;
    int error = kernel_files_open(restore->files, path, KOPEN_RDONLY | KOPEN_NONBLOCK, &description);
    if (error) return FAIL(restore, error, "cannot reopen read-only mapped file %s", path);
    const GuestFdResource *file = guest_file_resource(description);
    MmSource source = {.writable = 0, .shared_no_write = 1};
    source.host_file = restore->mapped_file_handle(file, (KernelObjectId){0, 0});
    if (source.host_file < 0) error = (int)source.host_file;
    if (!error) error = space->host->map(space, region.start.value, region.size,
                                         mm_host_access(region.permissions), 0, &source, file_offset);
    if (!error && restore->mapped_code && (region.permissions & (GUEST_EXEC | GUEST_WRITE)) == GUEST_EXEC)
        restore->mapped_code(file, region.start.value, region.size, file_offset, region.permissions);
    guest_file_release(description);
    if (!error) error = mm_record_map(memory, region.start.value, region.size, region.permissions);
    if (error) return FAIL(restore, error, "cannot map %s back at 0x%llx", path, (unsigned long long)region.start.value);
    DarwinCacheBacking *b = restore->process ? kernel_darwin_cache_backing_new(restore->process) : NULL;
    if (b) {
        b->guest_start = region.start.value;
        b->size = region.size;
        b->file_offset = file_offset;
        snprintf(b->path, sizeof(b->path), "%.*s", (int)sizeof(b->path) - 1, path);
    }
    return 0;
}

typedef struct {
    const GuestMemory *memory;
    uint64_t start;
} RebaseGuestCtx;

static unsigned char *rebase_guest_page_at(void *ctx, uint64_t byte_offset) {
    const RebaseGuestCtx *rc = ctx;
    return (unsigned char *)guest_memory_data(rc->memory, rc->start + byte_offset);
}

static int restore_ro_file_rebased_region(KernelSnapshotRestore *restore, SnapshotReader *in,
                                          GuestRegion region, int writable) {
    char path[sizeof(((DarwinCacheBacking *)0)->path)], slide_path[sizeof(((DarwinCacheBacking *)0)->slide_info_path)];
    snapshot_get_string(in, path, sizeof(path));
    uint64_t file_offset = snapshot_get_u64(in);
    snapshot_get_string(in, slide_path, sizeof(slide_path));
    uint64_t slide_offset = snapshot_get_u64(in);
    uint64_t slide_size = snapshot_get_u64(in);
    uint64_t cache_first = snapshot_get_u64(in);
    uint64_t cache_guest_base = snapshot_get_u64(in);
    uint64_t cache_span = snapshot_get_u64(in);
    const MmSpace *space = restore->memory;
    GuestMemory *memory = space->memory;
    if (in->error || path[0] != '/' || (!writable && !slide_size) || (slide_size && slide_path[0] != '/') ||
        slide_size > (64u << 20) || file_offset % memory->page_size || file_offset > UINT64_MAX - region.size)
        return FAIL(restore, -LINUX_EINVAL, "a rebased file mapping in the snapshot is damaged");
    if (!restore->mapped_file_handle)
        return FAIL(restore, -LINUX_ENOTSUP, "this worker cannot reopen a file mapping");
    GuestFileDescription *description = NULL;
    int error = kernel_files_open(restore->files, path, KOPEN_RDONLY | KOPEN_NONBLOCK, &description);
    if (error) return FAIL(restore, error, "cannot reopen mapped file %s", path);
    const GuestFdResource *file = guest_file_resource(description);
    MmSource source = {.writable = 0, .shared_no_write = 1};
    source.host_file = restore->mapped_file_handle(file, (KernelObjectId){0, 0});
    if (source.host_file < 0) error = (int)source.host_file;
    // Map RW first so we can apply v5 slide rebase in place (and overlay dirty pages if writable).
    if (!error) error = space->host->map(space, region.start.value, region.size,
                                         GUEST_READ | GUEST_WRITE, 0, &source, file_offset);
    guest_file_release(description);
    if (error) return FAIL(restore, error, "cannot map %s back at 0x%llx", path, (unsigned long long)region.start.value);

    if (slide_size) {
        unsigned char *info_buf = malloc((size_t)slide_size);
        if (!info_buf) return FAIL(restore, -LINUX_ENOMEM, "out of memory reading slide info");
        GuestFileDescription *info_desc = NULL;
        error = kernel_files_open(restore->files, slide_path, KOPEN_RDONLY | KOPEN_NONBLOCK, &info_desc);
        if (!error) {
            const GuestFdResource *info_file = guest_file_resource(info_desc);
            size_t done = 0;
            while (done < (size_t)slide_size) {
                int64_t got = info_file->ops && info_file->ops->pread
                                  ? info_file->ops->pread(info_file->metadata, info_buf + done,
                                                          (size_t)slide_size - done, (int64_t)(slide_offset + done))
                                  : -LINUX_EIO;
                if (got <= 0) {
                    error = got < 0 ? (int)got : -LINUX_EIO;
                    break;
                }
                done += (size_t)got;
            }
            guest_file_release(info_desc);
        }
        if (!error) {
            RebaseGuestCtx rctx = {.memory = memory, .start = region.start.value};
            error = darwin_cache_rebase_v5_pages(rebase_guest_page_at, &rctx, (size_t)region.size,
                                                 info_buf, (size_t)slide_size,
                                                 cache_first, (uintptr_t)cache_guest_base, cache_span,
                                                 snapshot_identity_sign);
        }
        free(info_buf);
    }
    if (!error && !writable)
        error = space->host->protect(space, region.start.value, region.size, mm_host_access(region.permissions));
    if (!error) error = mm_record_map(memory, region.start.value, region.size, region.permissions);
    if (error) return FAIL(restore, error, "cannot rebase %s at 0x%llx", path, (unsigned long long)region.start.value);
    DarwinCacheBacking *b = restore->process ? kernel_darwin_cache_backing_new(restore->process) : NULL;
    if (b) {
        memset(b, 0, sizeof(*b));
        b->guest_start = region.start.value;
        b->size = region.size;
        b->file_offset = file_offset;
        b->slide_info_offset = slide_offset;
        b->slide_info_size = slide_size;
        b->cache_first = cache_first;
        b->cache_guest_base = cache_guest_base;
        b->cache_span = cache_span;
        b->writable = (uint8_t)(writable ? 1 : 0);
        snprintf(b->path, sizeof(b->path), "%.*s", (int)sizeof(b->path) - 1, path);
        snprintf(b->slide_info_path, sizeof(b->slide_info_path), "%.*s", (int)sizeof(b->slide_info_path) - 1, slide_path);
    }
    return 0;
}

static int restore_darwin_backing_region(KernelSnapshotRestore *restore, SnapshotReader *in, GuestRegion *mapped) {
    GuestRegion region = *mapped;
    uint32_t old_index = snapshot_get_u32(in);
    uint32_t old_gen = snapshot_get_u32(in);
    uint64_t offset = snapshot_get_u64(in);
    Instance *inst = restore->process ? restore->process->instance : NULL;
    KernelSnapshotCoord *coord = inst ? inst->snapshot_coord : NULL;
    if (in->error || !(region.permissions & GUEST_SHARED) || offset > UINT64_MAX - region.size ||
        !inst || !inst->fetch_handle || !coord)
        return FAIL(restore, -LINUX_EINVAL, "a Darwin shared backing mapping in the snapshot is damaged");
    const KernelSnapshotObjectMove *found = snapshot_coord_object_moved(coord, old_index, old_gen);
    if (!found || offset > found->size || region.size > found->size - offset)
        return FAIL(restore, -LINUX_EINVAL, "the snapshot references an unknown Darwin shared backing (%u:%u)",
                    old_index, old_gen);
    int64_t fd = -1;
    int error = inst->fetch_handle(inst, found->handle_id, 0, &fd);
    if (error || fd < 0)
        return FAIL(restore, error ? error : -LINUX_EIO, "cannot fetch restored Darwin shared backing");
    const MmSpace *space = restore->memory;
    GuestMemory *memory = space->memory;
    int read_only = !!(region.permissions & GUEST_SHARED_NO_WRITE);
    MmSource source = {
        .host_file = fd,
        .writable = !read_only,
        .shared_no_write = read_only,
        .length = found->size,
        .object = {.kind = found->kind, .key = {(uint64_t)found->handle_id, found->size}},
    };
    region.offset = offset;
    if (memory->objects) error = kernel_object_get(memory->objects, &source.object, &region.object);
    if (!error)
        error = space->host->map(space, region.start.value, region.size,
                                 mm_host_access(region.permissions), MM_SHARED, &source, offset);
    host_memory_close(fd);
    if (!error)
        error = mm_record_map_object(memory, region.start.value, region.size, region.permissions,
                                     region.object, region.offset);
    if (error) {
        kernel_objects_unlisted(memory, region.object);
        return FAIL(restore, error, "cannot map Darwin shared backing at 0x%llx",
                    (unsigned long long)region.start.value);
    }
    *mapped = region;
    return 0;
}

static int restore_darwin_backings(KernelSnapshotRestore *restore, SnapshotReader *in) {
    Instance *inst = restore->process ? restore->process->instance : NULL;
    KernelSnapshotCoord *coord = inst ? inst->snapshot_coord : NULL;
    if (!inst || !inst->objects || !inst->hold_handle || !coord)
        return FAIL(restore, -LINUX_ENOTSUP, "this worker cannot restore Darwin shared backings");
    uint32_t count = snapshot_get_u32(in);
    if (in->error || count > SNAPSHOT_OBJECT_MOVES_MAX)
        return FAIL(restore, -LINUX_EINVAL, "damaged SNAPSHOT_PERSONALITY_OBJECTS section");
    coord->object_move_count = 0;
    for (uint32_t n = 0; n < count; ++n) {
        uint32_t old_index = snapshot_get_u32(in);
        uint32_t old_gen = snapshot_get_u32(in);
        uint32_t kind = snapshot_get_u32(in);
        uint64_t size = snapshot_get_u64(in);
        if (in->error || !size ||
            (kind != KERNEL_OBJECT_BACKED_MEMORY && kind != KERNEL_OBJECT_BACKED_SURFACE))
            return FAIL(restore, -LINUX_EINVAL, "damaged Darwin shared backing record");
        uint64_t alloc_size = (kind == KERNEL_OBJECT_BACKED_MEMORY)
                                  ? (size & ((UINT64_C(1) << 48) - UINT64_C(2)))
                                  : size;
        if (!alloc_size) return FAIL(restore, -LINUX_EINVAL, "damaged Darwin shared backing size");
        int64_t handle = -1;
        if (host_memory_create(alloc_size, &handle))
            return FAIL(restore, -LINUX_ENOMEM, "cannot allocate Darwin shared backing");
        unsigned char *view = host_memory_map(handle, alloc_size);
        int error = view ? host_memory_grow(handle, view, 0, alloc_size) : -LINUX_ENOMEM;
        while (!error) {
            uint64_t offset = snapshot_get_u64(in);
            uint32_t raw_len = snapshot_get_u32(in);
            if (in->error) { error = in->error; break; }
            if (!raw_len) break;
            uint32_t stored_len = snapshot_get_u32(in);
            uint8_t codec = snapshot_get_u8(in);
            if (in->error || offset > alloc_size || raw_len > alloc_size - offset || !stored_len) {
                error = -LINUX_EINVAL;
                break;
            }
            if (codec == SNAPSHOT_LAZY_CODEC_RAW) {
                if (stored_len != raw_len) { error = -LINUX_EINVAL; break; }
                // What the section holds, or nothing: a short run writes no zeros for what is not there.
                const void *raw = snapshot_get_view(in, raw_len);
                if (in->error) { error = in->error; break; }
                memcpy(view + offset, raw, raw_len);
            } else if (codec == SNAPSHOT_LAZY_CODEC_LZ4) {
                const void *comp = snapshot_get_view(in, stored_len);
                if (in->error) { error = in->error; break; }
                error = snapshot_lz4_decompress(comp, stored_len, view + offset, raw_len);
            } else if (codec == SNAPSHOT_LAZY_CODEC_ZSTD) {
                const void *comp = snapshot_get_view(in, stored_len);
                if (in->error) { error = in->error; break; }
                error = snapshot_zstd_decompress(comp, stored_len, view + offset, raw_len);
            } else {
                error = -LINUX_ENOTSUP;
            }
        }
        if (view) host_memory_unmap(view, alloc_size);
        KernelObjectKey source_obj = {0};
        KernelObjectId new_id = {0};
        if (!error) error = kernel_instance_register_backing(inst, kind, handle, size, &source_obj, &new_id);
        host_memory_close(handle);
        if (error) return FAIL(restore, error, "cannot restore Darwin shared backing (%u:%u)", old_index, old_gen);
        coord->object_moves[coord->object_move_count++] = (KernelSnapshotObjectMove){
            .old_index = old_index,
            .old_generation = old_gen,
            .kind = kind,
            .size = size,
            .handle_id = (int64_t)source_obj.key[0],
            .new_id = new_id,
        };
    }
    return 0;
}

static int darwin_loose_process(const KernelProcess *process) { return process && kernel_darwin_in_use(process); }

static int darwin_loose_instance(const KernelProcess *process) {
    if (process && kernel_darwin_in_use(process)) return 1;
    const KernelProcessTable *table = process ? kernel_process_table(process) : NULL;
    if (table && table->records && (table->records->flags & KERNEL_PID_TABLE_DARWIN_BOOT) != 0) return 1;
    const KernelChannels *ch = process && process->instance ? process->instance->channels : NULL;
    if (ch && ch->area && (ch->area->sequence || ch->area->channel_used_bitmap[0])) return 1;
    return 0;
}

static int darwin_save_process(KernelSnapshotSave *save, SnapshotWriter *out) {
    const DarwinAbiState *state = kernel_darwin_state(save->process);
    if (save->session_member != SNAPSHOT_SESSION_PEER) {
        const KernelChannels *channels = state && state->channels ? state->channels
                                       : save->process && save->process->instance ? save->process->instance->channels : NULL;
        if (channels && channels->area && (channels->area->sequence || channels->area->channel_used_bitmap[0]))
            kernel_channels_snapshot_save(out, channels);
    }
    if (!state) return 0;
    if (state->shared_cache_base || state->port_slots || state->workqueue.opened)
        kernel_darwin_snapshot_save(out, save->process);
    return 0;
}

static int darwin_restore_region(KernelSnapshotRestore *restore, SnapshotReader *in, uint8_t kind, GuestRegion *region) {
    switch (kind) {
    case REGION_RO_FILE: return restore_ro_file_region(restore, in, *region);
    case REGION_RO_FILE_REBASED: return restore_ro_file_rebased_region(restore, in, *region, 0);
    case REGION_RW_FILE_REBASED: return restore_ro_file_rebased_region(restore, in, *region, 1);
    case REGION_PERSONALITY_OBJECT: return restore_darwin_backing_region(restore, in, region);
    }
    return -LINUX_EINVAL;
}

static int darwin_restore_section(KernelSnapshotRestore *restore, uint32_t type, unsigned version, SnapshotReader *in,
                                  KernelTask *const *tasks, size_t task_count) {
    // The section table checks the upper bound of the version before dispatch.
    if (type == SNAPSHOT_PERSONALITY_PROCESS)
        return version ? kernel_darwin_snapshot_restore(in, version, restore->process, tasks, task_count) : -LINUX_ENOTSUP;
    if (type == SNAPSHOT_PERSONALITY_OBJECTS) return version == 1 ? restore_darwin_backings(restore, in) : -LINUX_ENOTSUP;
    if (type != SNAPSHOT_CHANNELS || version != 2) return -LINUX_ENOTSUP;
    if (!restore->process || !restore->process->instance) return 0;
    const DarwinAbiState *state = kernel_darwin_state(restore->process);
    KernelChannels *channels = state && state->channels ? state->channels : restore->process->instance->channels;
    return channels ? kernel_channels_snapshot_restore(in, channels) : 0;
}

const KernelSnapshotPersonality kernel_darwin_snapshot = {
    .table = &kernel_darwin_ptable_snapshot,
    .loose_process = darwin_loose_process,
    .loose_instance = darwin_loose_instance,
    .piece = darwin_piece,
    .put_piece = darwin_put_piece,
    .clean_open = darwin_clean_open,
    .clean_page = darwin_clean_page,
    .clean_close = darwin_clean_close,
    .save_objects = darwin_save_objects,
    .save_process = darwin_save_process,
    .restore_region = darwin_restore_region,
    .restore_section = darwin_restore_section,
    .restored = darwin_restored,
};
