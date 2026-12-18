// Architecture-neutral, host-independent GDB/LLDB Remote Serial Protocol (RSP) server (vdebug).
// Host TCP transport is provided by host/posix/gdb_rsp_host.c or host/win32/gdb_rsp_host.c.
#include "gdb_rsp.h"
#include "core/host_rsp.h"
#include "core/host_sync.h"
#include "core/linux_errno.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    VDEBUG_MAX_BREAKPOINTS = 256,
    VDEBUG_PACKET_CAP = 8192,
};

typedef enum {
    VDEBUG_RUN = 0,
    VDEBUG_STEP_ARMED,
    VDEBUG_STEP_EXECUTED,
    VDEBUG_OVER_BP_ARMED,
    VDEBUG_OVER_BP_EXECUTED,
} VdebugMode;

_Atomic int gdb_rsp_enabled;

// A thread of the stopped process as the debugger sees it: its id, and its registers (a
// GuestContext: the stopping thread's own, or a parked thread's task->regs).
typedef struct {
    int32_t tid;
    void *ctx;
} StoppedThread;

static struct {
    // One thread talks to the debugger at a time: a thread that stops while another is stopped
    // waits here, and the debugger sees its stop after the first goes on.
    KernelMutex stop_lock;
    int stop_lock_ready;
    // A child of a fork (gdb_rsp_fork_child): the session is its parent's.
    int forked;
    _Atomic int step_active;
    _Atomic int pending_fault;
    int no_ack;
    uint64_t page_size;
    const GuestMemory *memory;
    const GdbRspArchOps *arch;
    GdbRspEngineOps ops;
    void *engine;
    // The debugger's forced access to guest memory (guarded and read-only pages), set by a build
    // with a host from gdb_rsp_remote.c; NULL in the engine unit tests, which run no debugger.
    GdbRspRemoteRead remote_read;
    GdbRspRemoteWrite remote_write;
    // The guest process the session debugs: the one whose thread stopped first.
    const struct KernelProcess *process;
    // The step, and the thread that takes it.
    VdebugMode mode;
    uint64_t step_pc;
    _Atomic int32_t step_tid;
    // While stopped: the process's threads, the stopping one first (kernel_debug_threads); the
    // one whose registers g, G, p and P read and write (Hg), and the one s steps (Hc).
    StoppedThread *threads;
    size_t thread_count, thread_capacity, selected, resumed;
    uint64_t breakpoints[VDEBUG_MAX_BREAKPOINTS];
    size_t breakpoint_count;
} g_rsp = {
    .page_size = 4096,
};

static int hex_val(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static char hex_digit(unsigned v) {
    return (char)(v < 10 ? ('0' + v) : ('a' + (v - 10)));
}

static void encode_hex_bytes(char *out, const unsigned char *data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        out[i * 2] = hex_digit((data[i] >> 4) & 0xfu);
        out[i * 2 + 1] = hex_digit(data[i] & 0xfu);
    }
    out[len * 2] = '\0';
}

static int decode_hex_bytes(const char *hex, unsigned char *out, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        int hi = hex_val(hex[i * 2]);
        int lo = hex_val(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return -1;
        out[i] = (unsigned char)((hi << 4) | lo);
    }
    return 0;
}

void gdb_rsp_encode_le64(char *out, uint64_t v) {
    unsigned char buf[8];
    for (int i = 0; i < 8; ++i) buf[i] = (unsigned char)((v >> (i * 8)) & 0xffu);
    encode_hex_bytes(out, buf, 8);
}

void gdb_rsp_encode_le32(char *out, uint32_t v) {
    unsigned char buf[4];
    for (int i = 0; i < 4; ++i) buf[i] = (unsigned char)((v >> (i * 8)) & 0xffu);
    encode_hex_bytes(out, buf, 4);
}

int gdb_rsp_decode_le64(const char *hex, uint64_t *out) {
    unsigned char buf[8];
    if (decode_hex_bytes(hex, buf, 8)) return -1;
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= ((uint64_t)buf[i]) << (i * 8);
    *out = v;
    return 0;
}

