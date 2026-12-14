// Offline and live queries use the same bounded, versioned recording. No guest RPC.
#include "trace.h"
#include "core/instance/record.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    RecordEvent e;
    uint64_t seq;
    unsigned source;
} Sample;

typedef struct {
    int waits, perfetto, json, pid, tid, chain;
    uint64_t tx;
    const char *kind, *comm, *resource;
} Query;

static const char *vma_operation(unsigned op) {
    static const char *const names[MM_METRIC_COUNT] = {
        "lookup", "access", "hint", "search", "read_lock", "write_lock", "gap_update", "region_edit",
        "file_ref", "object_ref", "object_key"
    };
    return op < MM_METRIC_COUNT ? names[op] : "unknown";
}

static const char *const kinds[REC_COUNT] = {
    "unknown", "task.start", "task.name", "task.exec", "task.exit",
    "sys.enter", "sys.return", "sys.retry", "sched.block", "sched.unblock",
    "sched.park", "sched.hold", "sched.ready", "sched.run", "sched.yield", "sched.lend", "hv.enter", "hv.exit",
    "futex.wait", "futex.wake", "fuse.request",
    "binder.open", "binder.close", "binder.queue", "binder.deliver",
    "binder.reply", "binder.free", "binder.notice", "binder.ref",
    "binder.death", "binder.wait", "binder.fail", "binder.notify",
    "binder.notice_queue", "mach.send", "mach.receive", "mach.wait", "workqueue.dispatch", "mach.route",
    "memory.psi", "memory.oom_adj", "power.acquire", "power.release", "power.stats", "resource.limit", "sched.slice", "sched.wake", "memory.map", "sched.execution", "memory.vma",
    "mach.wake", "mach.locked",
    "instance.member_start", "instance.member_exit", "instance.stop", "instance.terminate", "instance.supervisor_exit",
    "instance.worker_end", "instance.exit_detail"
};

static const char *pool_name(unsigned id) {
    static const char *const pools[] = {
        "unknown", "binder.nodes", "binder.refs", "binder.events", "binder.transactions",
        "binder.mapping", "binder.async", "binder.arena", "mount.namespaces", "power.sources",
        "binder.threads", "binder.deaths", "net.accounts"
    };
    _Static_assert(sizeof(pools) / sizeof(*pools) == POOL_COUNT, "pool names");
    return id < POOL_COUNT ? pools[id] : pools[0];
}

static const char *pool_unit(unsigned id) {
    return id == POOL_BINDER_MAP || id == POOL_BINDER_ASYNC || id == POOL_BINDER_ARENA ? "bytes" : "slots";
}

static const char *category(unsigned kind) {
    return kind < REC_COUNT && kinds[kind] ? kinds[kind] : "unknown";
}

static int compare(const void *left, const void *right) {
    const Sample *a = left, *b = right;
    if (a->e.time != b->e.time) return a->e.time < b->e.time ? -1 : 1;
    if (a->source != b->source) return a->source < b->source ? -1 : 1;
    return (a->seq > b->seq) - (a->seq < b->seq);
}

static void quote(const char *text) {
    putchar('"');
    for (; *text; ++text) {
        unsigned char c = (unsigned char)*text;
        if (c == '"' || c == '\\') printf("\\%c", c);
        else if (c >= 32 && c < 127) putchar(c);
        else printf("\\u%04x", c);
    }
    putchar('"');
}

static const char *sysname(const RecordEvent *e) {
    if (!e->call) return "-";
    if (e->abi == REC_DARWIN) {
        switch (e->number) {
        case -47: return "mach_msg2_trap";
        case -31: return "mach_msg_trap";
        case 368: return "workq_kernreturn";
        case 374: return "kevent_qos";
        case 375: return "kevent_id";
        default: return "darwin";
        }
    }
    if (e->abi != REC_LINUX_ARM && e->abi != REC_LINUX_X86) return "unknown";
    const char *s = record_syscall_name(e->abi, e->number);
    return s ? s : "unknown";
}

