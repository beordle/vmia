// The macOS AArch64 worker: `vmia` (host/darwin/launch.c) started as a worker of an instance, in the
// App Sandbox (its copy in ELFRuntimeWorker.app). One guest process, or, with guest windows
// (--debug window), that one and the guest processes its forks and vfork children's execve make,
// all in this host process (refactor/22-single-process.md, section 15). Every guest instruction
// runs through the shadow engine (engine/shadow/aarch64.c, hosted by fixed_native.c, with the
// translator in arch/aarch64/); the kernel layer is darwin_guest.c over core/. What it shares with
// the iOS worker is host/darwin/aarch64_guest.h; what is its own is that a supervisor started it
// (process.h), with its start record (worker_start.h).
#include "../host/darwin/aarch64_guest.h"
#include "../host/darwin/darwin_guest.h"
#include "../host/darwin/guest_primitives.h"
#include "../host/darwin/audio_aq.h"
#include "display/gui_darwin.h"
#include "../host/darwin/fixed_native.h"
#include "../host/darwin/gles_cgl.h"
#include "../host/darwin/hv_aarch64.h"
#include "host/posix/pty_bridge.h"
#include "host/posix/snapshot_session.h"
#include "../host/darwin/checkpoint_channel.h"
#include "../host/darwin/instance.h"
#include "../host/darwin/process.h"
#include "../host/darwin/rootfs.h"
#include "../host/darwin/window_memory.h"
#include "../host/darwin/worker_start.h"
#include "../abi/guest_abi.h"
#include "../engine/shadow/gdb_rsp.h"
#include "core/audio/dsp.h"
#include "core/gpu/virtgpu.h"
#include "core/instance/instance.h"
#include "core/instance/launch.h"
#include "core/instance/window_setting.h"
#include "core/util/debug_options.h"
#include "engine/shadow/aarch64.h"
#include "core/task/cred.h"
#include "core/task/inprocess.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_exec.h"
#include "core/task/sys_process.h"
#include "host/posix/errno_map.h"
#include "worker/native_wasm.h"

#include <errno.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

typedef struct {
    int snapshots_enabled;
} DarwinWasmSnapCtx;

static int darwin_wasm_should_snapshot(void *ctx) {
    DarwinWasmSnapCtx *sc = (DarwinWasmSnapCtx *)ctx;
    if (!sc || !sc->snapshots_enabled) return 0;
    char action = 0;
    ssize_t n;
    do {
        n = recv(WORKER_CHECKPOINT_CONTROL_FD, &action, 1, MSG_DONTWAIT);
    } while (n < 0 && errno == EINTR);
    return n == 1 && (action == CHECKPOINT_SAVE || action == CHECKPOINT_SAVE_SAME_CPU);
}

static int darwin_wasm_on_snapshot(const uint8_t *snap_bytes, size_t snap_len, void *ctx) {
    (void)ctx;
    const uint8_t *p = snap_bytes;
    size_t rem = snap_len;
    int err = 0;
    while (rem > 0 && !err) {
        size_t chunk = rem > (1u << 20) ? (1u << 20) : rem;
        uint32_t count = (uint32_t)chunk;
        err = checkpoint_channel_send(WORKER_CHECKPOINT_FD, &count, sizeof(count));
        if (!err) err = checkpoint_channel_send(WORKER_CHECKPOINT_FD, p, chunk);
        p += chunk;
        rem -= chunk;
    }
    uint32_t end = 0;
    int32_t status = -1;
    if (!err) err = checkpoint_channel_send(WORKER_CHECKPOINT_FD, &end, sizeof(end));
    if (!err) err = checkpoint_channel_read(WORKER_CHECKPOINT_FD, &status, sizeof(status));
    if (err || status) return 0;
    const char ready = CHECKPOINT_READY;
    ssize_t n;
    do {
        n = send(WORKER_CHECKPOINT_CONTROL_FD, &ready, 1, MSG_NOSIGNAL);
    } while (n < 0 && errno == EINTR);
    if (n != 1) return 0;
    char reply = 0;
    do {
        n = read(WORKER_CHECKPOINT_CONTROL_FD, &reply, 1);
    } while ((n < 0 && errno == EINTR) ||
             (n == 1 && (reply == CHECKPOINT_SAVE || reply == CHECKPOINT_SAVE_SAME_CPU)));
    return n == 1 && reply == CHECKPOINT_COMMIT;
}