int gdb_rsp_decode_le32(const char *hex, uint32_t *out) {
    unsigned char buf[4];
    if (decode_hex_bytes(hex, buf, 4)) return -1;
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) v |= ((uint32_t)buf[i]) << (i * 8);
    *out = v;
    return 0;
}

static int send_packet(const char *payload) {
    if (!gdb_rsp_host_connected()) return -1;
    size_t len = strlen(payload);
    unsigned char sum = 0;
    for (size_t i = 0; i < len; ++i) sum = (unsigned char)(sum + (unsigned char)payload[i]);
    char hdr = '$';
    char trl[3] = {'#', hex_digit((sum >> 4) & 0xfu), hex_digit(sum & 0xfu)};
    if (gdb_rsp_host_send_all(&hdr, 1)) return -1;
    if (len && gdb_rsp_host_send_all(payload, len)) return -1;
    if (gdb_rsp_host_send_all(trl, 3)) return -1;
    return 0;
}

static int recv_packet(char *buf, size_t cap) {
    if (!gdb_rsp_host_connected()) return -1;
    unsigned char ch;
    for (;;) {
        if (gdb_rsp_host_recv_byte(&ch)) return -1;
        if (ch == 0x03) {
            buf[0] = 0x03;
            buf[1] = '\0';
            return 1;
        }
        if (ch == '$') break;
    }
    size_t len = 0;
    unsigned char sum = 0;
    for (;;) {
        if (gdb_rsp_host_recv_byte(&ch)) return -1;
        if (ch == '#') break;
        sum = (unsigned char)(sum + ch);
        if (ch == '}') {
            if (gdb_rsp_host_recv_byte(&ch)) return -1;
            sum = (unsigned char)(sum + ch);
            ch ^= 0x20u;
        }
        if (len + 1 < cap) buf[len++] = (char)ch;
    }
    buf[len] = '\0';
    unsigned char c1, c2;
    if (gdb_rsp_host_recv_byte(&c1) || gdb_rsp_host_recv_byte(&c2)) return -1;
    int h1 = hex_val((char)c1), h2 = hex_val((char)c2);
    unsigned char expected = (h1 >= 0 && h2 >= 0) ? (unsigned char)((h1 << 4) | h2) : (unsigned char)(sum ^ 1u);
    if (!g_rsp.no_ack) {
        char ack = (expected == sum) ? '+' : '-';
        if (gdb_rsp_host_send_all(&ack, 1)) return -1;
    }
    return (int)len;
}

static void invalidate_page_of(uint64_t pc) {
    if (g_rsp.ops.invalidate_locked) {
        uint64_t mask = g_rsp.page_size - 1;
        g_rsp.ops.invalidate_locked(g_rsp.engine, pc & ~mask, (size_t)g_rsp.page_size);
    }
}

int gdb_rsp_has_breakpoint(uint64_t addr) {
    for (size_t i = 0; i < g_rsp.breakpoint_count; ++i) {
        if (g_rsp.breakpoints[i] == addr) return 1;
    }
    return 0;
}

void gdb_rsp_breakpoints(const uint64_t **breakpoints, size_t *breakpoint_count) {
    if (gdb_rsp_active() && g_rsp.breakpoint_count > 0) {
        *breakpoints = g_rsp.breakpoints;
        *breakpoint_count = g_rsp.breakpoint_count;
    } else {
        *breakpoints = NULL;
        *breakpoint_count = 0;
    }
}

static int add_breakpoint(uint64_t addr) {
    if (gdb_rsp_has_breakpoint(addr)) return 0;
    if (g_rsp.breakpoint_count >= VDEBUG_MAX_BREAKPOINTS) return -1;
    g_rsp.breakpoints[g_rsp.breakpoint_count++] = addr;
    invalidate_page_of(addr);
    return 0;
}

