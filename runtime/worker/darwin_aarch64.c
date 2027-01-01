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
#include "../host/darwin/instance.h"
#include "../host/darwin/process.h"
#include "../host/darwin/rootfs.h"
#include "../host/darwin/window_memory.h"
#include "../host/darwin/worker_start.h"
#include "../abi/guest_abi.h"
#include "arch/ir/emit_aarch64.h"
#include "worker/cross_x86_64_elf.h"
#include "worker/darwin_cross_engine.h"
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
#include "core/task/sys_signal.h"
#include "host/posix/errno_map.h"
#include "host/darwin/snapshot_gate.h"
#include "wasm32_guest.h"
#include "personality/darwin/ptable.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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

static const DebugOptionInfo wasm32_debug_options[] = {
    {"wasm-snap-out", "PATH", "write a VMIAWASM v3 snapshot of a native wasm32 guest to PATH"},
    {"wasm-snap-after", "N", "capture native wasm32 snapshot after N stdout writes"},
    {"wasm-interp", NULL, "force interpreter for native wasm32 guests (disable JIT)"},
    {NULL, NULL, NULL},
};

// The debugging switches (core/util/debug_options.h): the engine's, its host's and the guest
// window's (core/instance/window_setting.h).
const DebugOptionInfo *const instance_debug_options[] = {
    aarch64_shadow_debug_options, gdb_rsp_debug_options, fixed_native_debug_options, guest_primitives_debug_options,
    hv_aarch64_debug_options, wasm32_debug_options,
    snapshot_session_debug_options, window_debug_options, darwin_gui_debug_options, NULL,
};
static const char *const sandboxes[] = {"app-sandbox", "none", NULL};
// An x86-64 guest goes to the x86-64 vmia beside this one (host/darwin/launch.c, hand_over).
const RunHost instance_host = {.platform = "linux/arm64", .handoff_platform = "linux/amd64", .sandboxes = sandboxes,
                               .empty_root = true, .pack_root = true, .cache_policy = true,
                               .serial = true, .names = true, .detach = true, .exec = true, .snapshot = true,
                               .publish = true, .gui = true, .gui_host = true, .gui_screen = true, .gpu = true, .audio = true,
                               .boot_darwin = true};