static void darwin_wasm_refuse_snapshot(const char *why, void *ctx) {
    (void)ctx;
    const uint32_t cancel = CHECKPOINT_STREAM_CANCEL;
    uint32_t length = (uint32_t)strnlen(why, CHECKPOINT_REASON_MAX);
    if (!checkpoint_channel_send(WORKER_CHECKPOINT_FD, &cancel, sizeof(cancel)) &&
        !checkpoint_channel_send(WORKER_CHECKPOINT_FD, &length, sizeof(length)))
        (void)checkpoint_channel_send(WORKER_CHECKPOINT_FD, why, length);
}

static int darwin_wasm_read_restore_fd(int fd, uint8_t **out_buf, size_t *out_len) {
    size_t cap = 65536, len = 0;
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf) return -1;
    if (lseek(fd, 0, SEEK_SET) < 0) {
        free(buf);
        return -1;
    }
    for (;;) {
        if (len == cap) {
            if (cap >= (size_t)256u * 1024u * 1024u) {
                free(buf);
                return -1;
            }
            cap *= 2u;
            uint8_t *nb = (uint8_t *)realloc(buf, cap);
            if (!nb) {
                free(buf);
                return -1;
            }
            buf = nb;
        }
        ssize_t n = read(fd, buf + len, cap - len);
        if (n < 0) {
            if (errno == EINTR) continue;
            free(buf);
            return -1;
        }
        if (n == 0) break;
        len += (size_t)n;
    }
    *out_buf = buf;
    *out_len = len;
    return 0;
}