static int remove_breakpoint(uint64_t addr) {
    for (size_t i = 0; i < g_rsp.breakpoint_count; ++i) {
        if (g_rsp.breakpoints[i] == addr) {
            g_rsp.breakpoints[i] = g_rsp.breakpoints[--g_rsp.breakpoint_count];
            invalidate_page_of(addr);
            return 0;
        }
    }
    return -1;
}

static void set_step_mode(VdebugMode mode, uint64_t pc, int32_t tid) {
    g_rsp.mode = mode;
    g_rsp.step_pc = pc;
    atomic_store_explicit(&g_rsp.step_tid, tid, memory_order_relaxed);
    atomic_store_explicit(&g_rsp.step_active, mode != VDEBUG_RUN ? 1 : 0, memory_order_release);
}

static void format_stop_reply(char *out, size_t cap, int signal_num, int is_swbreak, int32_t tid) {
    unsigned sig = (unsigned)(signal_num > 0 ? signal_num : 5);
    if (is_swbreak) {
        snprintf(out, cap, "T%02xswbreak:;thread:%x;", sig, (unsigned)tid);
    } else {
        snprintf(out, cap, "T%02xthread:%x;", sig, (unsigned)tid);
    }
}

int gdb_rsp_init(int port, const GuestMemory *memory, const GdbRspArchOps *arch, const GdbRspEngineOps *ops,
                 void *engine, uint64_t page_size, int diagnostic_fd) {
    if (port <= 0 || port > 65535 || !arch) return -1;
    if (g_rsp.forked) return -1;
    { int lrc = gdb_rsp_host_listen(port, diagnostic_fd); if (lrc) return lrc < 0 ? -1 : 1; }
    if (!g_rsp.stop_lock_ready) {
        kernel_mutex_init(&g_rsp.stop_lock);
        g_rsp.stop_lock_ready = 1;
    }
    g_rsp.no_ack = 0;
    g_rsp.memory = memory;
    g_rsp.arch = arch;
    g_rsp.ops = ops ? *ops : (GdbRspEngineOps){0};
    g_rsp.engine = engine;
    g_rsp.process = NULL;
    g_rsp.page_size = page_size ? page_size : 4096;
    set_step_mode(VDEBUG_RUN, 0, 0);
    g_rsp.breakpoint_count = 0;
    atomic_store_explicit(&g_rsp.step_active, 0, memory_order_release);
    atomic_store_explicit(&gdb_rsp_enabled, 1, memory_order_release);
    return 0;
}

static int32_t tid_of(const struct KernelTask *task) { return task ? task->tid : 1; }

// Whether `task` is one of the session's process's threads (any, before the first stop).
static int of_session(const struct KernelTask *task) {
    return !task || !g_rsp.process || task->process == g_rsp.process;
}

void gdb_rsp_set_engine(void *engine, const struct KernelTask *task) {
    if (of_session(task)) g_rsp.engine = engine;
}

void gdb_rsp_set_remote_access(GdbRspRemoteRead read, GdbRspRemoteWrite write) {
    g_rsp.remote_read = read;
    g_rsp.remote_write = write;
}

static int gdb_rsp_parse_port(const char *text) {
    if (!text) return 0;
    char *end;
    long port = strtol(text, &end, 10);
    return end != text && !*end && port > 0 && port <= 65535 ? (int)port : -1;
}

int gdb_rsp_port(void) { return g_rsp.forked ? 0 : gdb_rsp_parse_port(debug_option("gdb")); }

int gdb_rsp_fork_child(void) {
    g_rsp.forked = 1;
    if (!gdb_rsp_active()) return 0;
    // The parent's connection and socket are the parent's: this process lets go of its copies,
    // and says nothing on them.
    gdb_rsp_host_forget();
    g_rsp.breakpoint_count = 0;
    set_step_mode(VDEBUG_RUN, 0, 0);
    if (debug_option("gdb-follow-fork")) {
        // Follow the child: it serves a session of its own on a fresh 127.0.0.1 port (the kernel
        // picks it; gdb_rsp_host_listen prints it), and stops for a debugger there before its first
        // instruction. A fork copies only the calling thread, so the child is single-threaded here
        // and this touches g_rsp without the stop lock. (refactor/40-vdebug.md section 4)
        g_rsp.process = NULL; // the child's first stop adopts the child as the session's process
        g_rsp.no_ack = 0;
        g_rsp.thread_count = g_rsp.selected = g_rsp.resumed = 0;
        if (gdb_rsp_host_listen(0, 2) == 0) return 1; // the caller arms the child's entry stop
        // Could not listen: detach, so the child runs on rather than hang with no way in.
    }
    atomic_store_explicit(&gdb_rsp_enabled, 0, memory_order_release);
    return 0;
}

