// The Mach message trap (mach_msg): it sends to and receives from ports, and passes a request on a port
// the kernel itself answers to the file that has the port's subject (mach_right.c, mach_host.c,
// mach_task.c, mach_vm.c, ...). What --debug syscall-stats says of these calls is counted here too.

#include "personality/darwin/mach.h"
#include "abi/darwin/bootstrap.h"
#include "abi/darwin/iokit.h"
#include "abi/darwin/signal.h"
#include "personality/darwin/windowserver.h"
#include "personality/darwin/xpc.h"
#include "core/linux_errno.h"
#include "core/event/kernel_lock.h"
#include "core/event/waiter.h"
#include "core/task/clock.h"
#include "core/task/sys_process.h"
#include "core/task/task.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void darwin_mach_stats_note(KernelTask *task, const uint64_t args[8], int ret, int known_kind) {
    int64_t period = linux_syscall_stats_period();
    if (!period) return;
    enum { MSTATS_SLOTS = 24 };
    typedef struct {
        uint32_t id, dest, ch;
        uint8_t opt, kind;
        int16_t ret;
        uint32_t count;
    } MachStatEntry;
    typedef struct {
        int32_t pid, tid;
        int64_t since;
        uint64_t total;
        MachStatEntry e[MSTATS_SLOTS];
        unsigned used;
    } MachStats;
    static _Thread_local MachStats s;
    int32_t pid = task && task->process ? task->process->pid : 0;
    int32_t tid = task ? task->tid : 0;
    int64_t now = kernel_clock_monotonic_ns();
    if (s.pid != pid || s.tid != tid || !s.since) {
        memset(&s, 0, sizeof(s));
        s.pid = pid;
        s.tid = tid;
        s.since = now;
    }
    uint32_t options = (uint32_t)args[1];
    uint32_t dest = (options & MACH_SEND) ? (uint32_t)args[3] : (uint32_t)(args[5] >> 32);
    uint32_t id = (uint32_t)(args[4] >> 32);
    uint8_t opt = (uint8_t)(options & 3u);
    uint8_t kind = 0xffu;
    uint32_t ch = 0u;
    if (known_kind >= 0) {
        kind = (uint8_t)known_kind;
    } else {
        DarwinAbiState *st = task && task->process ? kernel_darwin_state(task->process) : NULL;
        const DarwinPort *p = st ? darwin_port(st, dest) : NULL;
        if (p) { kind = (uint8_t)p->kind; ch = p->channel; }
    }
    int16_t r16 = (ret > 32767) ? 32767 : (ret < -32768 ? -32768 : (int16_t)ret);
    unsigned slot = s.used;
    for (unsigned i = 0; i < s.used; ++i) {
        if (s.e[i].id == id && s.e[i].opt == opt && s.e[i].kind == kind &&
            s.e[i].ch == ch && s.e[i].dest == dest && s.e[i].ret == r16) {
            slot = i;
            break;
        }
    }
    if (slot == s.used) {
        if (s.used < MSTATS_SLOTS) {
            s.e[slot] = (MachStatEntry){.id = id, .dest = dest, .ch = ch, .opt = opt, .kind = kind, .ret = r16, .count = 0};
            ++s.used;
        } else {
            slot = MSTATS_SLOTS - 1;
        }
    }
    ++s.e[slot].count;
    ++s.total;
    if (now - s.since < period) return;
    char line[1024];
    int n = snprintf(line, sizeof(line), "darwin-mach: pid %d tid %d in %.2fs (%llu calls):",
                     pid, tid, (double)(now - s.since) / 1e9, (unsigned long long)s.total);
    unsigned shown[6];
    for (unsigned k = 0; k < 6 && k < s.used; ++k) {
        unsigned best = s.used;
        for (unsigned i = 0; i < s.used; ++i) {
            int taken = 0;
            for (unsigned j = 0; j < k; ++j) taken |= shown[j] == i;
            if (!taken && (best == s.used || s.e[i].count > s.e[best].count)) best = i;
        }
        if (best == s.used) break;
        shown[k] = best;
        if (n > 0 && (size_t)n < sizeof(line))
            n += snprintf(line + n, sizeof(line) - (size_t)n, " id=0x%x/o=%u/d=0x%x/k=%u/ch=%u/r=%d(%u)",
                          s.e[best].id, s.e[best].opt, s.e[best].dest, s.e[best].kind,
                          s.e[best].ch, (int)s.e[best].ret, s.e[best].count);
    }
    if (n > 0) {
        if ((size_t)n >= sizeof(line) - 1) n = (int)sizeof(line) - 2;
        line[n] = '\n';
        line[n + 1] = 0;
        fputs(line, stderr);
    }
    memset(&s, 0, sizeof(s));
    s.pid = pid;
    s.tid = tid;
    s.since = now;
}

static int darwin_mach_rpc_impl(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8]);

static int darwin_is_mach_vm_rpc_id(uint32_t id) {
    switch (id) {
    case 4801: case 4802: case 4803: case 4807: case 4808: case 4809: case 4810: case 4812:
    case 4815: case 4816: case 4818: case 4820: case 4822: case 4823: case 4826: case 4828:
        return 1;
    default:
        return 0;
    }
}

int darwin_mach_rpc_try_fast(KernelTask *task, const uint64_t args[8], int *out_ret) {
    if (args[1] & UINT64_C(0x100000000)) return 0; // vector mach_msg2
    const uint32_t options = (uint32_t)args[1];
    const uint32_t destination = (uint32_t)args[3];
    DarwinAbiState *state = kernel_darwin_state(task->process);
    if (!state) return 0;
    const DarwinAbiThread *dthread = kernel_darwin_thread(task);
    if (dthread && dthread->mach_send_done) return 0;
    // Fast path 1: simple one-way non-complex COPY_SEND to a cached DARWIN_SERVICE_FLAG_SINK port.
    if ((options & 3u) == MACH_SEND) {
        const uint32_t bits = (uint32_t)args[2] | ((uint32_t)args[5] ? 0x80000000u : 0u);
        if (!(bits & 0x80000000u) && (bits & 255u) == MACH_COPY_SEND &&
            __atomic_load_n(&state->sink_port_cache[(destination >> 2) & 31u], __ATOMIC_ACQUIRE) == destination) {
            *out_ret = DARWIN_KERN_SUCCESS;
            if (linux_syscall_stats_period()) darwin_mach_stats_note(task, args, *out_ret, DARWIN_PORT_SERVICE);
            return 1;
        }
        return 0;
    }
    // Fast path 2: synchronous task_info(DARWIN_TASK_SELF, TASK_AUDIT_TOKEN / TASK_DYLD_INFO).
    if ((options & 3u) == (MACH_SEND | MACH_RECEIVE) && destination == DARWIN_TASK_SELF) {
        const uint32_t id = (uint32_t)(args[4] >> 32);
        const uint32_t local = (uint32_t)(args[3] >> 32), receive = (uint32_t)(args[5] >> 32);
        const uint32_t sent = (uint32_t)(args[2] >> 32), capacity = (uint32_t)args[6];
        if (id == 3405 && local && local == receive && sent == sizeof(DarwinHostInfoRequest) &&
            __atomic_load_n(&state->receive_port_cache[(local >> 2) & 31u], __ATOMIC_ACQUIRE) == local) {
            unsigned held = task->locks_held;
            kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
            int ret = darwin_task_info(task, NULL, args[0], local, sent, capacity);
            kernel_lock_narrow(task, held);
            if (ret == DARWIN_KERN_SUCCESS) {
                *out_ret = ret;
                if (linux_syscall_stats_period()) darwin_mach_stats_note(task, args, ret, 0xff);
                return 1;
            }
        }
        // Fast path 3: synchronous mach_vm_* MIG RPCs to DARWIN_TASK_SELF (never touch abi_lock state).
        const uint32_t bits = (uint32_t)args[2] | ((uint32_t)args[5] ? 0x80000000u : 0u);
        if (darwin_is_mach_vm_rpc_id(id) && local && local == receive &&
            !(bits & 0x80000000u) && (bits & 255u) == MACH_COPY_SEND &&
            __atomic_load_n(&state->receive_port_cache[(local >> 2) & 31u], __ATOMIC_ACQUIRE) == local) {
            int ret = darwin_mach_vm_rpc(task, args[0], args[0], local, id, sent, capacity);
            *out_ret = ret;
            if (linux_syscall_stats_period()) darwin_mach_stats_note(task, args, ret, 0xff);
            return 1;
        }
    }
    return 0;
}