static const char *resource_name(const RecordEvent *e) {
    return e->kind == REC_LIMIT ? pool_name(e->code) : category(e->resource);
}

static int match(const Query *q, const RecordEvent *e) {
    if (q->tx && (e->resource < REC_BINDER_OPEN || e->resource > REC_BINDER_NOTICE_QUEUE ||
                  (e->transaction != q->tx && e->parent != q->tx))) return 0;
    return (!q->pid || q->pid == e->pid) && (!q->tid || q->tid == e->tid) &&
           (!q->kind || !strncmp(category(e->kind), q->kind, strlen(q->kind))) &&
           (!q->resource || !strcmp(resource_name(e), q->resource)) &&
           (!q->comm || !strcmp(q->comm, e->comm));
}

static const char *host_cause(const RecordEvent *event) {
    if (event->kind < REC_MEMBER_START || event->kind > REC_EXIT_DETAIL) return NULL;
    static const char *const causes[] = {
        "started", "exited", "signaled", "dumped", "wait_error", "control", "cleanup", "interrupt",
        "error", "boot_end", "kill_group", "supervisor_lost", "lifetime_error", "guest_end", "guest_signal",
        "unspecified", "memory", "code_signature", "decrypt"
    };
    return event->code < sizeof(causes) / sizeof(*causes) ? causes[event->code] : "unknown";
}

static const char *reason(unsigned value) {
    switch (value) {
    case REC_WORD: return "word";
    case REC_TIMER: return "timer";
    case REC_SIGNAL: return "signal";
    case REC_STOP: return "exit";
    case REC_IO: return "blocker";
    default: return "unknown";
    }
}

// A file may still be written. Accept only slots equal across two complete,
// ordered reads, committed at both ends and belonging to this reservation.
static int stable(const RecordSlot *a, const RecordSlot *b) {
    // a and b are byte copies of one slot of the file, padding included: the bytes are what must agree.
    return a->version && !(a->version & 1) && !memcmp(a, b, sizeof(*a)) && // NOLINT(bugprone-suspicious-memory-comparison)
           a->event.identity && a->event.kind && a->event.kind < REC_COUNT;
}

// Only infer a receiver from a matching transaction delivery. A one-way
// transaction, a retained buffer or a notification does not imply a wait.
static const char *dependency(RecordEvent *e, const Sample *history, size_t count,
                              const KernelRecording *a, const KernelRecording *b, uint64_t *receiver) {
    if (e->kind == REC_READY || e->kind == REC_YIELD) return "runnable";
    if (e->kind == REC_ENTER || e->kind == REC_RETRY) return "in-syscall";
    if (e->resource == REC_FUTEX_WAIT) return "futex";
    if (e->resource == REC_FUSE) return "fuse";
    if (e->resource == REC_MACH_WAIT) return "port";
    if (e->resource != REC_BINDER_WAIT && e->resource != REC_BINDER_QUEUE) {
        const char *name = sysname(e);
        if (!strncmp(name, "epoll_", 6) || !strcmp(name, "poll") || !strcmp(name, "ppoll")) return "io-ready";
        if (!strcmp(name, "clock_nanosleep") || !strcmp(name, "nanosleep")) return "timer";
        return "unknown";
    }
    if (!e->transaction) return "binder-read";
    for (unsigned i = 0; i < RECORD_DELIVERIES; ++i) {
        const RecordSlot *slot = &a->deliveries[i];
        if (slot->owner != e->transaction || slot->event.transaction != e->transaction ||
            !stable(slot, &b->deliveries[i])) continue;
        *receiver = slot->event.identity;
        e->peer_tid = slot->event.tid;
        e->peer_pid = slot->event.pid;
        return "binder-thread";
    }
    // Historical evidence can identify a last receiver, but cannot prove
    // it still owns the request. Never follow that edge to a reused TID.
    for (size_t i = count; i; --i) {
        const RecordEvent *peer = &history[i - 1].e;
        if (peer->kind == REC_BINDER_REPLY && peer->parent == e->transaction) {
            e->peer_tid = 0;
            return "reply-queued";
        }
        if (peer->kind == REC_BINDER_DELIVER && peer->transaction == e->transaction) {
            e->peer_tid = peer->tid;
            e->peer_pid = peer->pid;
            break;
        }
    }
    return e->peer_tid ? "binder-last-receiver" : "binder-target";
}