int gdb_rsp_step_active(void) {
    return atomic_load_explicit(&g_rsp.step_active, memory_order_acquire);
}

int gdb_rsp_slow_needed(void) {
    // The engine's slow, re-enter-every-block mode is needed only to honour a software breakpoint
    // or a single step. breakpoint_count and mode change under stop_lock while every thread is
    // frozen (all-stop), so a running thread reads them without the lock; the resume after a change
    // re-translates. An attached but idle session (no breakpoint, not stepping) needs none of it: a
    // fault still stops the guest through the host signal path, so it runs at full speed.
    return gdb_rsp_active() &&
           (g_rsp.breakpoint_count > 0 || g_rsp.mode != VDEBUG_RUN || gdb_rsp_step_active());
}

int gdb_rsp_stepping(const struct KernelTask *task) {
    return gdb_rsp_step_active() && of_session(task) &&
           atomic_load_explicit(&g_rsp.step_tid, memory_order_relaxed) == tid_of(task);
}

void gdb_rsp_translate_params(uint64_t unit, const uint64_t **breakpoints, size_t *breakpoint_count,
                              int *single_step, uint64_t *single_step_pc) {
    *breakpoints = NULL;
    *breakpoint_count = 0;
    *single_step = 0;
    *single_step_pc = 0;
    if (!gdb_rsp_active()) return;
    uint64_t mask = g_rsp.page_size - 1;
    if ((g_rsp.mode == VDEBUG_STEP_ARMED || g_rsp.mode == VDEBUG_OVER_BP_ARMED) &&
        (g_rsp.step_pc & ~mask) == unit) {
        *single_step = 1;
        *single_step_pc = g_rsp.step_pc;
        return;
    }
    if (g_rsp.breakpoint_count > 0) {
        *breakpoints = g_rsp.breakpoints;
        *breakpoint_count = g_rsp.breakpoint_count;
    }
}

int gdb_rsp_before_enter_context(void *ctx, uint64_t *pc, struct KernelTask *task) {
    if (!gdb_rsp_active() || !gdb_rsp_stepping(task)) return 0;
    if (g_rsp.mode == VDEBUG_STEP_EXECUTED) {
        uint64_t old_step_pc = g_rsp.step_pc;
        set_step_mode(VDEBUG_RUN, 0, 0);
        invalidate_page_of(old_step_pc);
        gdb_rsp_stop_context(ctx, pc, 5, 0, task);
        return 1;
    }
    if (g_rsp.mode == VDEBUG_OVER_BP_EXECUTED) {
        uint64_t old_step_pc = g_rsp.step_pc;
        set_step_mode(VDEBUG_RUN, 0, 0);
        invalidate_page_of(old_step_pc);
    }
    return 0;
}

void gdb_rsp_after_enter_locked(struct KernelTask *task) {
    if (!gdb_rsp_active() || !gdb_rsp_stepping(task)) return;
    if (g_rsp.mode == VDEBUG_STEP_ARMED) {
        g_rsp.mode = VDEBUG_STEP_EXECUTED;
    } else if (g_rsp.mode == VDEBUG_OVER_BP_ARMED) {
        g_rsp.mode = VDEBUG_OVER_BP_EXECUTED;
    }
}

// ---- The process's threads, while stopped ----------------------------------------------------------