int darwin_mach_rpc(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8]) {
    int ret = darwin_mach_rpc_impl(task, darwin, args);
    if (linux_syscall_stats_period()) darwin_mach_stats_note(task, args, ret, -1);
    return ret;
}

static int darwin_mach_rpc_impl(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8]) {
    const GuestMemory *memory = task->process->memory;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    assert(state); // only a Darwin process's calls come here
    const uint32_t local = (uint32_t)(args[3] >> 32), receive = (uint32_t)(args[5] >> 32);
    const uint32_t destination = (uint32_t)args[3], id = (uint32_t)(args[4] >> 32);
    uint32_t sent = (uint32_t)(args[2] >> 32), capacity = (uint32_t)args[6];
    const uint32_t options = (uint32_t)args[1];
    uint64_t send_address = args[0], receive_address = args[0];
    int vector = (args[1] & UINT64_C(0x100000000)) != 0;
    if (vector) {
        struct { uint64_t data, receive; uint32_t sent, capacity; } message;
        if (((options & MACH_SEND) && (sent == 0 || sent > 2)) ||
            ((options & MACH_RECEIVE) && (capacity == 0 || capacity > 2)) ||
            guest_copy_in(memory, args[0], &message, sizeof(message))) return MACH_SEND_INVALID_DATA;
        send_address = message.data;
        receive_address = message.receive ? message.receive : message.data;
        sent = message.sent;
        capacity = message.capacity;
    }
    DarwinAbiThread *dthread = kernel_darwin_thread(task);
    int skip_send = 0;
    if (dthread && dthread->mach_send_done) {
        dthread->mach_send_done = 0;
        skip_send = 1;
    }
    if ((options & 3) == MACH_RECEIVE || (skip_send && (options & MACH_RECEIVE))) {
        int rret = darwin_mach_receive_wait(task, darwin, receive, receive_address, capacity, options, (uint32_t)args[7]);
        if (skip_send && rret == -LINUX_ERESTARTNOINTR && dthread) dthread->mach_send_done = 1;
        return rret;
    }
    const uint32_t bits = (uint32_t)args[2] | ((uint32_t)args[5] ? 0x80000000u : 0u);
    DarwinPort *target = kernel_darwin_receive_port(state, destination);
    if ((options & MACH_SEND) && target) {
        DarwinMachHeader header = {.bits = bits, .size = sent, .remote_port = destination,
                                    .local_port = local, .voucher = (uint32_t)args[4], .id = (int32_t)id};
        int result = header.bits & 0x80000000u ? darwin_mach_send_wait(task, darwin, target, send_address, header,
                                                                      options, (uint32_t)args[7]) :
                                                  darwin_mach_send_local(task, darwin, target, send_address, header,
                                                                         options, (uint32_t)args[7]);
        if (result || !(options & MACH_RECEIVE)) return result;
        int rret = darwin_mach_receive_wait(task, darwin, receive, receive_address, capacity, options, (uint32_t)args[7]);
        if (rret == -LINUX_ERESTARTNOINTR && dthread) dthread->mach_send_done = 1;
        return rret;
    }
    DarwinPort *server = darwin_port(state, destination);
    // Resolve the destination before validating the synchronous RPC shape.
    // A destroyed name may already have lost its last dead-name reference.
    // Fixed kernel ports do not occupy a slot in the dynamic name table.
    if ((options & MACH_SEND) && !server && destination != DARWIN_TASK_SELF && destination != DARWIN_THREAD_SELF) {
        const uint32_t *refs = darwin_system_send_refs(state, destination);
        if (!refs || !*refs) {
            state->missing_destination = (DarwinSendFailure){
                args[1], state->missing_destination.count + 1, destination, id, -1,
            };
            return DARWIN_MACH_SEND_INVALID_DEST;
        }
    }
    if ((options & MACH_SEND) && server && server->kind == DARWIN_PORT_DEAD) {
        if (server->dead_name_notify || server->send_possible_notify)
            darwin_deliver_dead_name(task, darwin, server);
        return DARWIN_MACH_SEND_INVALID_DEST;
    }
    if ((options & MACH_SEND) && server && server->kind == DARWIN_PORT_REMOTE) {
        if (darwin && darwin->trace_stderr && darwin->service_trace_enabled &&
            darwin->service_trace_enabled()) {
            unsigned char rmsg[256];
            size_t rcopy = sent < sizeof(rmsg) ? sent : sizeof(rmsg);
            char rtr[360];
            int rtn = snprintf(rtr, sizeof(rtr), "vmia darwin-remote-send pid=%d ch=%u id=0x%x sent=%u opt=0x%x ",
                               task && task->process ? task->process->pid : 0, server->channel, id, sent, options);
            if (!guest_copy_in(memory, send_address, rmsg, rcopy)) {
                for (size_t ri = sizeof(DarwinMachHeader); ri < rcopy && rtn > 0 && (size_t)rtn + 4 < sizeof(rtr); ++ri) {
                    unsigned char ch = rmsg[ri];
                    if (ch >= 0x20 && ch < 0x7f) rtr[rtn++] = (char)ch;
                    else if (ch == 0 && rtn > 0 && rtr[rtn - 1] != ' ') rtr[rtn++] = ' ';
                }
            }
            if (rtn > 0 && (size_t)rtn + 2 < sizeof(rtr)) {
                rtr[rtn++] = '\n';
                darwin->trace_stderr(rtr, (size_t)rtn);
            }
        }
        // Self-learning negative cache for repeated launchd_sim bootstrap_look_up misses
        // (e.g. com.apple.diagnosticd / com.apple.sleepd.sleepserver returning XPC error=3 ESRCH).
        char neg_svc[64] = {0};
        if ((options & 3u) == (MACH_SEND | MACH_RECEIVE) && local && local == receive &&
            (id == DARWIN_BOOTSTRAP_LOOKUP || id == DARWIN_BOOTSTRAP_XPC_LOOKUP) &&
            sent >= sizeof(DarwinMachHeader) + 20 && sent <= DARWIN_BOOTSTRAP_MESSAGE_MAX) {
            unsigned char req_buf[DARWIN_BOOTSTRAP_MESSAGE_MAX];
            if (!guest_copy_in(memory, send_address, req_buf, sent)) {
                DarwinMachHeader req_hdr = {.bits = bits, .size = sent, .remote_port = destination,
                                            .local_port = local, .voucher = (uint32_t)args[4], .id = (int32_t)id};
                memcpy(req_buf, &req_hdr, sizeof(req_hdr));
                const char *svc_name = NULL;
                uint32_t svc_user = 0;
                if (darwin_bootstrap_request(req_buf, sent, destination, &svc_name, &svc_user) &&
                    svc_name && svc_name[0] && strlen(svc_name) < sizeof(neg_svc)) {
                    memcpy(neg_svc, svc_name, strlen(svc_name) + 1);
                    // Route built-in network configuration & DNS-SD services in-kernel when no
                    // guest daemon is registered (e.g. iOS Simulator on Linux/Android where
                    // Apple's configd_sim requires a macOS host bridge).
                    if ((!strcmp(neg_svc, "com.apple.SystemConfiguration.configd") ||
                         !strcmp(neg_svc, "com.apple.SystemConfiguration.configd_sim") ||
                         !strcmp(neg_svc, "com.apple.SystemConfiguration.NetworkInformation") ||
                         !strcmp(neg_svc, "com.apple.SystemConfiguration.NetworkInformation_sim") ||
                         !strcmp(neg_svc, "com.apple.dnssd.service")) &&
                        (!state->channels || !kernel_channel_lookup(state->channels, neg_svc))) {
                        uint32_t bname = !strcmp(neg_svc, "com.apple.dnssd.service")
                            ? darwin_dnssd_port(state)
                            : (!strcmp(neg_svc, "com.apple.SystemConfiguration.NetworkInformation") ||
                               !strcmp(neg_svc, "com.apple.SystemConfiguration.NetworkInformation_sim"))
                                ? darwin_nwi_port(state)
                                : darwin_configd_port(state);
                        DarwinPort *rp = darwin_port(state, local);
                        if (bname && rp) {
                            unsigned char rbuf[DARWIN_BOOTSTRAP_MESSAGE_MAX];
                            size_t rlen = darwin_bootstrap_lookup_reply(rbuf, local, rp->sequence,
                                                                        (uint32_t)kernel_getpid(task), 0,
                                                                        bname, 0);
                            size_t xpc_off = !(bits & 0x80000000u) ? sizeof(DarwinMachHeader) : 40u;
                            if (sent >= xpc_off + 4 && rlen >= 44) {
                                uint32_t req_magic = 0;
                                memcpy(&req_magic, req_buf + xpc_off, 4);
                                if (req_magic == 0x7870633fu) memcpy(rbuf + 40, &req_magic, 4);
                            }
                            if (capacity >= rlen && !guest_copy_out(memory, receive_address, rbuf, rlen)) {
                                ++rp->sequence;
                                return 0;
                            }
                            DarwinPort *bp = darwin_port(state, bname);
                            if (bp) darwin_port_clear(state, bp);
                        }
                    }
                    // Serve com.apple.diagnosticd / com.apple.sleepd.sleepserver via an in-kernel
                    // null-sink port when no real daemon is registered, so libsystem_trace and
                    // Sleep.framework (HKSPSleepStore) keep one quiet connection instead of
                    // retrying bootstrap_look_up and logging errors thousands of times per second.
                    if ((!strcmp(neg_svc, "com.apple.diagnosticd") ||
                         !strcmp(neg_svc, "com.apple.sleepd.sleepserver")) &&
                        (!state->channels || !kernel_channel_lookup(state->channels, neg_svc))) {
                        DarwinPort *sink = NULL;
                        for (uint16_t cur = state->service_port_head; cur;) {
                            DarwinPort *p = darwin_port_at(state, (size_t)(cur - 1u));
                            cur = p->kind_next;
                            if (p->kind == DARWIN_PORT_SERVICE && p->service_flags == DARWIN_SERVICE_FLAG_SINK &&
                                p->endpoint == 0 && p->send_refs < UINT16_MAX) {
                                sink = p;
                                break;
                            }
                        }
                        if (!sink) {
                            uint32_t sname = darwin_receive_port(state, 0, 0, 0);
                            if (sname) {
                                sink = darwin_port(state, sname);
                                darwin_port_set_kind(state, sink, DARWIN_PORT_SERVICE);
                                sink->service_flags = DARWIN_SERVICE_FLAG_SINK;
                                sink->endpoint = 0;
                            }
                        }
                        DarwinPort *rp = darwin_port(state, local);
                        if (sink && rp && sink->send_refs < UINT16_MAX) {
                            unsigned char rbuf[DARWIN_BOOTSTRAP_MESSAGE_MAX];
                            size_t rlen = darwin_bootstrap_lookup_reply(rbuf, local, rp->sequence,
                                                                        (uint32_t)kernel_getpid(task), 0,
                                                                        sink->name, 0);
                            size_t xpc_off = !(bits & 0x80000000u) ? sizeof(DarwinMachHeader) : 40u;
                            if (sent >= xpc_off + 4 && rlen >= 44) {
                                uint32_t req_magic = 0;
                                memcpy(&req_magic, req_buf + xpc_off, 4);
                                if (req_magic == 0x7870633fu) memcpy(rbuf + 40, &req_magic, 4);
                            }
                            if (capacity >= rlen && !guest_copy_out(memory, receive_address, rbuf, rlen)) {
                                ++sink->send_refs;
                                ++rp->sequence;
                                return 0;
                            }
                        }
                    }
                    uint64_t now_ns = (uint64_t)kernel_clock_monotonic_ns();
                    for (unsigned ni = 0; ni < 32; ++ni) {
                        if (state->neg_lookups[ni].reply_len &&
                            now_ns < state->neg_lookups[ni].until_ns &&
                            !strcmp(state->neg_lookups[ni].name, neg_svc) &&
                            (!state->channels || !kernel_channel_lookup(state->channels, neg_svc))) {
                            uint32_t rlen = state->neg_lookups[ni].reply_len;
                            if (capacity >= rlen && rlen <= sizeof(state->neg_lookups[0].reply)) {
                                unsigned char rbuf[256];
                                memcpy(rbuf, state->neg_lookups[ni].reply, rlen);
                                DarwinMachHeader rhdr;
                                memcpy(&rhdr, rbuf, sizeof(rhdr));
                                rhdr.local_port = local;
                                memcpy(rbuf, &rhdr, sizeof(rhdr));
                                DarwinPort *rp = darwin_port(state, local);
                                if (rp && rhdr.size + 12 <= rlen) {
                                    uint32_t seq = rp->sequence;
                                    memcpy(rbuf + rhdr.size + 8, &seq, sizeof(seq));
                                }
                                if (!guest_copy_out(memory, receive_address, rbuf, rlen)) {
                                    if (rp) ++rp->sequence;
                                    return 0;
                                }
                            }
                            break;
                        }
                    }
                }
            }
        }
        DarwinMachHeader header = {.bits = bits, .size = sent, .remote_port = destination,
                                    .local_port = local, .voucher = (uint32_t)args[4], .id = (int32_t)id};
        int result = darwin_mach_send_wait(task, darwin, server, send_address, header, options, (uint32_t)args[7]);
        if (result || !(options & MACH_RECEIVE)) return result;
        int rret = darwin_mach_receive_wait(task, darwin, receive, receive_address, capacity, options, (uint32_t)args[7]);
        if (rret == -LINUX_ERESTARTNOINTR && dthread) dthread->mach_send_done = 1;
        if (!rret && neg_svc[0]) {
            unsigned char rbuf[256];
            uint32_t peek = capacity < sizeof(rbuf) ? capacity : (uint32_t)sizeof(rbuf);
            if (peek >= sizeof(DarwinMachHeader) + 32 && !guest_copy_in(memory, receive_address, rbuf, peek)) {
                DarwinMachHeader rhdr;
                memcpy(&rhdr, rbuf, sizeof(rhdr));
                // Simple XPC reply { [rec_execcnt, req_pid,] "error": int64(3 /* ESRCH */) } with trailer fits in <= 256 bytes.
                if (!(rhdr.bits & 0x80000000u) && (uint32_t)rhdr.id == 0x20000000u &&
                    rhdr.size >= 56 && rhdr.size <= 160) {
                    // Check for XPC magic ("@XPC" or iOS 26 "?cpx"), "error\0", XPC_INT64 (0x3000), value == 3 (ESRCH) or 113.
                    uint32_t magic = 0;
                    memcpy(&magic, rbuf + sizeof(DarwinMachHeader), 4);
                    if (magic == 0x40585043u || magic == 0x7870633fu) {
                        int is_esrch = 0;
                        for (uint32_t off = (uint32_t)sizeof(DarwinMachHeader) + 20; off + 20 <= rhdr.size; off += 4) {
                            if (!memcmp(rbuf + off, "error\0\0\0", 8)) {
                                uint32_t xtype = 0;
                                uint64_t xval = 0;
                                memcpy(&xtype, rbuf + off + 8, 4);
                                memcpy(&xval, rbuf + off + 12, 8);
                                if (xtype == 0x3000u && (xval == 3u || xval == 113u)) is_esrch = 1;
                                break;
                            }
                        }
                        if (is_esrch) {
                            // Include trailer (usually 52 bytes) if present within capacity.
                            uint32_t tsize = 0;
                            if (rhdr.size + 8 <= peek) memcpy(&tsize, rbuf + rhdr.size + 4, 4);
                            uint32_t total = rhdr.size + (tsize >= 8 && rhdr.size + tsize <= peek ? tsize : 8u);
                            if (total <= sizeof(state->neg_lookups[0].reply)) {
                                unsigned slot = 32;
                                for (unsigned ni = 0; ni < 32; ++ni) {
                                    if (state->neg_lookups[ni].reply_len &&
                                        !strcmp(state->neg_lookups[ni].name, neg_svc)) {
                                        slot = ni;
                                        break;
                                    }
                                }
                                if (slot == 32) slot = state->neg_lookup_next++ & 31u;
                                memcpy(state->neg_lookups[slot].name, neg_svc, strlen(neg_svc) + 1);
                                state->neg_lookups[slot].until_ns =
                                    (uint64_t)kernel_clock_monotonic_ns() + UINT64_C(60000000000);
                                state->neg_lookups[slot].reply_len = total;
                                memcpy(state->neg_lookups[slot].reply, rbuf, total);
                            }
                        }
                    }
                }
            }
        }
        return rret;
    }
    DarwinPort *reply = darwin_port(state, local);
    if ((options & 3) == MACH_SEND && server && server->kind == DARWIN_PORT_SERVICE &&
        (server->send_refs || ((bits & 255) == MACH_MOVE_SEND_ONCE && server->send_once_refs))) {
        if (server->service_flags & DARWIN_SERVICE_FLAG_SINK) {
            if ((bits & 0x80000000u) && sent >= sizeof(DarwinMachHeader) + sizeof(uint32_t)) {
                uint32_t dcount = 0;
                if (!guest_copy_in(memory, send_address + sizeof(DarwinMachHeader), &dcount, sizeof(dcount)) &&
                    dcount <= 4) {
                    size_t off = sizeof(DarwinMachHeader) + sizeof(dcount);
                    for (uint32_t di = 0; di < dcount && off + sizeof(DarwinMachPortDescriptor) <= sent; ++di) {
                        DarwinMachPortDescriptor d;
                        if (guest_copy_in(memory, send_address + off, &d, sizeof(d))) break;
                        off += sizeof(d);
                        if (d.type != 0) continue;
                        DarwinPort *dp = darwin_port(state, d.name);
                        if (!dp) continue;
                        if (d.disposition == MACH_MOVE_RECEIVE && dp->kind == DARWIN_PORT_RECEIVE) {
                            darwin_port_set_kind(state, dp, DARWIN_PORT_SERVICE);
                            dp->service_flags = DARWIN_SERVICE_FLAG_SINK;
                            dp->endpoint = 0;
                        } else if (d.disposition == MACH_MOVE_SEND && dp->send_refs) {
                            --dp->send_refs;
                        } else if (d.disposition == MACH_MOVE_SEND_ONCE && dp->send_once_refs) {
                            --dp->send_once_refs;
                        }
                    }
                }
            }
            if ((bits & 255) == MACH_MOVE_SEND && server->send_refs) {
                if (!--server->send_refs) darwin_port_cache_evict(state, destination);
            }
            if ((bits & 255) == MACH_MOVE_SEND_ONCE && server->send_once_refs) --server->send_once_refs;
            if (server->send_refs)
                __atomic_store_n(&state->sink_port_cache[(destination >> 2) & 31u], destination, __ATOMIC_RELEASE);
            return DARWIN_KERN_SUCCESS;
        }
        if (local && (!reply || reply->kind != DARWIN_PORT_RECEIVE)) return MACH_SEND_INVALID_RIGHT;
        return darwin_service_rpc(task, darwin, server, reply, send_address, sent, 0, bits, options, id);
    }
    if ((options & 3) == MACH_SEND && server && server->kind == DARWIN_PORT_DNSSD && server->send_refs)
        return darwin_dnssd_send(task, darwin, server, send_address, sent, bits, id, local);
    if ((options & 3) == MACH_SEND && server && server->send_refs &&
        server->kind == DARWIN_PORT_WINDOWSERVER) {
        if (darwin && darwin->trace_stderr && darwin->service_trace_enabled && darwin->service_trace_enabled()) {
            char line[128];
            int n = snprintf(line, sizeof(line), "vmia ws-notify id=0x%x bits=0x%x sent=%u\n", id, bits, sent);
            if (n > 0) darwin->trace_stderr(line, (size_t)n);
        }
        return darwin_windowserver_notify(task, send_address, bits, id, sent);
    }
    if ((options & 3) == MACH_SEND && server && server->send_refs &&
        server->kind == DARWIN_PORT_CARENDERSERVER) {
        if (darwin && darwin->trace_stderr && darwin->service_trace_enabled && darwin->service_trace_enabled()) {
            char line[128];
            int n = snprintf(line, sizeof(line), "vmia ca-notify id=0x%x bits=0x%x sent=%u surfaces=%d\n",
                             id, bits, sent, kernel_darwin_state(task->process)->surfaces ? 1 : 0);
            if (n > 0) darwin->trace_stderr(line, (size_t)n);
        }
        return darwin_carenderserver_notify(task, destination, send_address, bits, id, sent);
    }
    if (server && server->kind == DARWIN_PORT_CFPREFSD && server->send_refs &&
        ((options & 3) == MACH_SEND ||
         ((options & 3) == 3 && reply && reply->kind == DARWIN_PORT_RECEIVE && local == receive)))
        return darwin_cfprefsd_rpc(task, darwin, server, send_address, receive_address, sent,
                                   capacity, bits, options, id, local, (uint32_t)args[7]);
    if (server && server->kind == DARWIN_PORT_LIBINFO && server->send_refs &&
        ((options & 3) == MACH_SEND ||
         ((options & 3) == 3 && reply && reply->kind == DARWIN_PORT_RECEIVE && local == receive)))
        return darwin_libinfo_rpc(task, darwin, server, send_address, receive_address, sent,
                                  capacity, bits, options, id, local, (uint32_t)args[7]);
    if (server && server->kind == DARWIN_PORT_LSD && server->send_refs &&
        ((options & 3) == MACH_SEND ||
         ((options & 3) == 3 && reply && reply->kind == DARWIN_PORT_RECEIVE && local == receive)))
        return darwin_lsd_rpc(task, darwin, server, send_address, receive_address, sent,
                              capacity, bits, options, id, local, (uint32_t)args[7]);
    if (server && server->kind == DARWIN_PORT_PASTEBOARD && server->send_refs &&
        ((options & 3) == MACH_SEND ||
         ((options & 3) == 3 && reply && reply->kind == DARWIN_PORT_RECEIVE && local == receive)))
        return darwin_pasteboard_rpc(task, darwin, server, send_address, receive_address, sent,
                                     capacity, bits, options, id, local, (uint32_t)args[7]);
    if (server && server->kind == DARWIN_PORT_NWI && server->send_refs &&
        ((options & 3) == MACH_SEND ||
         ((options & 3) == 3 && reply && reply->kind == DARWIN_PORT_RECEIVE && local == receive)))
        return darwin_nwi_rpc(task, darwin, server, send_address, receive_address, sent,
                              capacity, bits, options, id, local, (uint32_t)args[7]);
    if (server && server->kind == DARWIN_PORT_TRUSTD && server->send_refs &&
        ((options & 3) == MACH_SEND ||
         ((options & 3) == 3 && reply && reply->kind == DARWIN_PORT_RECEIVE && local == receive)))
        return darwin_trustd_rpc(task, darwin, server, send_address, receive_address, sent,
                                 capacity, bits, options, id, local, (uint32_t)args[7]);
    if (server && server->kind == DARWIN_PORT_RUNNINGBOARD && server->send_refs &&
        ((options & 3) == MACH_SEND ||
         ((options & 3) == 3 && reply && reply->kind == DARWIN_PORT_RECEIVE && local == receive)))
        return darwin_runningboard_rpc(task, darwin, server, send_address, receive_address, sent,
                                       capacity, bits, options, id, local, (uint32_t)args[7]);
    if (server && server->kind == DARWIN_PORT_SECINITD && server->send_refs &&
        ((options & 3) == MACH_SEND ||
         ((options & 3) == 3 && reply && reply->kind == DARWIN_PORT_RECEIVE && local == receive)))
        return darwin_secinitd_rpc(task, darwin, server, send_address, receive_address, sent,
                                   capacity, bits, options, id, local, (uint32_t)args[7]);
    if (server && server->kind == DARWIN_PORT_CONTAINERMANAGERD && server->send_refs &&
        ((options & 3) == MACH_SEND ||
         ((options & 3) == 3 && reply && reply->kind == DARWIN_PORT_RECEIVE && local == receive)))
        return darwin_containermanagerd_rpc(task, darwin, server, send_address, receive_address, sent,
                                            capacity, bits, options, id, local, (uint32_t)args[7]);
    if (server && server->kind == DARWIN_PORT_XPC_STUB && server->send_refs &&
        ((options & 3) == MACH_SEND ||
         ((options & 3) == 3 && reply && reply->kind == DARWIN_PORT_RECEIVE && local == receive)))
        return darwin_xpc_stub_rpc(task, darwin, server, send_address, receive_address, sent,
                                   capacity, bits, options, id, local, (uint32_t)args[7]);
    if ((args[1] & 3) != 3 || !reply || reply->kind != DARWIN_PORT_RECEIVE || local != receive)
        return DARWIN_KERN_NOT_SUPPORTED;
    if (destination == DARWIN_BOOTSTRAP && state->bootstrap_refs) {
        if (((id == DARWIN_BOOTSTRAP_LOOKUP || id == DARWIN_BOOTSTRAP_CHECK_IN) && (uint32_t)args[5] == 1) ||
            ((id == DARWIN_BOOTSTRAP_REGISTER || id == DARWIN_BOOTSTRAP_REGISTER2) && (uint32_t)args[5] == 2) ||
            ((id == DARWIN_BOOTSTRAP_XPC_LOOKUP || id == DARWIN_BOOTSTRAP_XPC_CHECK_IN) && !(uint32_t)args[5]))
            return darwin_bootstrap_rpc(task, darwin, send_address, receive_address, reply, sent, capacity, options);
        if (id == 708 && sent == sizeof(DarwinMachHeader) && capacity >= sizeof(DarwinMachPortReply)) {
            // iOS Simulator launchd_sim bootstrap check-in (MIG 708 -> 808):
            // return a fresh receive right so launchd_sim can register it as its simulator bootstrap port.
            uint32_t sim_port = darwin_receive_port(state, 0, 5, 0);
            if (!sim_port) return DARWIN_KERN_NO_SPACE;
            DarwinMachPortReply response = {
                .header = {.bits = 0x80000000u | (18u << 8),
                           .size = offsetof(DarwinMachPortReply, trailer_type),
                           .local_port = local, .id = 808},
                .descriptors = 1,
                .port = sim_port, .disposition = MACH_MOVE_RECEIVE,
                .trailer_size = 8,
            };
            if (guest_copy_out(memory, receive_address, &response, sizeof(response))) {
                darwin_port_clear(state, darwin_port(state, sim_port));
                return DARWIN_KERN_INVALID_ADDRESS;
            }
            return DARWIN_KERN_SUCCESS;
        }
        if (id == DARWIN_BOOTSTRAP_XPC_SERVICE_INFO && (uint32_t)args[5] <= 1u) {
            if (state->xpc_service_name[0]) {
                unsigned char rmsg[DARWIN_BOOTSTRAP_MESSAGE_MAX];
                darwin_bootstrap_service_info_reply(rmsg, reply->name, reply->sequence,
                                                    state->xpc_service_name);
                return darwin_bootstrap_deliver_reply(task, darwin, reply, receive_address,
                                                      capacity, options, rmsg);
            }
            return darwin_bootstrap_error(task, darwin, receive_address, reply, capacity, options,
                                          DARWIN_BOOTSTRAP_UNKNOWN_SERVICE);
        }
        if ((id == DARWIN_BOOTSTRAP_XPC_PID_DOMAIN_SERVICES ||
             id == DARWIN_BOOTSTRAP_XPC_PID_DOMAIN_INIT ||
             id == DARWIN_BOOTSTRAP_XPC_PID_DOMAIN_ACTIVATE) &&
            (uint32_t)args[5] <= 1u) {
            unsigned char rmsg[DARWIN_BOOTSTRAP_MESSAGE_MAX];
            darwin_bootstrap_register_reply(rmsg, reply->name, reply->sequence, 0);
            return darwin_bootstrap_deliver_reply(task, darwin, reply, receive_address, capacity, options, rmsg);
        }
        if (id == 0x40000193u /* _xpc_event_publisher_fetch_subscriptions */ && (uint32_t)args[5] <= 1u) {
            unsigned char xpc_body[128];
            DarwinXpcWriter w = {.buf = xpc_body, .cap = sizeof(xpc_body), .pos = 0, .overflow = 0};
            darwin_xpc_write_header(&w);
            size_t root = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 1u);
            darwin_xpc_write_kv_empty_array(&w, "events");
            darwin_xpc_end_container(&w, root, 1u);
            if (!w.overflow && sizeof(DarwinMachHeader) + w.pos + 52u <= DARWIN_BOOTSTRAP_MESSAGE_MAX) {
                unsigned char rmsg[DARWIN_BOOTSTRAP_MESSAGE_MAX];
                memset(rmsg, 0, sizeof(rmsg));
                DarwinMachHeader hdr = {
                    .bits = 18u << 8,
                    .size = (uint32_t)(sizeof(DarwinMachHeader) + w.pos),
                    .local_port = reply->name,
                    .id = 0x20000000u, /* XPC_REPLY */
                };
                memcpy(rmsg, &hdr, sizeof(hdr));
                memcpy(rmsg + sizeof(hdr), xpc_body, w.pos);
                const uint32_t trailer[13] = {0, 52, reply->sequence, 0, 0, UINT32_MAX, 0, 0, 0, 0, 1, 0, 1};
                memcpy(rmsg + hdr.size, trailer, sizeof(trailer));
                return darwin_bootstrap_deliver_reply(task, darwin, reply, receive_address, capacity, options, rmsg);
            }
        }
        if (id == 0x400002c8u /* _xpc_connection_copy_attrs */) {
            unsigned char xpc_body[128];
            DarwinXpcWriter w = {.buf = xpc_body, .cap = sizeof(xpc_body), .pos = 0, .overflow = 0};
            darwin_xpc_write_header(&w);
            size_t root = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 1u);
            darwin_xpc_write_key(&w, "attrs");
            size_t attrs = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 0u);
            darwin_xpc_end_container(&w, attrs, 0u);
            darwin_xpc_end_container(&w, root, 1u);
            if (!w.overflow && sizeof(DarwinMachHeader) + w.pos + 52u <= DARWIN_BOOTSTRAP_MESSAGE_MAX) {
                unsigned char rmsg[DARWIN_BOOTSTRAP_MESSAGE_MAX];
                memset(rmsg, 0, sizeof(rmsg));
                DarwinMachHeader hdr = {
                    .bits = 18u << 8,
                    .size = (uint32_t)(sizeof(DarwinMachHeader) + w.pos),
                    .local_port = reply->name,
                    .id = 0x20000000u, /* XPC_REPLY */
                };
                memcpy(rmsg, &hdr, sizeof(hdr));
                memcpy(rmsg + sizeof(hdr), xpc_body, w.pos);
                const uint32_t trailer[13] = {0, 52, reply->sequence, 0, 0, UINT32_MAX, 0, 0, 0, 0, 1, 0, 1};
                memcpy(rmsg + hdr.size, trailer, sizeof(trailer));
                return darwin_bootstrap_deliver_reply(task, darwin, reply, receive_address, capacity, options, rmsg);
            }
        }
        if ((id & 0xf0000000u) == 0x40000000u) {
            if (darwin && darwin->trace_stderr && darwin->service_trace_enabled &&
                darwin->service_trace_enabled()) {
                unsigned char bmsg[256];
                size_t copy = sent < sizeof(bmsg) ? sent : sizeof(bmsg);
                if (!guest_copy_in(memory, send_address, bmsg, copy)) {
                    char trace[320];
                    int tn = snprintf(trace, sizeof(trace),
                                      "vmia darwin-bootstrap-unknown id=0x%x sent=%u desc=%u",
                                      id, sent, (uint32_t)args[5]);
                    for (size_t i = sizeof(DarwinMachHeader); i < copy && tn > 0 && (size_t)tn + 6 < sizeof(trace); ++i) {
                        unsigned char ch = bmsg[i];
                        if (ch >= 0x20 && ch < 0x7f) trace[tn++] = (char)ch;
                        else if (ch == 0 && (i == sizeof(DarwinMachHeader) || trace[tn - 1] != ' ')) trace[tn++] = ' ';
                    }
                    if (tn > 0 && (size_t)tn + 2 < sizeof(trace)) {
                        trace[tn++] = '\n';
                        darwin->trace_stderr(trace, (size_t)tn);
                    }
                }
            }
            return darwin_bootstrap_error(task, darwin, receive_address, reply, capacity, options,
                                          DARWIN_BOOTSTRAP_UNKNOWN_SERVICE);
        }
    }
    if (server && server->kind == DARWIN_PORT_SERVICE && server->send_refs && send_address == receive_address) {
        if (server->service_flags & DARWIN_SERVICE_FLAG_SINK) {
            if ((bits & 255) == MACH_MOVE_SEND && server->send_refs) --server->send_refs;
            if (reply && reply->kind == DARWIN_PORT_RECEIVE) {
                unsigned char rbuf[DARWIN_BOOTSTRAP_MESSAGE_MAX];
                size_t rlen = darwin_bootstrap_lookup_reply(rbuf, local, reply->sequence,
                                                            (uint32_t)kernel_getpid(task), 0, 0, 3);
                uint32_t v5 = 0x7870633fu;
                if (rlen >= 28) memcpy(rbuf + sizeof(DarwinMachHeader), &v5, 4);
                if (capacity >= rlen && !guest_copy_out(memory, receive_address, rbuf, rlen)) {
                    ++reply->sequence;
                    return DARWIN_KERN_SUCCESS;
                }
            }
            return MACH_RECEIVE_TIMED_OUT;
        }
        return darwin_service_rpc(task, darwin, server, reply, send_address, sent, capacity, bits, options, id);
    }
    if (server && server->kind == DARWIN_PORT_CONFIGD && server->send_refs)
        return darwin_configd_rpc(task, send_address, receive_address, local, id, sent, capacity);
    if (server && server->kind == DARWIN_PORT_FSEVENTS && server->send_refs)
        return darwin_fsevents_rpc(task, receive_address, local, id, capacity);
    if (server && server->kind == DARWIN_PORT_DIRHELPER && server->send_refs)
        return darwin_dirhelper_rpc(task, receive_address, local, id, capacity);
    if (server && server->kind == DARWIN_PORT_WINDOWSERVER && server->send_refs) {
        if (darwin && darwin->trace_stderr && darwin->service_trace_enabled && darwin->service_trace_enabled()) {
            char line[128];
            int n = snprintf(line, sizeof(line), "vmia ws-rpc id=0x%x sent=%u cap=%u\n", id, sent, capacity);
            if (n > 0) darwin->trace_stderr(line, (size_t)n);
        }
        return darwin_windowserver_rpc(task, send_address, receive_address, local, id, sent, capacity);
    }
    if (server && server->kind == DARWIN_PORT_CARENDERSERVER && server->send_refs) {
        if (darwin && darwin->trace_stderr && darwin->service_trace_enabled && darwin->service_trace_enabled()) {
            char line[128];
            int n = snprintf(line, sizeof(line), "vmia ca-rpc id=0x%x sent=%u cap=%u\n", id, sent, capacity);
            if (n > 0) darwin->trace_stderr(line, (size_t)n);
        }
        return darwin_carenderserver_rpc(task, send_address, receive_address, local, id, sent, capacity);
    }
    if (vector) return DARWIN_KERN_NOT_SUPPORTED;
    if (server && server->kind == DARWIN_PORT_IOKIT && server->send_refs)
        return darwin_iokit_rpc(task, darwin, server, args[0], local, id, sent, capacity);
    if (server && server->kind == DARWIN_PORT_TASK_ID_TOKEN && server->send_refs && id == 3458)
        return darwin_task_identity_token_rpc(task, server, args[0], local, id, sent, capacity);
    if (server && server->kind == DARWIN_PORT_VOUCHER && server->send_refs && id == 5403)
        return darwin_voucher_rpc(memory, args[0], local, sent, capacity);
    if ((id == 3420 || id == 3421) && (destination == DARWIN_TASK_SELF ||
        (server && server->kind == DARWIN_PORT_TASK_NAME && server->send_refs))) {
        unsigned held = task->locks_held;
        kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
        int status = darwin_task_policy(task, destination == DARWIN_TASK_SELF ? NULL : server,
                                        args[0], local, sent, capacity, id);
        kernel_lock_narrow(task, held);
        return status;
    }
    if ((id == 3601 || id == 3603) &&
        (destination == DARWIN_THREAD_SELF ||
         (server && server->kind == DARWIN_PORT_THREAD && server->send_refs))) {
        // act_get_state (3601) / thread_get_state (3603): ARM_THREAD_STATE64 (flavor 6, 68 words).
        enum { DARWIN_ARM_THREAD_STATE64 = 6, DARWIN_ARM_THREAD_STATE64_COUNT = 68, DARWIN_MIG_ARRAY_TOO_LARGE = -307 };
        typedef struct {
            DarwinMachHeader header;
            uint8_t ndr[8];
            uint32_t flavor;
            uint32_t count;
        } ThreadGetStateReq;
        typedef struct {
            DarwinMachHeader header;
            uint8_t ndr[8];
            int32_t result;
            uint32_t count;
            uint32_t state[DARWIN_ARM_THREAD_STATE64_COUNT];
            uint32_t trailer_type, trailer_size;
        } ThreadGetStateReply;
        _Static_assert(sizeof(ThreadGetStateReq) == 40, "thread_get_state MIG request");
        _Static_assert(offsetof(ThreadGetStateReply, trailer_type) == 40 + DARWIN_ARM_THREAD_STATE64_COUNT * 4,
                       "thread_get_state MIG reply");
        if (sent < sizeof(ThreadGetStateReq) || capacity < sizeof(DarwinMachStatusReply))
            return DARWIN_KERN_INVALID_ARGUMENT;
        ThreadGetStateReq req;
        unsigned held = task->locks_held;
        kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
        int bad_in = guest_copy_in(memory, send_address, &req, sizeof(req));
        kernel_lock_narrow(task, held);
        if (bad_in) return DARWIN_KERN_INVALID_ADDRESS;
        int32_t err_rc = 0;
        if (req.flavor != DARWIN_ARM_THREAD_STATE64) err_rc = DARWIN_KERN_INVALID_ARGUMENT;
        else if (req.count < DARWIN_ARM_THREAD_STATE64_COUNT || capacity < sizeof(ThreadGetStateReply))
            err_rc = DARWIN_MIG_ARRAY_TOO_LARGE;
        ThreadGetStateReply reply = {0};
        if (!err_rc) {
            int found = 0;
            kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
            KernelTask *target = NULL;
            if (destination == DARWIN_THREAD_SELF) {
                target = task;
            } else {
                for (KernelTask *t = task->process->tasks; t; t = t->next_task) {
                    if (t->exiting) continue;
                    uint32_t tport = kernel_darwin_thread(t)->self_port ? kernel_darwin_thread(t)->self_port
                                                                        : DARWIN_THREAD_SELF;
                    if (tport == destination) { target = t; break; }
                }
            }
            if (target) {
                found = 1;
                if (target == task && task->regs) {
                    darwin_arm64_thread_state_from_regs(task->regs, reply.state);
                } else {
                    const DarwinAbiThread *dt = kernel_darwin_thread(target);
                    struct {
                        uint64_t x[29], fp, lr, sp, pc;
                        uint32_t cpsr, flags;
                    } ts = {
                        .fp = __atomic_load_n(&dt->last_fp, __ATOMIC_RELAXED),
                        .lr = __atomic_load_n(&dt->last_lr, __ATOMIC_RELAXED),
                        .sp = __atomic_load_n(&dt->last_sp, __ATOMIC_RELAXED),
                        .pc = __atomic_load_n(&dt->last_pc, __ATOMIC_RELAXED),
                    };
                    memcpy(reply.state, &ts, sizeof(ts));
                }
            }
            kernel_lock_narrow(task, held);
            if (!found) err_rc = DARWIN_KERN_INVALID_ARGUMENT;
        }
        if (err_rc) {
            DarwinMachStatusReply err_reply = {
                .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                           .local_port = local, .id = id + 100},
                .ndr = {[4] = 1},
                .result = err_rc,
                .trailer_size = 8,
            };
            kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
            int bad_out = guest_copy_out(memory, receive_address, &err_reply, sizeof(err_reply));
            kernel_lock_narrow(task, held);
            return bad_out ? DARWIN_KERN_INVALID_ADDRESS : 0;
        }
        reply.header = (DarwinMachHeader){
            .bits = 18u << 8, .size = offsetof(ThreadGetStateReply, trailer_type),
            .local_port = local, .id = id + 100,
        };
        reply.ndr[4] = 1;
        reply.result = DARWIN_KERN_SUCCESS;
        reply.count = DARWIN_ARM_THREAD_STATE64_COUNT;
        reply.trailer_size = 8;
        kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
        int bad_out = guest_copy_out(memory, receive_address, &reply, sizeof(reply));
        kernel_lock_narrow(task, held);
        return bad_out ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if ((id == 3605 || id == 3606) &&
        (destination == DARWIN_THREAD_SELF ||
         (server && server->kind == DARWIN_PORT_THREAD && server->send_refs))) {
        if (sent != sizeof(DarwinMachHeader) || capacity < sizeof(DarwinMachStatusReply))
            return DARWIN_KERN_INVALID_ARGUMENT;
        KernelTask *target = NULL;
        for (KernelTask *t = task->process->tasks; t; t = t->next_task) {
            if (t->exiting) continue;
            uint32_t tport = kernel_darwin_thread(t)->self_port ? kernel_darwin_thread(t)->self_port : DARWIN_THREAD_SELF;
            if (tport == destination) { target = t; break; }
        }
        int32_t rc = DARWIN_KERN_INVALID_ARGUMENT;
        if (target) {
            if (id == 3605) { // thread_suspend
                ++kernel_darwin_thread(target)->suspend_count;
                rc = DARWIN_KERN_SUCCESS;
                if (target == task && darwin && darwin->unlock_before_wait && darwin->lock_after_wait) {
                    KernelThreadBlocker blocker;
                    kernel_blocker_init(&blocker);
                    kernel_darwin_thread(task)->suspend_blocker = &blocker;
                    // A signal does not resume the thread. A freeze restarts the call after the thaw.
                    int restart = 0;
                    while (kernel_darwin_thread(task)->suspend_count > 0 && !__atomic_load_n(&task->exiting, __ATOMIC_ACQUIRE)) {
                        restart = atomic_load_explicit(&task->process->freezing, memory_order_acquire) != 0;
                        if (restart) break;
                        kernel_blocker_reset(&blocker);
                        kernel_darwin_wait_unlock(task, darwin);
                        (void)kernel_blocker_wait_control(&blocker, -1);
                        kernel_darwin_wait_lock(task, darwin);
                    }
                    kernel_darwin_thread(task)->suspend_blocker = NULL;
                    kernel_blocker_destroy(&blocker);
                    if (restart) {
                        --kernel_darwin_thread(task)->suspend_count;
                        return -LINUX_ERESTARTNOINTR;
                    }
                }
            } else { // thread_resume
                if (!kernel_darwin_thread(target)->suspend_count) {
                    rc = DARWIN_KERN_FAILURE;
                } else {
                    --kernel_darwin_thread(target)->suspend_count;
                    if (!kernel_darwin_thread(target)->suspend_count && kernel_darwin_thread(target)->suspend_blocker)
                        kernel_blocker_signal((KernelThreadBlocker *)kernel_darwin_thread(target)->suspend_blocker, 0);
                    rc = DARWIN_KERN_SUCCESS;
                }
            }
        }
        DarwinMachStatusReply reply = {
            .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                       .local_port = local, .id = id + 100},
            .ndr = {[4] = 1},
            .result = rc,
            .trailer_size = 8,
        };
        return guest_copy_out(memory, receive_address, &reply, sizeof(reply)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
    }
    if ((id == 3613 || id == 3614 || id == 3615 || id == 3617 || id == 3618) &&
        (destination == DARWIN_THREAD_SELF ||
         (server && server->kind == DARWIN_PORT_THREAD && server->send_refs))) {
        if (id == 3613) return darwin_exception_ports_set(memory, args[0], local, capacity, id);
        if (id == 3614 || id == 3615) return darwin_exception_ports_get(memory, args[0], local, sent, capacity, id);
        unsigned held = task->locks_held;
        kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
        int status = darwin_thread_policy(task, args[0], local, sent, capacity, id);
        kernel_lock_narrow(task, held);
        return status;
    }
    if (server && server->kind == DARWIN_PORT_TASK_NAME && server->send_refs) {
        if (id == 3206) {
            if (sent != sizeof(DarwinMachHeader) + 12 || capacity < sizeof(DarwinMachStatusReply))
                return DARWIN_KERN_INVALID_ARGUMENT;
            const DarwinMachStatusReply reply_msg = {
                .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                           .local_port = local, .id = 3306},
                .ndr = {[4] = 1}, .result = DARWIN_KERN_INVALID_TASK, .trailer_size = 8,
            };
            return guest_copy_out(memory, args[0], &reply_msg, sizeof(reply_msg))
                       ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
        }
        if (id == 3405) return darwin_task_info(task, server, args[0], local, sent, capacity);
        if (id == 3457 || id == 3458)
            return darwin_task_identity_token_rpc(task, server, args[0], local, id, sent, capacity);
        if (id == 4811)
            return darwin_remote_map_rpc(task, darwin, server, send_address, receive_address, local, sent, capacity);
        if (darwin && darwin->diag_log)
            darwin->diag_log("task_name_unsupported_mig", id, server->watch_pid, sent);
        return DARWIN_KERN_NOT_SUPPORTED;
    }
    if (destination == DARWIN_TASK_SELF && id == 3206) {
        struct {
            DarwinMachHeader header;
            uint8_t ndr[8];
            uint32_t name;
        } req;
        if (sent != sizeof(req) || capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
        if (guest_copy_in(memory, args[0], &req, sizeof(req))) return DARWIN_KERN_INVALID_ADDRESS;
        const DarwinMachStatusReply reply_msg = {
            .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                       .local_port = local, .id = 3306},
            .ndr = {[4] = 1}, .result = darwin_port_deallocate_name(task, darwin, DARWIN_TASK_SELF, req.name),
            .trailer_size = 8,
        };
        return guest_copy_out(memory, args[0], &reply_msg, sizeof(reply_msg))
                   ? DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
    }
    if (destination == DARWIN_TASK_SELF && id == 3207)
        return darwin_port_get_refs(task, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3209)
        return darwin_port_peek(task, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3215)
        return darwin_port_extract_right(task, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3218)
        return darwin_port_set_attributes(task, darwin, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3228)
        return darwin_port_context_reply(task, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3229)
        return darwin_port_set_context(task, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3240)
        return darwin_port_is_connection_for_service(memory, state, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3242)
        return darwin_port_assert_guard(memory, state, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3402)
        return darwin_task_threads(task, receive_address, local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3403)
        return darwin_register_ports(task, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3404)
        return darwin_lookup_registered_ports(memory, state, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3405) {
        if (reply && reply->kind == DARWIN_PORT_RECEIVE)
            __atomic_store_n(&state->receive_port_cache[(local >> 2) & 31u], local, __ATOMIC_RELEASE);
        return darwin_task_info(task, NULL, args[0], local, sent, capacity);
    }
    if (destination == DARWIN_TASK_SELF && id == 3409)
        return darwin_task_special_port(task, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3410)
        return darwin_set_special_port(task, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3413)
        return darwin_exception_ports_set(memory, args[0], local, capacity, id);
    if (destination == DARWIN_TASK_SELF && (id == 3414 || id == 3415))
        return darwin_exception_ports_get(memory, args[0], local, sent, capacity, id);
    if (destination == DARWIN_TASK_SELF && id == 3418)
        return darwin_semaphore_create(task, memory, state, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 3419)
        return darwin_semaphore_destroy(memory, state, args[0], local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && (id == 3457 || id == 3458))
        return darwin_task_identity_token_rpc(task, NULL, args[0], local, id, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 4811)
        return darwin_memory_entry_rpc(task, darwin, send_address, receive_address, local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && id == 4813) {
        int relock = kernel_darwin_thread(task)->abi_lock_held && state->abi_lock_ready;
        if (relock) kernel_darwin_abi_unlock(task->process);
        int remap_ret = darwin_remap_rpc(task, darwin, args[0], local, sent, capacity);
        if (relock) kernel_darwin_abi_lock(task->process);
        return remap_ret;
    }
    if (destination == DARWIN_TASK_SELF && id == 4817)
        return darwin_make_entry_rpc(task, darwin, send_address, receive_address, local, sent, capacity);
    if (destination == DARWIN_TASK_SELF && darwin_is_mach_vm_rpc_id(id)) {
        if (reply && reply->kind == DARWIN_PORT_RECEIVE)
            __atomic_store_n(&state->receive_port_cache[(local >> 2) & 31u], local, __ATOMIC_RELEASE);
        int relock = kernel_darwin_thread(task)->abi_lock_held && state->abi_lock_ready;
        if (relock) kernel_darwin_abi_unlock(task->process);
        int vm_ret = darwin_mach_vm_rpc(task, send_address, receive_address, local, id, sent, capacity);
        if (relock) kernel_darwin_abi_lock(task->process);
        return vm_ret;
    }
    if (destination == DARWIN_TASK_SELF && (id == 8000 || id == 8001))
        return darwin_restartable_rpc(task, darwin, args[0], local, id, sent, capacity);
    if (destination == DARWIN_HOST_SELF && state->host_refs) {
        if (id == DARWIN_IO_MAIN_PORT) return darwin_iokit_rpc(task, darwin, NULL, args[0], local, id, sent, capacity);
        if (id == 200) return darwin_host_info_rpc(task, darwin, send_address, receive_address, local, sent, capacity);
        if (id == 204)
            return darwin_host_processor_info_rpc(task, darwin, send_address, receive_address, local, sent, capacity);
        if (id == 217)
            return darwin_calendar_rpc(task, send_address, receive_address, local, sent, capacity);
        if (id == 216 || id == 219)
            return darwin_host_statistics_rpc(memory, darwin, send_address, receive_address, local, sent, capacity, (int32_t)id);
        if (id == 202) { // host_page_size
            struct {
                DarwinMachHeader header;
                uint8_t ndr[8];
                int32_t ret;
                uint32_t page_size;
                uint32_t trailer_type, trailer_size;
            } reply = {
                .header = {.bits = 18u << 8, .size = 40, .local_port = local, .id = 302},
                .ndr = {[4] = 1}, .page_size = (uint32_t)memory->page_size, .trailer_size = 8,
            };
            if (capacity < sizeof(reply)) return DARWIN_KERN_INVALID_ARGUMENT;
            return guest_copy_out(memory, args[0], &reply, sizeof(reply)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
        }
        if (id == 206) return darwin_host_clock_rpc(memory, state, args[0], local, sent, capacity);
        if (id == 212) return darwin_host_special_port(task, args[0], local, sent, capacity);
        if (id == 225) { // host_set_atm_diagnostic_flag
            if (capacity < sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ARGUMENT;
            const DarwinMachStatusReply reply = {
                .header = {.bits = 18u << 8, .size = offsetof(DarwinMachStatusReply, trailer_type),
                           .local_port = local, .id = 325},
                .ndr = {[4] = 1}, .trailer_size = 8,
            };
            return guest_copy_out(memory, args[0], &reply, sizeof(reply)) ? DARWIN_KERN_INVALID_ADDRESS : 0;
        }
        if (id == 412) return darwin_host_special_port(task, args[0], local, sent, capacity);
        if (id == 413) return darwin_set_host_special_port(task, args[0], local, sent, capacity);
        if (id == 414) return darwin_exception_ports_set(memory, args[0], local, capacity, id);
        if (id == 415 || id == 416) return darwin_exception_ports_get(memory, args[0], local, sent, capacity, id);
        return DARWIN_KERN_NOT_SUPPORTED;
    }
    if (destination >= DARWIN_SYSTEM_CLOCK && destination <= DARWIN_CALENDAR_CLOCK &&
        state->clock_refs[destination - DARWIN_SYSTEM_CLOCK]) {
        if (id == 1000) return darwin_clock_time_rpc(memory, args[0], destination, local, sent, capacity);
        return DARWIN_KERN_NOT_SUPPORTED;
    }
    return DARWIN_MACH_SEND_INVALID_DEST;
}