static int waiting(const RecordEvent *e) {
    switch (e->kind) {
    case REC_BLOCK: case REC_PARK: case REC_HOLD: case REC_READY: case REC_YIELD:
    case REC_LEND: case REC_ENTER: case REC_RETRY: case REC_MACH_WAIT:
    case REC_BINDER_WAIT: case REC_FUSE: case REC_FUTEX_WAIT:
        return 1;
    default: return 0;
    }
}

static void render(const Query *q, const Sample *s, const char *edge, uint64_t now) {
    const RecordEvent *e = &s->e;
    uint64_t start = e->since ? e->since : e->entered ? e->entered : e->time;
    uint64_t duration = 0;
    if (q->waits && now >= start) duration = now - start;
    else if (e->kind == REC_RETURN && e->entered && e->time >= e->entered) duration = e->time - e->entered;
    else if ((e->kind == REC_READY || e->kind == REC_RUN || e->kind == REC_SLICE ||
              e->kind == REC_WAKE_SOURCE) && e->since && e->time >= e->since)
        duration = e->time - e->since;
    static const char *const outcomes[] = {"yield", "park", "hold", "quantum", "kick", "service"};
    const char *outcome = e->code < sizeof(outcomes) / sizeof(*outcomes) ? outcomes[e->code] : "unknown";
    uint64_t off_cpu = duration > e->slice.cpu_ns ? duration - e->slice.cpu_ns : 0;
    const char *cause = host_cause(e);
    if (!q->json && !q->perfetto) {
        if (cause) {
            printf("%" PRIu64 " %u/%" PRIu64 " %s observer=%d supervisor=%d member=%d cause=%s signal=%d sender=%d result=%" PRId64 "\n",
                   e->time, s->source, s->seq, category(e->kind), e->host.observer,
                   e->host.supervisor, e->host.member, cause,
                   e->host.signal, e->host.sender, e->result);
            return;
        }
        printf("%" PRIu64 " %u/%" PRIu64 " %d:%d@%" PRIu64 " ", e->time, s->source, s->seq,
               e->pid, e->tid, e->identity);
        quote(e->comm);
        printf(" %s %s(%d) call=%" PRIu64 " wait=%" PRIu64 " worker=%d",
               category(e->kind), sysname(e), e->number, e->call, e->wait, e->worker);
        if (edge) printf(" waiting=%s", edge);
        if (duration) printf(" duration_ns=%" PRIu64, duration);
        if (e->kind == REC_SLICE) {
            printf(" cpu_ns=%" PRIu64 " off_cpu_ns=%" PRIu64 " queue_ns=%" PRIu64
                   " sync_ns=%" PRIu64 " runnable=%u outcome=%s syscalls=%" PRId64 " pc=%#" PRIx64 "\n", e->slice.cpu_ns,
                   off_cpu, e->slice.queue_ns, e->slice.sync_ns, e->flags, outcome, e->result, e->pc);
            return;
        }
        if (e->kind == REC_VMA) {
            printf(" op=%s calls=%" PRIu64, vma_operation(e->code), e->vma.calls);
            if (e->code == MM_READ_LOCK || e->code == MM_WRITE_LOCK)
                printf(" acquire_ns=%" PRIu64 "\n", e->vma.probes);
            else if (e->code == MM_OBJECT_KEY)
                printf(" probes=%" PRIu64 " conflicts=%" PRIu64 " peak_slots=%u\n",
                       e->vma.probes, e->vma.collisions, e->flags);
            else if (e->code == MM_REGION_EDIT)
                printf(" region_bytes=%" PRIu64 " index_bytes=%" PRIu64 " peak_regions=%u\n",
                       e->vma.probes, e->vma.collisions, e->flags);
            else if (e->code == MM_GAP_UPDATE)
                printf(" recomputed=%" PRIu64 " rebuilds=%" PRIu64 " peak_regions=%u\n",
                       e->vma.probes, e->vma.collisions, e->flags);
            else printf(" probes=%" PRIu64 " conflicts=%" PRIu64 " peak_regions=%u\n",
                        e->vma.probes, e->vma.collisions, e->flags);
            return;
        }
        if (e->kind == REC_MAPPING) {
            printf(" calls=%" PRIu64 " bytes=%" PRIu64 " map_ns=%" PRIu64 " batches=%u failures=%u\n",
                   e->mapping.calls, e->mapping.bytes, e->mapping.elapsed_ns, e->code, e->flags);
            return;
        }
        if (e->kind == REC_EXECUTION) {
            printf(" entries=%u engine_wall_ns=%" PRIu64 " engine_cpu_ns=%" PRIu64
                   " total_cpu_ns=%" PRIu64 " valid=%d\n", e->code, e->execution.wall_ns,
                   e->execution.cpu_ns, e->execution.total_cpu_ns, !e->flags);
            return;
        }
        if (e->kind == REC_WAKE_SOURCE) printf(" waker_identity=%" PRIu64, e->object);
        if (e->kind == REC_LIMIT) {
            printf(" resource=%s used=%" PRIu64 " capacity=%" PRIu64 " requested=%" PRIu64
                   " unit=%s result=%" PRId64 "\n", pool_name(e->code), e->limit.used,
                   e->limit.capacity, e->limit.requested, pool_unit(e->code), e->result);
            return;
        }
        if (e->resource) printf(" resource=%s object=%" PRIu64, category(e->resource), e->object);
        if (e->peer_pid || e->peer_tid) printf(" peer=%d:%d", e->peer_pid, e->peer_tid);
        if (e->transaction) printf(" tx=%" PRIu64, e->transaction);
        if (e->parent) printf(" parent=%" PRIu64, e->parent);
        if (e->kind == REC_READY) printf(" reason=%s", reason(e->reason));
        printf(" code=%u result=%" PRId64 " flags=%u\n", e->code, e->result, e->flags);
        return;
    }
    if (q->perfetto) {
        const char *name = category(e->kind);
        if (duration) name = e->kind == REC_RUN ? "sched.runnable" :
                             e->kind == REC_READY ? "sched.blocked" : e->kind == REC_SLICE ? "sched.slice" :
                             e->kind == REC_WAKE_SOURCE ? "sched.wake" : sysname(e);
        printf("{\"name\":\"%s\",\"cat\":\"vmia\",\"pid\":%d,\"tid\":%d,\"ts\":%" PRIu64 ".%03u,",
               name, e->pid, e->tid, (e->time - duration) / 1000, (unsigned)((e->time - duration) % 1000));
        if (duration) printf("\"ph\":\"X\",\"dur\":%" PRIu64 ".%03u,", duration / 1000, (unsigned)(duration % 1000));
        else printf("\"ph\":\"i\",\"s\":\"t\",");
        printf("\"args\":");
    }
    printf("{\"time_ns\":%" PRIu64 ",\"source\":%u,\"seq\":%" PRIu64 ",\"event\":\"%s\",\"comm\":",
           e->time, s->source, s->seq, category(e->kind));
    quote(e->comm);
    const char *resource = resource_name(e);
    RecordEvent plain;
    if (cause) {
        printf(",\"supervisor_pid\":%d,\"member_pid\":%d,\"cause\":\"%s\",\"host_signal\":%d,\"sender_pid\":%d",
               e->host.supervisor, e->host.member, cause, e->host.signal, e->host.sender);
        if (e->host.observer) printf(",\"observer_pid\":%d", e->host.observer);
        plain = *e;
        plain.object = plain.transaction = plain.parent = 0;
        e = &plain;
    }
    if (e->kind == REC_WAKE_SOURCE) printf(",\"waker_identity\":%" PRIu64, e->object);
    if (e->kind == REC_MAPPING)
        printf(",\"map_calls\":%" PRIu64 ",\"map_bytes\":%" PRIu64 ",\"map_ns\":%" PRIu64
               ",\"batches\":%u,\"failures\":%u", e->mapping.calls, e->mapping.bytes,
               e->mapping.elapsed_ns, e->code, e->flags);
    if (e->kind == REC_EXECUTION) {
        printf(",\"entries\":%u,\"engine_wall_ns\":%" PRIu64 ",\"engine_cpu_ns\":",
               e->code, e->execution.wall_ns);
        if (e->flags) printf("null,\"runtime_cpu_ns\":null");
        else printf("%" PRIu64 ",\"runtime_cpu_ns\":%" PRIu64, e->execution.cpu_ns,
                    e->execution.total_cpu_ns - e->execution.cpu_ns);
    }
    if (e->kind == REC_VMA) {
        printf(",\"op\":\"%s\",\"calls\":%" PRIu64, vma_operation(e->code), e->vma.calls);
        if (e->code == MM_READ_LOCK || e->code == MM_WRITE_LOCK)
            printf(",\"acquire_ns\":%" PRIu64, e->vma.probes);
        else if (e->code == MM_OBJECT_KEY)
            printf(",\"probes\":%" PRIu64 ",\"conflicts\":%" PRIu64 ",\"peak_slots\":%u",
                   e->vma.probes, e->vma.collisions, e->flags);
        else if (e->code == MM_REGION_EDIT)
            printf(",\"region_bytes\":%" PRIu64 ",\"index_bytes\":%" PRIu64 ",\"peak_regions\":%u",
                   e->vma.probes, e->vma.collisions, e->flags);
        else if (e->code == MM_GAP_UPDATE)
            printf(",\"recomputed\":%" PRIu64 ",\"rebuilds\":%" PRIu64 ",\"peak_regions\":%u",
                   e->vma.probes, e->vma.collisions, e->flags);
        else printf(",\"probes\":%" PRIu64 ",\"conflicts\":%" PRIu64 ",\"peak_regions\":%u",
                    e->vma.probes, e->vma.collisions, e->flags);
    }
    if (e->kind == REC_MAPPING || e->kind == REC_EXECUTION || e->kind == REC_WAKE_SOURCE || e->kind == REC_VMA) {
        plain = *e;
        plain.object = plain.transaction = plain.parent = 0;
        e = &plain;
    }
    if (e->kind == REC_SLICE) {
        printf(",\"syscalls\":%" PRId64, e->result);
        printf(",\"cpu_ns\":%" PRIu64 ",\"off_cpu_ns\":%" PRIu64 ",\"queue_ns\":%" PRIu64
               ",\"sync_ns\":%" PRIu64 ",\"runnable\":%u,\"outcome\":\"%s\"",
               e->slice.cpu_ns, off_cpu, e->slice.queue_ns, e->slice.sync_ns, e->flags, outcome);
        plain = *e;
        plain.object = plain.transaction = plain.parent = 0;
        e = &plain;
    }
    if (e->kind == REC_LIMIT) {
        printf(",\"used\":%" PRIu64 ",\"capacity\":%" PRIu64 ",\"requested\":%" PRIu64
               ",\"unit\":\"%s\"", e->limit.used, e->limit.capacity, e->limit.requested, pool_unit(e->code));
        plain = *e;
        plain.object = plain.transaction = plain.parent = 0;
        e = &plain;
    }
    printf(",\"pid\":%d,\"tid\":%d,\"identity\":%" PRIu64 ",\"process\":%" PRIu64
           ",\"abi\":%u,\"worker\":%d,\"call\":%" PRIu64 ",\"syscall\":\"%s\",\"nr\":%d,\"pc\":%" PRIu64
           ",\"wait\":%" PRIu64 ",\"duration_ns\":%" PRIu64 ",\"deadline_ns\":%" PRIu64
           ",\"resource\":\"%s\",\"object\":%" PRIu64 ",\"tx\":%" PRIu64 ",\"parent\":%" PRIu64
           ",\"peer_pid\":%d,\"peer_tid\":%d,\"code\":%u,\"result\":%" PRId64
           ",\"flags\":%u,\"reason\":\"%s\",\"dependency\":\"%s\"}",
           e->pid, e->tid, e->identity, e->process, e->abi, e->worker, e->call, sysname(e), e->number, e->pc,
           e->wait, duration, e->deadline, resource, e->object, e->transaction, e->parent,
           e->peer_pid, e->peer_tid, e->code, e->result, e->flags, reason(e->reason), edge ? edge : "");
    if (q->perfetto) {
        putchar('}');
        // Chrome trace flow IDs join queue and delivery on the receiving track.
        // Keep Mach and Binder sequence spaces separate.
        int binder = e->kind == REC_BINDER_QUEUE || e->kind == REC_BINDER_REPLY || e->kind == REC_BINDER_DELIVER;
        int mach = e->kind == REC_MACH_SEND || e->kind == REC_MACH_RECEIVE;
        if (e->transaction && (binder || mach)) {
            int receive = e->kind == REC_BINDER_DELIVER || e->kind == REC_MACH_RECEIVE;
            printf(",{\"ph\":\"%s\",\"name\":\"%s\",\"cat\":\"vmia.ipc\",\"id\":\"0x%016" PRIx64
                   "\",\"ts\":%" PRIu64 ".%03u,\"pid\":%d,\"tid\":%d%s}",
                   receive ? "f" : "s", mach ? "mach" : "binder", e->transaction,
                   e->time / 1000, (unsigned)(e->time % 1000), e->pid, e->tid, receive ? ",\"bp\":\"e\"" : "");
        }
    }
}