static void add_thread(int32_t tid, void *ctx) {
    if (g_rsp.thread_count == g_rsp.thread_capacity) {
        size_t capacity = g_rsp.thread_capacity ? g_rsp.thread_capacity * 2 : 16;
        StoppedThread *threads = realloc(g_rsp.threads, capacity * sizeof(*threads));
        if (!threads) return; // the debugger does not see this one
        g_rsp.threads = threads;
        g_rsp.thread_capacity = capacity;
    }
    g_rsp.threads[g_rsp.thread_count++] = (StoppedThread){.tid = tid, .ctx = ctx};
}

// kernel_debug_threads's: the stopping thread's registers are the engine's (`stopping`).
static void add_parked(void *stopping, struct KernelTask *thread, GuestContext *regs) {
    add_thread(thread->tid, regs ? (void *)regs : stopping);
}

// The index of thread `tid` (-1: all, 0: any, as H and vCont name them: the stopping one), or -1.
static long thread_index(long tid) {
    if (tid <= 0) return 0;
    for (size_t i = 0; i < g_rsp.thread_count; ++i)
        if (g_rsp.threads[i].tid == tid) return (long)i;
    return -1;
}

static void stop_locked(void *ctx, uint64_t *pc, int signal_num, int is_swbreak, struct KernelTask *task, int32_t tid);

void gdb_rsp_stop_context(void *ctx, uint64_t *pc, int signal_num, int is_swbreak, struct KernelTask *task) {
    if (!gdb_rsp_active() || !g_rsp.arch || !of_session(task)) return;
    // All-stop: the others first, where they next reach the kernel; this thread waits meanwhile for
    // another's stop (or a snapshot) going on. Without the engine's lock, which they may need.
    int frozen = 0;
    if (task) {
        if (g_rsp.ops.unlock) g_rsp.ops.unlock(g_rsp.engine);
        int error = kernel_debug_stop_others(task, ctx);
        if (g_rsp.ops.lock) g_rsp.ops.lock(g_rsp.engine);
        if (error == -LINUX_EINTR) return; // the thread ends: another's execve or exit_group
        frozen = !error;
    }
    kernel_mutex_lock(&g_rsp.stop_lock);
    // The session may have ended while this thread waited (the debugger detached), or the
    // breakpoint it stopped at gone (the debugger removed it at another thread's stop).
    if (gdb_rsp_active() && (!is_swbreak || gdb_rsp_has_breakpoint(*pc))) {
        if (task && !g_rsp.process) g_rsp.process = task->process;
        g_rsp.thread_count = 0;
        if (frozen) kernel_debug_threads(task, add_parked, ctx);
        else add_thread(tid_of(task), ctx);
        g_rsp.selected = g_rsp.resumed = 0;
        if (g_rsp.thread_count) stop_locked(ctx, pc, signal_num, is_swbreak, task, tid_of(task));
        g_rsp.thread_count = 0;
    }
    kernel_mutex_unlock(&g_rsp.stop_lock);
    if (frozen) {
        if (g_rsp.ops.unlock) g_rsp.ops.unlock(g_rsp.engine);
        kernel_debug_resume_others(task);
        if (g_rsp.ops.lock) g_rsp.ops.lock(g_rsp.engine);
    }
}

// The debugger's s, c or vCont: every thread goes on; one, if named, takes a step. vCont's
// actions are each "s", "S sig", "c" or "C sig", for the thread after ':' or, without one, for the
// rest: a step for a thread steps it (the others continue, as GDB's all-stop asks), and a step
// without one steps the thread Hc chose (the stopping one unless it chose another). The signal of
// S and C is not delivered. The stopping thread steps over a breakpoint it stopped at.
static void resume(void *ctx, uint64_t *pc, const char *pkt) {
    long step = -1; // the index of the thread that steps
    if (pkt[0] == 's' || pkt[0] == 'S') step = (long)g_rsp.resumed;
    for (const char *action = !strncmp(pkt, "vCont;", 6) ? pkt + 5 : NULL; action && *action == ';';
         action = strchr(action + 1, ';')) {
        if (action[1] != 's' && action[1] != 'S') continue;
        const char *colon = strchr(action, ':'), *next = strchr(action + 1, ';');
        if (!colon || (next && colon > next)) step = (long)g_rsp.resumed;
        else step = thread_index(strtol(colon + 1, NULL, 16));
        break;
    }
    *pc = g_rsp.arch->get_pc(ctx);
    if (step >= 0) {
        uint64_t step_pc = g_rsp.arch->get_pc(g_rsp.threads[step].ctx);
        set_step_mode(VDEBUG_STEP_ARMED, step_pc, g_rsp.threads[step].tid);
        invalidate_page_of(step_pc);
    } else if (gdb_rsp_has_breakpoint(*pc)) {
        set_step_mode(VDEBUG_OVER_BP_ARMED, *pc, g_rsp.threads[0].tid);
        invalidate_page_of(*pc);
    } else {
        set_step_mode(VDEBUG_RUN, 0, 0);
    }
}