static void *darwin_wasm_alloc_exec(size_t bytes, void *ctx) {
    (void)ctx;
    void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
static void darwin_wasm_begin_write(void *buf, size_t bytes, void *ctx) {
    (void)buf;
    (void)bytes;
    (void)ctx;
    pthread_jit_write_protect_np(0);
}
static void darwin_wasm_end_write(void *buf, size_t code_bytes, size_t alloc_bytes, void *ctx) {
    (void)alloc_bytes;
    (void)ctx;
    pthread_jit_write_protect_np(1);
    if (code_bytes > 0) sys_icache_invalidate(buf, code_bytes);
}
static void darwin_wasm_free_exec(void *buf, size_t bytes, void *ctx) {
    (void)ctx;
    munmap(buf, bytes);
}
static int darwin_wasm_compile_a64(const WasmJitModule *mod, void *buf, size_t cap_bytes, WasmJitCompiled *out) {
    return wasm_jit_compile_a64(mod, (uint32_t *)buf, cap_bytes / 4u, out);
}
static const NativeWasmExecOps darwin_a64_wasm_ops = {
    .alloc_exec = darwin_wasm_alloc_exec,
    .begin_write = darwin_wasm_begin_write,
    .end_write = darwin_wasm_end_write,
    .free_exec = darwin_wasm_free_exec,
    .compile = darwin_wasm_compile_a64,
    .should_snapshot = darwin_wasm_should_snapshot,
    .on_snapshot = darwin_wasm_on_snapshot,
    .refuse_snapshot = darwin_wasm_refuse_snapshot,
};

static DarwinGuestThread main_thread;

static struct {
    DarwinGuestSpace space; // the first guest process's address space and its memory (window_memory.h)
    int broker; // the instance's channel (process.h)
    int trace;
    int diagnostic_fd;
    // Guest processes in this host process (start_inprocess).
    KernelInprocess inprocess;
    GuestAbi subpage_abi;
    DarwinGuestEngine subpage_engine;
} execution;

static int report(const char *what) {
    fprintf(stderr, "vmia: %s\n", what);
    return 125;
}

// The debugging switches (core/util/debug_options.h): the engine's, its host's and the guest
// window's (core/instance/window_setting.h).
const DebugOptionInfo *const instance_debug_options[] = {
    aarch64_shadow_debug_options, gdb_rsp_debug_options, fixed_native_debug_options, guest_primitives_debug_options,
    hv_aarch64_debug_options,
    snapshot_session_debug_options, window_debug_options, darwin_gui_debug_options, NULL,
};
static const char *const sandboxes[] = {"app-sandbox", "none", NULL};
// An x86-64 guest goes to the x86-64 vmia beside this one (host/darwin/launch.c, hand_over).
const RunHost instance_host = {.platform = "linux/arm64", .handoff_platform = "linux/amd64", .sandboxes = sandboxes,
                               .empty_root = true, .pack_root = true,
                               .serial = true, .names = true, .detach = true, .exec = true, .snapshot = true,
                               .publish = true, .gui = true, .gui_host = true, .gpu = true, .audio = true};

// Where the process's memory is (host/darwin/window_memory.h). A guest window, an experiment
// (refactor/22-single-process.md, sections 13 and 14), used by default for fresh HV guests: the process's memory in one
// (arch/window.h), as a host process that holds several guest processes keeps each; a linear one of
// 4 GiB holds every access the guest makes (AARCH64_WINDOW_LINEAR_4G). Without one, the process
// and its program decide as it is installed (darwin_space_fit): a position-independent program of a
// process that can be snapshotted (`snapshots`) goes in the checkpoint reservation, any other in the
// host's own memory. A restore goes in the reservation. A window is snapshotted as the reservation is: a snapshot records
// guest addresses, and restores in either where its mappings fit. NULL, or why the memory is not.
static const char *start_memory(DarwinGuestSpace *space, const WindowSetting *window, int restoring, int snapshots) {
    if (debug_option("aarch64-4k")) {
        if (!hv_aarch64_selected()) return "--debug aarch64-4k requires --engine hv";
        if (restoring) return "restoring a 4 KiB HV guest is not supported";
        if (window->kind != WINDOW_SETTING_NONE) return "--debug aarch64-4k selects its own guest window";
        int error = darwin_space_init_subpages(space);
        if (error) return "cannot create the 4 KiB guest address space";
        return NULL;
    }
    size_t page = guest_abi_aarch64.page_size;
    int error;
    switch (window->kind) {
    case WINDOW_SETTING_LINEAR: error = darwin_space_init_linear(space, page, window->bytes); break;
    case WINDOW_SETTING_CHUNKED: error = darwin_space_init_chunked(space, page, window->shift, window->bytes); break;
    default:
        // HV forks inside one host process. Fixed-address ELF images cannot
        // keep the checkpoint reservation and a direct host layout cannot be
        // cloned. Give fresh HV guests a sparse window with an 8 GiB arena.
        if (!restoring && hv_aarch64_selected()) {
            error = darwin_space_init_chunked(space, page, WINDOW_SETTING_DEFAULT_SHIFT, UINT64_C(8) << 30);
            break;
        }
        if (restoring) {
            if (darwin_space_init_reserved(space, page)) return "cannot reserve the snapshot's guest memory";
            space->snapshots = 1;
            return NULL;
        }
        darwin_space_init(space, page);
        space->snapshots = snapshots;
        return NULL;
    }
    space->snapshots = snapshots;
    return error ? "cannot reserve the guest window" : NULL;
}

// ---- Guest processes in this host process (refactor/22-single-process.md, section 15) ----------
//
// With a guest window, a fork makes the child in this host process (aarch64_guest_start_inprocess).
// window-fork=host keeps the host's fork, for a comparison. A restored process forks as a host
// process does (a snapshot holds one guest process, and no other of this host process).

// Whether forks stay in this host process: with a guest window, unless window-fork=host.
static int inprocess_wanted(const DarwinGuestSpace *space, const WindowSetting *window) {
    return darwin_space_window(space) && !window->fork_host;
}

static void say_ready(const void *start) { worker_start_ready(start); }

int darwin_worker_main(const WorkerStart *start) {
    hv_aarch64_set_engine(start->engine);
    const char *page_error = guest_abi_check_host_page(&guest_abi_aarch64, (size_t)getpagesize());
    if (page_error) return report(page_error);
    // Every process is one of an instance (host/darwin/instance.c), whose supervisor started it.
    if (fcntl(WORKER_BROKER_FD, F_GETFD) < 0 || fcntl(WORKER_LIFETIME_FD, F_GETFD) < 0)
        return report("worker requires its instance");
    execution.broker = WORKER_BROKER_FD;
    int restoring = start->restore;
    int wasm_restoring = 0;
    // The first process of an instance with a name can be snapshotted: it has the gate and the
    // stream (snapshot_gate.h).
    int snapshots = fcntl(WORKER_CHECKPOINT_FD, F_GETFD) >= 0 && fcntl(WORKER_CHECKPOINT_CONTROL_FD, F_GETFD) >= 0;
    if (restoring && !start->restore_url && fcntl(WORKER_RESTORE_FD, F_GETFD) < 0)
        return report("a restore needs its snapshot");
    if (restoring && !start->restore_url) {
        uint8_t magic[8];
        if (pread(WORKER_RESTORE_FD, magic, sizeof(magic), 0) == (ssize_t)sizeof(magic) &&
            wasm_jit_snapshot_is_magic(magic, sizeof(magic))) {
            wasm_restoring = 1;
            // Portable VMIAWASM snapshots carry linear memory only; let darwin_guest_init mount
            // rootfs and install standard streams 0/1/2 just like a fresh run.
            restoring = 0;
        }
    }
    if (start->insn_policy) return report("this worker takes no instruction policy yet");
    // A restored process is shown the CPU its snapshot recorded.
    if (!restoring) {
        const char *cpu_error = fixed_native_choose_cpu(start->cpu);
        if (cpu_error) return report(cpu_error);
    }
    // The switches are set once, here, before any other thread runs; vmia checked them already.
    if (debug_options_set(start->debug.items, start->debug.count, instance_debug_options))
        return report("--debug: a switch this worker does not have");
    linux_trace_set_mask(linux_trace_parse(start->trace));
    static DarwinGuestSettings settings = {.streams = {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO}};
    settings.mach = &darwin_guest_primitives;
    settings.egress = start->egress;
    settings.dns = start->dns;
    settings.remap = start->remap;
    settings.root_url = start->root_url;
    settings.publish = start->publish.items;
    settings.publish_count = start->publish.count;
    settings.gui_host = start->gui && !strcmp(start->gui, "host");
    darwin_guest_set_settings(&settings);
    WindowSetting window;
    const char *memory_error = window_setting_from_debug(&window);
    if (!memory_error) memory_error = start_memory(&execution.space, &window, restoring, snapshots);
    if (memory_error) return report(memory_error);
    // The instance's identity (refactor/15-credentials.md), which its process table keeps.
    if (kernel_identity_setup(start->user, start->allow_setuid ? "1" : NULL))
        return report("--user is not UID or UID:GID");
    execution.trace = debug_option("shadow-trace") != NULL;
    execution.diagnostic_fd = STDERR_FILENO;
    if (execution.trace || debug_option("shadow-stats") || debug_option("darwin-diag-stderr") ||
        getenv("ELFRUN_TRACE_PROC") || getenv("ELFRUN_OSLOG_STDERR")) {
        // Guest dup2 and close may replace standard error after a fork.
        int fd = fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, WORKER_FIRST_FREE_FD);
        if (fd >= 0) execution.diagnostic_fd = fd;
    }
    // The process's first thread, before any other runs; fixed_native_run carries it on.
    main_thread = (DarwinGuestThread){.task = {.process = darwin_guest_process()}, .tid = (int32_t)getpid()};
    darwin_guest_thread_attach(&main_thread, pthread_self());
    darwin_guest_thread_enter(&main_thread);
    aarch64_guest_set_diagnostics(execution.diagnostic_fd, execution.trace);
    const DarwinGuestEngine *guest_engine = hv_aarch64_selected() ? &hv_aarch64_guest_engine : &aarch64_guest_engine;
    if (execution.space.kind == DARWIN_SPACE_SUBPAGES) {
        execution.subpage_abi = guest_abi_aarch64;
        execution.subpage_abi.page_size = execution.space.memory.page_size;
        execution.subpage_engine = *guest_engine;
        execution.subpage_engine.abi = &execution.subpage_abi;
        guest_engine = &execution.subpage_engine;
    }
    if (darwin_guest_init(&execution.space.memory, &execution.space, execution.broker, guest_engine,
                          restoring))
        return report("cannot initialize guest descriptors");
    if (execution.space.kind == DARWIN_SPACE_SUBPAGES) {
        snapshots = 0;
        darwin_space_randomize(&execution.space, darwin_guest_process()->instance);
    }
    int boot_darwin = getenv("ELFRUN_DARWIN_INIT") != NULL;
    if (!restoring) {
        KernelProcess *process = darwin_guest_process();
        KernelProcessTable *table = kernel_cred_table(process);
        if (!boot_darwin && table && table->records &&
            (table->records->flags & KERNEL_PID_TABLE_DARWIN_BOOT) && !table->records->darwin_init)
            boot_darwin = 1;
        if (!table || (boot_darwin ? kernel_ptable_darwin_start_init(table, process->pid)
                                   : kernel_ptable_darwin_join_init(table, process->pid)))
            return report("cannot enter the Darwin boot PID namespace");
        // Host GUI services register clients in the calling worker's own login session.
        if (settings.gui_host && !boot_darwin && !kernel_ptable_darwin_external_root(table))
            kernel_darwin_initial_session(&main_thread.task, darwin_guest_display_session());
    }
    if (start->tty && !restoring) {
        int in_dup = fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, 3);
        int out_dup = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3);
        GuestFdTable *table = darwin_guest_process()->files->table;
        for (int fd = 0; fd < 3; ++fd) guest_fd_close(table, fd);
        if (in_dup < 0 || out_dup < 0 ||
            posix_pty_bridge_start(&main_thread.task, table, in_dup, out_dup, -1, start->tty_cols, start->tty_rows))
            return report("cannot allocate the exec pseudo-terminal");
    }
    if (start->gpu != RUN_GPU_OFF && !boot_darwin) {
        char why[160] = "cannot initialize GPU";
        DarwinGles *gles = darwin_gles_start(why, sizeof(why));
        if (!gles) {
            if (start->gpu == RUN_GPU_ON) return report(why);
        } else {
            darwin_guest_process()->instance->gpu = kernel_gpu_new(darwin_gles_gpu(gles));
            if (!darwin_guest_process()->instance->gpu && start->gpu == RUN_GPU_ON)
                return report("cannot initialize virtio-gpu");
        }
    }
    if (start->audio) {
        char why[160] = "cannot initialize audio";
        DarwinAudio *audio = darwin_audio_start(why, sizeof(why));
        if (!audio) {
            if (!boot_darwin) return report(why);
        } else {
            darwin_guest_process()->instance->audio = kernel_audio_new(darwin_audio_host(audio));
            if (!darwin_guest_process()->instance->audio && !boot_darwin)
                return report("cannot initialize /dev/dsp");
        }
    }
    if (start->gui && !settings.gui_host) {
        char why[160] = "cannot initialize display";
        if (!darwin_gui_start(start->gui, darwin_guest_process()->instance, darwin_guest_process()->files,
                              debug_option("wayland") != NULL, why, sizeof(why)))
            return report(why);
    }
    if (hv_aarch64_selected())
        hv_aarch64_start_inprocess(&execution.inprocess);
    else if (!restoring && inprocess_wanted(&execution.space, &window))
        aarch64_guest_start_inprocess(&execution.inprocess);
    if (wasm_restoring) {
        uint8_t *sbuf = NULL;
        size_t slen = 0;
        if (darwin_wasm_read_restore_fd(WORKER_RESTORE_FD, &sbuf, &slen) != 0)
            return report("cannot read VMIAWASM snapshot");
        WasmJitSnapshot snap;
        int dec_rc = wasm_jit_snapshot_decode(sbuf, slen, &snap);
        free(sbuf);
        if (dec_rc != 0) return report("invalid VMIAWASM snapshot");
        if (start->cwd && darwin_guest_chdir(start->cwd)) {
            wasm_jit_snapshot_destroy(&snap);
            return report("-w is not a directory of the guest");
        }
        worker_start_ready(start);
        DarwinWasmSnapCtx snap_ctx = {.snapshots_enabled = snapshots};
        char wasm_err[256] = {0};
        int status = native_wasm_run_task(&main_thread.task, NULL, 0, &darwin_a64_wasm_ops, &snap_ctx, &snap,
                                          wasm_err, sizeof(wasm_err));
        wasm_jit_snapshot_destroy(&snap);
        if (status == 125 && wasm_err[0]) return report(wasm_err);
        return status;
    }
    if (restoring) {
        if (hv_aarch64_selected())
            return hv_aarch64_restore(&execution.space, execution.diagnostic_fd, execution.trace, WORKER_RESTORE_FD,
                                      snapshots, say_ready, start);
        return fixed_native_restore(&execution.space, execution.diagnostic_fd, execution.trace, WORKER_RESTORE_FD,
                                    snapshots, say_ready, start);
    }
    if (start->cwd && darwin_guest_chdir(start->cwd)) return report("-w is not a directory of the guest");
    // Native WebAssembly guest path (\0asm magic -> engine/wasm_jit AArch64 baseline JIT + core/ syscalls).
    if (start->argv.count > 0) {
        KernelExec wasm_probe;
        if (kernel_exec_search(darwin_guest_process()->files, start->argv.items[0], start->argv.count,
                               (char *const *)start->argv.items, boot_darwin ? 0 : start->env.count,
                               (char *const *)start->env.items, &wasm_probe) == 0) {
            int is_wasm = native_wasm_is_magic(wasm_probe.contents.data, wasm_probe.contents.size);
            if (is_wasm) {
                kernel_process_show(darwin_guest_process(), &wasm_probe);
                worker_start_ready(start);
                DarwinWasmSnapCtx snap_ctx = {.snapshots_enabled = snapshots};
                char wasm_err[256] = {0};
                int status = native_wasm_run_task(&main_thread.task, wasm_probe.contents.data,
                                                  wasm_probe.contents.size, &darwin_a64_wasm_ops, &snap_ctx, NULL,
                                                  wasm_err, sizeof(wasm_err));
                kernel_exec_release(&wasm_probe);
                if (status == 125 && wasm_err[0]) return report(wasm_err);
                return status;
            }
            kernel_exec_release(&wasm_probe);
        }
    }
    GuestAddress sp, entry;
    char message[256];
    const char *error = aarch64_guest_first_program(&execution.space, start->argv.count, (char *const *)start->argv.items,
                                                    boot_darwin ? 0 : start->env.count, (char *const *)start->env.items,
                                                    &sp, &entry, message, sizeof(message));
    if (error) return report(error);
    worker_start_ready(start);
    if (hv_aarch64_selected())
        return hv_aarch64_run(&execution.space, sp, entry, start->cpu, execution.diagnostic_fd, execution.trace,
                              snapshots);
    return fixed_native_run(&execution.space, sp, entry, execution.diagnostic_fd, execution.trace, snapshots);
}