static int read_log(FILE *file, KernelRecording *r) {
    if (fseek(file, 0, SEEK_SET) || fread(r, 1, sizeof(*r), file) != sizeof(*r) || fgetc(file) != EOF)
        return -1;
    return r->magic == RECORD_MAGIC && r->version == RECORD_VERSION && r->size == sizeof(*r) ? 0 : -1;
}

static int query(FILE *file, const Query *q, KernelRecording *a, KernelRecording *b, Sample *rows) {
    if (read_log(file, a) || read_log(file, b) || a->session != b->session) {
        fputs("vmia trace: incomplete, changed or unsupported recording\n", stderr);
        return 1;
    }
    uint64_t now = a->origin, overwritten = 0, lost = 0, gaps = 0, missing = a->dropped_states;
    size_t count = 0;
    for (unsigned i = 0; i < RECORD_SHARDS; ++i) {
        const RecordShard *shard = &a->shards[i];
        uint64_t n = shard->next;
        lost += shard->lost;
        if (n > RECORD_CAPACITY) overwritten += n - RECORD_CAPACITY;
        for (unsigned j = 0; j < RECORD_CAPACITY && j < n; ++j) {
            uint64_t seq = n - j;
            unsigned slot = (unsigned)((seq - 1) % RECORD_CAPACITY);
            const RecordSlot *s = &shard->slots[slot];
            if (!stable(s, &b->shards[i].slots[slot]) || s->version / 2 != seq) {
                ++gaps;
                continue;
            }
            rows[count] = (Sample){s->event, seq, i};
            rows[count++].e.comm[15] = 0;
            if (s->event.time > now) now = s->event.time;
        }
    }
    qsort(rows, count, sizeof(*rows), compare);
    size_t first = 0, end = count;
    if (q->waits) {
        first = count;
        for (unsigned i = 0; i < RECORD_TASKS; ++i) {
            const RecordSlot *s = &a->states[i];
            if (!s->owner) continue;
            if (!stable(s, &b->states[i]) || s->owner != s->event.identity) {
                ++missing;
                continue;
            }
            if (s->event.time > now) now = s->event.time;
            if (!waiting(&s->event)) continue;
            rows[end] = (Sample){s->event, s->version / 2, RECORD_SHARDS + i};
            rows[end++].e.comm[15] = 0;
        }
        qsort(rows + first, end - first, sizeof(*rows), compare);
    }
    if (q->json || q->perfetto) {
        printf("{\"metadata\":{\"version\":%u,\"session\":\"%016" PRIx64 "\",\"origin_ns\":%" PRIu64
               ",\"wall_ns\":%" PRIu64 ",\"observed_ns\":%" PRIu64 ",\"full\":%u,\"filter_tid\":%u,"
               "\"overwritten\":%" PRIu64 ",\"lost\":%" PRIu64 ",\"gaps\":%" PRIu64
               ",\"missing_states\":%" PRIu64 "},\"%s\":[", RECORD_VERSION, a->session, a->origin, a->wall,
               now, a->full, a->filter_tid, overwritten, lost, gaps, missing, q->perfetto ? "traceEvents" : "events");
    } else {
        printf("session=%016" PRIx64 " observed_ns=%" PRIu64 " overwritten=%" PRIu64
               " lost=%" PRIu64 " gaps=%" PRIu64 " missing_states=%" PRIu64 "\n",
               a->session, now, overwritten, lost, gaps, missing);
    }
    int printed = 0;
    uint64_t next = 0;
    for (size_t i = first; i < end; ++i) {
        Sample *s = &rows[i];
        if (next ? s->e.identity != next : !match(q, &s->e)) continue;
        if (q->chain) {
            // Remove each visited snapshot from consideration, including on a cycle.
            Sample found = *s;
            *s = rows[first];
            rows[first] = found;
            s = &rows[first++];
        }
        if ((q->perfetto || q->json) && printed) putchar(',');
        uint64_t receiver = 0;
        const char *edge = q->waits ? dependency(&s->e, rows, count, a, b, &receiver) : NULL;
        render(q, s, edge, now);
        printed = 1;
        if (q->chain) {
            if (!receiver) break;
            next = receiver;
            i = first - 1;
        }
    }
    if (q->json || q->perfetto) puts("]}");
    return fflush(stdout) || ferror(stdout) ? 1 : 0;
}