// Where the process's memory is (host/darwin/window_memory.h). A guest window, an experiment
// (refactor/22-single-process.md, sections 13 and 14), used by default for fresh HV guests: the process's memory in one
// (arch/window.h), as a host process that holds several guest processes keeps each; a linear one of
// 4 GiB holds every access the guest makes (AARCH64_WINDOW_LINEAR_4G). Without one, the process
// and its program decide as it is installed (darwin_space_fit): a position-independent program of a
// process that can be snapshotted (`snapshots`) goes in the checkpoint reservation, any other in the
// host's own memory. A restore goes in the reservation. A window is snapshotted as the reservation is: a snapshot records
// guest addresses, and restores in either where its mappings fit. NULL, or why the memory is not.
static const char *start_memory(DarwinGuestSpace *space, const WindowSetting *window, int restoring, int snapshots,
                                int ir_jit_x86_64) {
    if (ir_jit_x86_64) {
        if (darwin_space_init_subpages(space)) return "cannot create the 4 KiB guest address space";
        const char *share_opt = debug_option("shadow-share");
        if (!(share_opt && strcmp(share_opt, "off") == 0)) {
            space->lib_hint_low = UINT64_C(0x200000000);
            space->lib_hint_high = UINT64_C(0x7000000000);
        }
        return NULL;
    }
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

typedef struct {
    DarwinGui *gui;
    DarwinGuestSpace *space;
    GuestAddress sp;
    GuestAddress entry;
    const char *cpu;
    int diagnostic_fd;
    int trace;
    int ir_jit_x86_64;
    int hv_selected;
    int snapshots;
    int exit_code;
} GuiGuestRunArgs;

static void *gui_guest_thread_main(void *arg) {
    GuiGuestRunArgs *a = arg;
    main_thread.host = pthread_self();
    darwin_guest_thread_enter(&main_thread);
    if (a->ir_jit_x86_64)
        a->exit_code = cross_x86_64_darwin_run(a->space, a->sp, a->entry, a->cpu,
                                               a->diagnostic_fd, a->trace);
    else if (a->hv_selected)
        a->exit_code = hv_aarch64_run(a->space, a->sp, a->entry, a->cpu,
                                      a->diagnostic_fd, a->trace, a->snapshots);
    else
        a->exit_code = fixed_native_run(a->space, a->sp, a->entry,
                                        a->diagnostic_fd, a->trace, a->snapshots);
    darwin_gui_quit_main_loop(a->gui);
    return NULL;
}

int darwin_worker_main(const WorkerStart *start) {
    hv_aarch64_set_engine(start->engine);
    const char *page_error = guest_abi_check_host_page(&guest_abi_aarch64, (size_t)getpagesize());
    if (page_error) return report(page_error);
    // Every process is one of an instance (host/darwin/instance.c), whose supervisor started it.
    if (fcntl(WORKER_BROKER_FD, F_GETFD) < 0 || fcntl(WORKER_LIFETIME_FD, F_GETFD) < 0)
        return report("worker requires its instance");
    execution.broker = WORKER_BROKER_FD;
    int restoring = start->restore;
    int restoring_wasm = 0;
    if (restoring && fcntl(WORKER_RESTORE_FD, F_GETFD) >= 0) {
        uint8_t whead[8] = {0};
        if (pread(WORKER_RESTORE_FD, whead, sizeof(whead), 0) == 8 && wasm32_is_snapshot_magic(whead, 8)) {
            restoring_wasm = 1;
        }
    }
    // The first process of an instance with a name can be snapshotted: it has the gate and the
    // stream (snapshot_gate.h).
    int snapshots = fcntl(WORKER_CHECKPOINT_FD, F_GETFD) >= 0 && fcntl(WORKER_CHECKPOINT_CONTROL_FD, F_GETFD) >= 0;
    if (restoring && !start->restore_url && fcntl(WORKER_RESTORE_FD, F_GETFD) < 0)
        return report("a restore needs its snapshot");
    if (start->insn_policy) return report("this worker takes no instruction policy yet");
    // A restored process is shown the CPU its snapshot recorded.
    int ir_jit_x86_64 = !restoring && start->engine && strcmp(start->engine, "ir-jit") == 0;
    if (!restoring) {
        const char *cpu_error = ir_jit_x86_64 ? cross_x86_64_darwin_choose_cpu(start->cpu)
                                              : fixed_native_choose_cpu(start->cpu);
        if (cpu_error) return report(cpu_error);
    }
    // The switches are set once, here, before any other thread runs; vmia checked them already.
    if (debug_options_set(start->debug.items, start->debug.count, instance_debug_options))
        return report("--debug: a switch this worker does not have");
    if (ir_jit_x86_64)
        cross_x86_64_darwin_take_cache_fds(WORKER_CACHE_READ_FD, WORKER_CACHE_WRITE_FD);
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
    if (!memory_error) memory_error = start_memory(&execution.space, &window, restoring, snapshots, ir_jit_x86_64);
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
    if (ir_jit_x86_64) {
        execution.subpage_abi = guest_abi_x86_64;
        if (execution.space.kind == DARWIN_SPACE_SUBPAGES)
            execution.subpage_abi.page_size = execution.space.memory.page_size;
        execution.subpage_engine = cross_x86_64_darwin_guest_engine;
        execution.subpage_engine.abi = &execution.subpage_abi;
        guest_engine = &execution.subpage_engine;
    } else if (execution.space.kind == DARWIN_SPACE_SUBPAGES) {
        execution.subpage_abi = guest_abi_aarch64;
        execution.subpage_abi.page_size = execution.space.memory.page_size;
        execution.subpage_engine = *guest_engine;
        execution.subpage_engine.abi = &execution.subpage_abi;
        guest_engine = &execution.subpage_engine;
    }
    if (darwin_guest_init(&execution.space.memory, &execution.space, execution.broker, guest_engine,
                          restoring && !restoring_wasm))
        return report("cannot initialize guest descriptors");
    darwin_guest_set_wasm32_runner(wasm32_guest_run);
    static const DarwinWasm32SnapshotHooks wasm32_snap_hooks = {
        .is_active = wasm32_guest_is_active,
        .take = wasm32_guest_take_snapshot,
        .resume = wasm32_guest_resume_snapshot,
    };
    darwin_snapshot_gate_set_wasm32_hooks(&wasm32_snap_hooks);
    if (ir_jit_x86_64 && darwin_guest_cpu()) {
        darwin_guest_show_cpu(darwin_guest_cpu());
        (void)kernel_signal_set_cpu(darwin_guest_process(), darwin_guest_cpu());
    }
    if (execution.space.kind == DARWIN_SPACE_SUBPAGES) {
        snapshots = 0;
        if (!ir_jit_x86_64)
            darwin_space_randomize(&execution.space, darwin_guest_process()->instance);
    }
    int boot_darwin = start->boot_darwin || getenv("ELFRUN_DARWIN_INIT") != NULL;
    if (!restoring) {
        KernelProcess *process = darwin_guest_process();
        KernelProcessTable *table = kernel_cred_table(process);
        if (!boot_darwin && table && table->records &&
            (table->records->flags & KERNEL_PID_TABLE_DARWIN_BOOT) && !kernel_ptable_darwin_area(table->records)->init)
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
        DarwinGles *gles = start->gpu == RUN_GPU_ON ? darwin_gles_start(why, sizeof(why)) : darwin_gles_start_lazy();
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
    DarwinGui *gui = NULL;
    if (start->gui && !settings.gui_host) {
        char why[160] = "cannot initialize display";
        gui = darwin_gui_start(start->gui, darwin_guest_process()->instance, darwin_guest_process()->files,
                               debug_option("wayland") != NULL, why, sizeof(why));
        if (!gui) return report(why);
    }
    // An ARM program's engine, after an AArch64 one or from the start (refactor/58-aarch32.md, section 8).
    if (!ir_jit_x86_64 && !hv_aarch64_selected()) fixed_native_set_successor(&darwin_cross_successor);
    if (ir_jit_x86_64)
        cross_x86_64_darwin_start_inprocess(&execution.inprocess);
    else if (hv_aarch64_selected())
        hv_aarch64_start_inprocess(&execution.inprocess);
    else if (!restoring && inprocess_wanted(&execution.space, &window))
        aarch64_guest_start_inprocess(&execution.inprocess);
    if (restoring) {
        uint8_t head[8] = {0};
        ssize_t got_head = pread(WORKER_RESTORE_FD, head, sizeof(head), 0);
        if (got_head == 8 && wasm32_is_snapshot_magic(head, 8)) {
            off_t sz = lseek(WORKER_RESTORE_FD, 0, SEEK_END);
            if (sz > 0 && lseek(WORKER_RESTORE_FD, 0, SEEK_SET) == 0) {
                uint8_t *buf = (uint8_t *)malloc((size_t)sz);
                if (!buf) return report("out of memory reading VMIAWASM snapshot");
                size_t rd = 0;
                while (rd < (size_t)sz) {
                    ssize_t n = read(WORKER_RESTORE_FD, buf + rd, (size_t)sz - rd);
                    if (n <= 0) break;
                    rd += (size_t)n;
                }
                static const DarwinSnapshotEngine wasm32_snap_engine = {.diagnostic_fd = STDERR_FILENO};
                if (snapshots && darwin_snapshot_gate_start(&wasm32_snap_engine))
                    return report("cannot answer the snapshot gate");
                worker_start_ready(start);
                char werr[256] = {0};
                int rc = wasm32_guest_restore(&main_thread.task, buf, rd, werr, sizeof(werr));
                free(buf);
                if (rc == 125 && werr[0]) return report(werr);
                return rc;
            }
        }
        if (hv_aarch64_selected())
            return hv_aarch64_restore(&execution.space, execution.diagnostic_fd, execution.trace, WORKER_RESTORE_FD,
                                      snapshots, start->saved_clock, say_ready, start);
        return fixed_native_restore(&execution.space, execution.diagnostic_fd, execution.trace, WORKER_RESTORE_FD,
                                    snapshots, say_ready, start);
    }
    if (start->cwd && darwin_guest_chdir(start->cwd)) return report("-w is not a directory of the guest");
    // Native wasm32 guest dispatch (\0asm magic): runs unmodified wasm32-vmia-musl binaries directly!
    if (start->argv.count > 0 && !boot_darwin) {
        KernelExec wexec = {0};
        if (kernel_exec_search(darwin_guest_process()->files, start->argv.items[0],
                               start->argv.count, (char *const *)start->argv.items,
                               start->env.count, (char *const *)start->env.items, &wexec) == 0) {
            if (wasm32_is_magic(wexec.contents.data, wexec.contents.size)) {
                const char *snap_out = debug_option("wasm-snap-out");
                const char *snap_after_s = debug_option("wasm-snap-after");
                uint64_t snap_after = snap_after_s ? (uint64_t)strtoull(snap_after_s, NULL, 10) : 0;
                static const DarwinSnapshotEngine wasm32_snap_engine = {.diagnostic_fd = STDERR_FILENO};
                if (snapshots && darwin_snapshot_gate_start(&wasm32_snap_engine))
                    return report("cannot answer the snapshot gate");
                worker_start_ready(start);
                char werr[256] = {0};
                int rc = wasm32_guest_run(&main_thread.task, wexec.contents.data, wexec.contents.size,
                                          wexec.program[0] ? wexec.program : start->argv.items[0],
                                          wexec.argc, wexec.argv, wexec.envc, wexec.envp,
                                          snapshots || (snap_out != NULL), snap_out, snap_after, werr, sizeof(werr));
                kernel_exec_release(&wexec);
                if (rc == 125 && werr[0]) return report(werr);
                return rc;
            }
            kernel_exec_release(&wexec);
        }
    }
    GuestAddress sp, entry;
    char message[256];
    const char *error = aarch64_guest_first_program(&execution.space, start->argv.count, (char *const *)start->argv.items,
                                                    boot_darwin ? 0 : start->env.count, (char *const *)start->env.items,
                                                    &sp, &entry, message, sizeof(message));
    if (error) return report(error);
    worker_start_ready(start);
    if (darwin_gui_needs_main_loop(gui)) {
        GuiGuestRunArgs run_args = {
            .gui = gui,
            .space = &execution.space,
            .sp = sp,
            .entry = entry,
            .cpu = start->cpu,
            .diagnostic_fd = execution.diagnostic_fd,
            .trace = execution.trace,
            .ir_jit_x86_64 = ir_jit_x86_64,
            .hv_selected = hv_aarch64_selected(),
            .snapshots = snapshots,
            .exit_code = 0,
        };
        pthread_t guest_tid;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 8u * 1024u * 1024u);
        int perr = pthread_create(&guest_tid, &attr, gui_guest_thread_main, &run_args);
        pthread_attr_destroy(&attr);
        if (perr != 0) return report("cannot start guest thread for Cocoa --gui");
        darwin_gui_run_main_loop(gui);
        pthread_join(guest_tid, NULL);
        darwin_gui_stop(gui);
        return run_args.exit_code;
    }
    if (ir_jit_x86_64)
        return cross_x86_64_darwin_run(&execution.space, sp, entry, start->cpu,
                                       execution.diagnostic_fd, execution.trace);
    if (hv_aarch64_selected())
        return hv_aarch64_run(&execution.space, sp, entry, start->cpu, execution.diagnostic_fd, execution.trace,
                              snapshots);
    return fixed_native_run(&execution.space, sp, entry, execution.diagnostic_fd, execution.trace, snapshots);
}