static void stop_locked(void *ctx, uint64_t *pc, int signal_num, int is_swbreak, struct KernelTask *task, int32_t tid) {
    if (g_rsp.mode != VDEBUG_RUN) {
        uint64_t old_step_pc = g_rsp.step_pc;
        set_step_mode(VDEBUG_RUN, 0, 0);
        invalidate_page_of(old_step_pc);
    }
    int was_connected = gdb_rsp_host_connected();
    if (!was_connected) {
        if (gdb_rsp_host_accept() < 0) return;
        g_rsp.no_ack = 0;
    }

    char pkt[VDEBUG_PACKET_CAP] = ""; // zeros past a packet: the analyzer does not see strncmp stop at its end
    char reply[VDEBUG_PACKET_CAP];

    if (was_connected) {
        format_stop_reply(reply, sizeof(reply), signal_num, is_swbreak, tid);
        if (send_packet(reply) < 0) {
            gdb_rsp_host_close_client();
            return;
        }
    }

    const GdbRspArchOps *arch = g_rsp.arch;
    for (;;) {
        int n = recv_packet(pkt, sizeof(pkt));
        if (n < 0) {
            gdb_rsp_host_close_client();
            return;
        }
        if (n == 0) {
            send_packet("");
            continue;
        }
        if (pkt[0] == '?') {
            format_stop_reply(reply, sizeof(reply), signal_num, is_swbreak, tid);
            send_packet(reply);
        } else if (!strcmp(pkt, "QStartNoAckMode")) {
            g_rsp.no_ack = 1;
            send_packet("OK");
        } else if (!strncmp(pkt, "qSupported", 10)) {
            send_packet("PacketSize=2000;QStartNoAckMode+;qXfer:features:read+;swbreak+;vContSupported+");
        } else if (!strcmp(pkt, "qHostInfo")) {
            send_packet(arch->host_info);
        } else if (!strcmp(pkt, "qProcessInfo")) {
            arch->format_process_info(reply, sizeof(reply), tid);
            send_packet(reply);
        } else if (!strncmp(pkt, "qXfer:features:read:target.xml:", 31)) {
            unsigned long off = 0, len = 0;
            if (sscanf(pkt + 31, "%lx,%lx", &off, &len) == 2 && arch->target_xml) {
                size_t total = strlen(arch->target_xml);
                if (off >= total) {
                    send_packet("l");
                } else {
                    size_t avail = total - off;
                    size_t chunk = avail < len ? avail : len;
                    if (chunk + 2 > sizeof(reply)) chunk = sizeof(reply) - 2;
                    reply[0] = (off + chunk < total) ? 'm' : 'l';
                    memcpy(reply + 1, arch->target_xml + off, chunk);
                    reply[1 + chunk] = '\0';
                    send_packet(reply);
                }
            } else {
                send_packet("E01");
            }
        } else if (!strncmp(pkt, "qRegisterInfo", 13)) {
            unsigned regno = (unsigned)strtoul(pkt + 13, NULL, 16);
            arch->format_register_info(regno, reply, sizeof(reply));
            send_packet(reply);
        } else if (!strcmp(pkt, "qC")) {
            snprintf(reply, sizeof(reply), "QC%x", (unsigned)tid);
            send_packet(reply);
        } else if (!strcmp(pkt, "qfThreadInfo")) {
            size_t used = 0;
            reply[used++] = 'm';
            for (size_t i = 0; i < g_rsp.thread_count && used + 12 < sizeof(reply); ++i)
                used += (size_t)snprintf(reply + used, sizeof(reply) - used, "%s%x", i ? "," : "",
                                         (unsigned)g_rsp.threads[i].tid);
            reply[used] = '\0';
            send_packet(reply);
        } else if (!strcmp(pkt, "qsThreadInfo")) {
            send_packet("l");
        } else if (pkt[0] == 'H' && (pkt[1] == 'g' || pkt[1] == 'c')) {
            long index = thread_index(strtol(pkt + 2, NULL, 16));
            if (index < 0) {
                send_packet("E01");
            } else {
                if (pkt[1] == 'g') g_rsp.selected = (size_t)index;
                else g_rsp.resumed = (size_t)index;
                send_packet("OK");
            }
        } else if (pkt[0] == 'T') {
            send_packet(thread_index(strtol(pkt + 1, NULL, 16)) >= 0 ? "OK" : "E01");
        } else if (!strcmp(pkt, "g")) {
            arch->read_all_regs(g_rsp.threads[g_rsp.selected].ctx, reply, sizeof(reply));
            send_packet(reply);
        } else if (pkt[0] == 'G') {
            if (arch->write_all_regs(g_rsp.threads[g_rsp.selected].ctx, pkt + 1) == 0) {
                *pc = arch->get_pc(ctx);
                send_packet("OK");
            } else {
                send_packet("E01");
            }
        } else if (pkt[0] == 'p') {
            unsigned regno = (unsigned)strtoul(pkt + 1, NULL, 16);
            if (arch->read_reg(g_rsp.threads[g_rsp.selected].ctx, regno, reply, sizeof(reply)) == 0) send_packet(reply);
            else send_packet("E01");
        } else if (pkt[0] == 'P') {
            char *eq = strchr(pkt + 1, '=');
            if (!eq) {
                send_packet("E01");
            } else {
                unsigned regno = (unsigned)strtoul(pkt + 1, NULL, 16);
                if (arch->write_reg(g_rsp.threads[g_rsp.selected].ctx, regno, eq + 1) == 0) {
                    *pc = arch->get_pc(ctx);
                    send_packet("OK");
                } else {
                    send_packet("E01");
                }
            }
        } else if (pkt[0] == 'm') {
            unsigned long long addr = 0;
            unsigned long len = 0;
            if (sscanf(pkt + 1, "%llx,%lx", &addr, &len) == 2 && g_rsp.memory) {
                if (len * 2 + 1 > sizeof(reply)) len = (sizeof(reply) - 1) / 2;
                unsigned char tmp[VDEBUG_PACKET_CAP / 2];
                if (len == 0) {
                    send_packet("");
                } else if (guest_memory_prefix(g_rsp.memory, (GuestAddress){addr}, len, GUEST_READ) == len) {
                    memcpy(tmp, guest_memory_data(g_rsp.memory, addr), len);
                    encode_hex_bytes(reply, tmp, len);
                    send_packet(reply);
                } else if (task && g_rsp.remote_read &&
                           g_rsp.remote_read(task, task->process->pid, 0, addr, tmp, len, 1) == (int64_t)len) {
                    // A guarded page (PROT_NONE) the guest may not read, which a debugger still may.
                    encode_hex_bytes(reply, tmp, len);
                    send_packet(reply);
                } else {
                    send_packet("E01");
                }
            } else {
                send_packet("E01");
            }
        } else if (pkt[0] == 'M') {
            unsigned long long addr = 0;
            unsigned long len = 0;
            char *colon = strchr(pkt + 1, ':');
            if (colon && sscanf(pkt + 1, "%llx,%lx", &addr, &len) == 2 && g_rsp.memory &&
                len <= VDEBUG_PACKET_CAP / 2 && strlen(colon + 1) >= len * 2) {
                unsigned char tmp[VDEBUG_PACKET_CAP / 2];
                // A debugger may poke any mapped page, read-only ones included (set a variable,
                // patch data, plant a breakpoint in code): write through the same FOLL_FORCE path
                // ptrace's POKETEXT uses, which gives the copy the access with the worker's
                // mprotect(2) and puts the protection back. A raw store would fault on a read-only
                // guest page (KUSER_SHARED_DATA, a module's .text). The host registers the access
                // (gdb_rsp_remote.c); without one the poke of such a page fails.
                int64_t done = -1;
                if (decode_hex_bytes(colon + 1, tmp, len) == 0 && task && g_rsp.remote_write)
                    done = g_rsp.remote_write(task, task->process->pid, 0, addr, tmp, len, 1);
                if (done == (int64_t)len) {
                    if (g_rsp.ops.invalidate_locked && len > 0) g_rsp.ops.invalidate_locked(g_rsp.engine, addr, len);
                    send_packet("OK");
                } else {
                    send_packet("E01");
                }
            } else {
                send_packet("E01");
            }
        } else if (pkt[0] == 'Z' && pkt[1] == '0' && pkt[2] == ',') {
            unsigned long long addr = 0;
            unsigned long kind = 0;
            if (sscanf(pkt + 3, "%llx,%lx", &addr, &kind) >= 1) {
                (void)kind;
                send_packet(add_breakpoint(addr) == 0 ? "OK" : "E01");
            } else {
                send_packet("E01");
            }
        } else if (pkt[0] == 'z' && pkt[1] == '0' && pkt[2] == ',') {
            unsigned long long addr = 0;
            unsigned long kind = 0;
            if (sscanf(pkt + 3, "%llx,%lx", &addr, &kind) >= 1) {
                (void)kind;
                send_packet(remove_breakpoint(addr) == 0 ? "OK" : "E01");
            } else {
                send_packet("E01");
            }
        } else if (!strcmp(pkt, "vCont?")) {
            send_packet("vCont;c;C;s;S");
        } else if (pkt[0] == 's' || pkt[0] == 'c' || pkt[0] == 'C' || pkt[0] == 'S' || !strncmp(pkt, "vCont;", 6)) {
            resume(ctx, pc, pkt);
            return;
        } else if (pkt[0] == 'D') {
            send_packet("OK");
            gdb_rsp_host_close_client();
            while (g_rsp.breakpoint_count > 0) remove_breakpoint(g_rsp.breakpoints[0]);
            set_step_mode(VDEBUG_RUN, 0, 0);
            atomic_store_explicit(&gdb_rsp_enabled, 0, memory_order_release);
            return;
        } else if (pkt[0] == 'k') {
            (void)send_packet("X09");
            gdb_rsp_host_kill();
        } else {
            send_packet("");
        }
    }
}

void gdb_rsp_on_exit(const struct KernelProcess *process, int status) {
    if (!gdb_rsp_active() || (process && g_rsp.process && process != g_rsp.process)) return;
    kernel_mutex_lock(&g_rsp.stop_lock);
    if (gdb_rsp_host_connected()) {
        char reply[16];
        // Linux's wait status: W and the exit code, or X and the signal that ended it.
        if ((status & 0x7f) == 0) snprintf(reply, sizeof(reply), "W%02x", (unsigned)((status >> 8) & 0xff));
        else snprintf(reply, sizeof(reply), "X%02x", (unsigned)(status & 0x7f));
        (void)send_packet(reply);
        gdb_rsp_host_close_client();
    }
    kernel_mutex_unlock(&g_rsp.stop_lock);
}

void gdb_rsp_arm_fault(int linux_sig) {
    atomic_store_explicit(&g_rsp.pending_fault, linux_sig, memory_order_release);
}

int gdb_rsp_take_fault(void) {
    return atomic_exchange_explicit(&g_rsp.pending_fault, 0, memory_order_acq_rel);
}