int vmia_trace(int argc, char **argv) {
    if (argc < 4) goto usage;
    Query q = {.perfetto = !strcmp(argv[2], "export"), .waits = !strcmp(argv[2], "waits")};
    if (!q.perfetto && !q.waits && strcmp(argv[2], "timeline")) goto usage;
    for (int i = 4; i < argc; ++i) {
        const char *option = argv[i];
        if (!strcmp(option, "--json")) q.json = 1;
        else if (++i >= argc) goto usage;
        else if (!strcmp(option, "--tx")) {
            char *end;
            q.tx = strtoull(argv[i], &end, 10);
            if (*end || !q.tx || argv[i][0] == '-') goto usage;
        }
        else if (!strcmp(option, "--resource")) q.resource = argv[i];
        else if (!strcmp(option, "--kind")) q.kind = argv[i];
        else if (!strcmp(option, "--comm")) q.comm = argv[i];
        else {
            char *end;
            long id = strtol(argv[i], &end, 10);
            if (*end || id < 1 || id > 2147483647) goto usage;
            if (!strcmp(option, "--chain") && q.waits) q.chain = q.tid = (int)id;
            else if (!strcmp(option, "--pid")) q.pid = (int)id;
            else if (!strcmp(option, "--tid")) q.tid = (int)id;
            else goto usage;
        }
    }
    if (q.chain && (q.pid || q.tid != q.chain || q.kind || q.comm || q.resource || q.tx)) goto usage;
    FILE *file = fopen(argv[3], "rb");
    if (!file) {
        perror("vmia trace");
        return 1;
    }
    KernelRecording *a = malloc(sizeof(*a)), *b = malloc(sizeof(*b));
    Sample *rows = malloc((RECORD_SHARDS * RECORD_CAPACITY + RECORD_TASKS) * sizeof(*rows));
    int result = 1;
    if (a && b && rows) result = query(file, &q, a, b, rows);
    else fputs("vmia trace: out of memory\n", stderr);
    free(a);
    free(b);
    free(rows);
    (void)fclose(file);
    return result;

usage:
    fputs("usage: vmia trace waits|timeline|export FILE [--pid N] [--tid N] [--comm NAME] [--kind PREFIX] [--resource NAME] [--tx N] [--chain TID] [--json]\n", stderr);
    return 2;
}
