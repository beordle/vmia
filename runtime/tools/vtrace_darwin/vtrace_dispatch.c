// Darwin ARM64 svc #0x80 passthrough dispatcher + strace formatter for vtrace_darwin.
#include "vtrace.h"
#include "core/instance/record_ring.h"
#include <pthread.h>
#include <time.h>
#include "engine/shadow/gdb_rsp.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

extern char **environ;

static void host_svc80(const uint64_t args[8], int64_t num,
                       uint64_t *out_x0, uint64_t *out_x1, int *out_carry) {
    register uint64_t r0 __asm__("x0") = args[0];
    register uint64_t r1 __asm__("x1") = args[1];
    register uint64_t r2 __asm__("x2") = args[2];
    register uint64_t r3 __asm__("x3") = args[3];
    register uint64_t r4 __asm__("x4") = args[4];
    register uint64_t r5 __asm__("x5") = args[5];
    register uint64_t r6 __asm__("x6") = args[6];
    register uint64_t r7 __asm__("x7") = args[7];
    register int64_t r16 __asm__("x16") = num;
    int carry = 0;
    __asm__ volatile(
        "svc #0x80\n"
        "cset %w[c], cs\n"
        : "+r"(r0), "+r"(r1), [c] "=r"(carry)
        : "r"(r2), "r"(r3), "r"(r4), "r"(r5), "r"(r6), "r"(r7), "r"(r16)
        : "memory", "cc");
    *out_x0 = r0;
    *out_x1 = r1;
    *out_carry = carry;
}

static const char *bsd_syscall_name(int64_t num) {
    switch (num) {
    case 0: return "syscall";
    case 1: return "exit";
    case 2: return "fork";
    case 3: return "read";
    case 4: return "write";
    case 5: return "open";
    case 6: return "close";
    case 7: return "wait4";
    case 9: return "link";
    case 10: return "unlink";
    case 12: return "chdir";
    case 13: return "fchdir";
    case 14: return "mknod";
    case 15: return "chmod";
    case 16: return "chown";
    case 20: return "getpid";
    case 23: return "setuid";
    case 24: return "getuid";
    case 25: return "geteuid";
    case 26: return "ptrace";
    case 27: return "recvmsg";
    case 28: return "sendmsg";
    case 29: return "recvfrom";
    case 30: return "accept";
    case 31: return "getpeername";
    case 32: return "getsockname";
    case 33: return "access";
    case 34: return "chflags";
    case 35: return "fchflags";
    case 36: return "sync";
    case 37: return "kill";
    case 39: return "getppid";
    case 41: return "dup";
    case 42: return "pipe";
    case 43: return "getegid";
    case 46: return "sigaction";
    case 47: return "getgid";
    case 48: return "sigprocmask";
    case 49: return "getlogin";
    case 53: return "sigaltstack";
    case 54: return "ioctl";
    case 57: return "symlink";
    case 58: return "readlink";
    case 59: return "execve";
    case 60: return "umask";
    case 65: return "msync";
    case 66: return "vfork";
    case 73: return "munmap";
    case 74: return "mprotect";
    case 75: return "madvise";
    case 79: return "getgroups";
    case 83: return "setitimer";
    case 86: return "getitimer";
    case 90: return "dup2";
    case 92: return "fcntl";
    case 93: return "select";
    case 95: return "fsync";
    case 96: return "setpriority";
    case 97: return "socket";
    case 98: return "connect";
    case 100: return "getpriority";
    case 104: return "bind";
    case 105: return "setsockopt";
    case 106: return "listen";
    case 116: return "gettimeofday";
    case 117: return "getrusage";
    case 118: return "getsockopt";
    case 120: return "readv";
    case 121: return "writev";
    case 128: return "rename";
    case 131: return "flock";
    case 133: return "sendto";
    case 134: return "shutdown";
    case 135: return "socketpair";
    case 136: return "mkdir";
    case 137: return "rmdir";
    case 138: return "utimes";
    case 142: return "gethostuuid";
    case 153: return "pread";
    case 154: return "pwrite";
    case 157: return "statfs";
    case 158: return "fstatfs";
    case 165: return "quotactl";
    case 167: return "mount";
    case 169: return "csops";
    case 170: return "csops_audittoken";
    case 173: return "waitid";
    case 184: return "sigreturn";
    case 187: return "fdatasync";
    case 188: return "stat";
    case 189: return "fstat";
    case 190: return "lstat";
    case 191: return "pathconf";
    case 192: return "fpathconf";
    case 194: return "getrlimit";
    case 195: return "setrlimit";
    case 196: return "getdirentries";
    case 197: return "mmap";
    case 199: return "lseek";
    case 200: return "truncate";
    case 201: return "ftruncate";
    case 202: return "sysctl";
    case 203: return "mlock";
    case 204: return "munlock";
    case 216: return "open_dprotected_np";
    case 220: return "getattrlist";
    case 221: return "setattrlist";
    case 222: return "getdirentriesattr";
    case 230: return "poll";
    case 234: return "getxattr";
    case 235: return "fgetxattr";
    case 236: return "setxattr";
    case 238: return "removexattr";
    case 240: return "listxattr";
    case 244: return "posix_spawn";
    case 266: return "shm_open";
    case 274: return "sysctlbyname";
    case 286: return "getgid_np";
    case 294: return "shared_region_check_np";
    case 297: return "vm_pressure_monitor";
    case 301: return "psynch_mutexwait";
    case 302: return "psynch_mutexdrop";
    case 303: return "psynch_cvbroad";
    case 304: return "psynch_cvsignal";
    case 305: return "psynch_cvwait";
    case 306: return "psynch_rw_rdlock";
    case 307: return "psynch_rw_wrlock";
    case 308: return "psynch_rw_unlock";
    case 327: return "issetugid";
    case 329: return "pthread_sigmask";
    case 330: return "sigwait";
    case 331: return "disable_threadsignal";
    case 332: return "pthread_markcancel";
    case 333: return "pthread_canceled";
    case 334: return "semwait_signal";
    case 336: return "proc_info";
    case 338: return "stat64";
    case 339: return "fstat64";
    case 340: return "lstat64";
    case 341: return "stat64_extended";
    case 342: return "lstat64_extended";
    case 343: return "fstat64_extended";
    case 344: return "getdirentries64";
    case 345: return "statfs64";
    case 346: return "fstatfs64";
    case 347: return "getfsstat64";
    case 348: return "__pthread_chdir";
    case 349: return "__pthread_fchdir";
    case 350: return "audit";
    case 353: return "getauid";
    case 357: return "getaudit_addr";
    case 360: return "bsdthread_create";
    case 361: return "bsdthread_terminate";
    case 362: return "kqueue";
    case 363: return "kevent";
    case 364: return "lchown";
    case 366: return "bsdthread_register";
    case 367: return "workq_open";
    case 368: return "workq_kernreturn";
    case 369: return "kevent64";
    case 372: return "thread_selfid";
    case 374: return "kevent_qos";
    case 375: return "kevent_id";
    case 381: return "__mac_syscall";
    case 396: return "read_nocancel";
    case 397: return "write_nocancel";
    case 398: return "open_nocancel";
    case 399: return "close_nocancel";
    case 400: return "wait4_nocancel";
    case 406: return "fcntl_nocancel";
    case 407: return "select_nocancel";
    case 410: return "connect_nocancel";
    case 411: return "readv_nocancel";
    case 412: return "writev_nocancel";
    case 414: return "pread_nocancel";
    case 415: return "pwrite_nocancel";
    case 423: return "semwait_signal_nocancel";
    case 428: return "audit_session_self";
    case 430: return "fileport_makeport";
    case 431: return "fileport_makefd";
    case 438: return "guarded_open_np";
    case 439: return "guarded_close_np";
    case 440: return "guarded_kqueue_np";
    case 441: return "change_fdguard_np";
    case 442: return "guarded_dup";
    case 443: return "process_policy";
    case 446: return "openat";
    case 447: return "openat_nocancel";
    case 448: return "renameat";
    case 449: return "faccessat";
    case 450: return "fchmodat";
    case 451: return "fchownat";
    case 452: return "fstatat";
    case 453: return "fstatat64";
    case 454: return "linkat";
    case 455: return "unlinkat";
    case 456: return "readlinkat";
    case 457: return "symlinkat";
    case 458: return "mkdirat";
    case 459: return "getattrlistat";
    case 463: return "openbyid_np";
    case 464: return "recvmsg_x";
    case 465: return "sendmsg_x";
    case 466: return "thread_selfusage";
    case 467: return "csrctl";
    case 468: return "guarded_open_dprotected_np";
    case 469: return "guarded_write_np";
    case 470: return "guarded_pwrite_np";
    case 471: return "guarded_writev_np";
    case 472: return "renameatx_np";
    case 473: return "mremap_encrypted";
    case 474: return "netagent_trigger";
    case 478: return "bsdthread_ctl";
    case 483: return "getentropy";
    case 484: return "necp_open";
    case 485: return "necp_client_action";
    case 488: return "ulock_wait";
    case 489: return "ulock_wake";
    case 490: return "fclonefileat";
    case 491: return "fs_snapshot";
    case 493: return "terminate_with_payload";
    case 494: return "abort_with_payload";
    case 500: return "os_fault_with_payload";
    case 501: return "kqueue_workloop_ctl";
    case 512: return "mach_bridge_remote_time";
    case 513: return "coalition_ledger";
    case 515: return "ulock_wait2";
    case 516: return "proc_info_extended_id";
    case 520: return "preadv";
    case 521: return "pwritev";
    case 527: return "shared_region_map_and_slide_2_np";
    case 536: return "shared_region_map_and_slide_2_np";
    case 537: return "kas_info";
    case 538: return "memorystatus_control";
    case 540: return "objc_bp_assist_cfg_np";
    case 544: return "mach_eventlink_signal";
    case 548: return "os_proc_available_memory";
    case 554: return "proc_rlimit_control";
    default: return NULL;
    }
}

static const char *mach_trap_name(int64_t num) {
    switch (num) {
    case -10: return "kernelrpc_mach_vm_allocate_trap";
    case -11: return "kernelrpc_mach_vm_purgable_control_trap";
    case -12: return "kernelrpc_mach_vm_deallocate_trap";
    case -14: return "kernelrpc_mach_vm_protect_trap";
    case -15: return "kernelrpc_mach_vm_map_trap";
    case -16: return "kernelrpc_mach_port_allocate_trap";
    case -17: return "kernelrpc_mach_port_destroy_trap";
    case -18: return "kernelrpc_mach_port_deallocate_trap";
    case -19: return "kernelrpc_mach_port_mod_refs_trap";
    case -20: return "kernelrpc_mach_port_move_member_trap";
    case -21: return "kernelrpc_mach_port_insert_right_trap";
    case -22: return "kernelrpc_mach_port_insert_member_trap";
    case -23: return "kernelrpc_mach_port_extract_member_trap";
    case -24: return "kernelrpc_mach_port_construct_trap";
    case -25: return "kernelrpc_mach_port_destruct_trap";
    case -26: return "mach_reply_port";
    case -27: return "thread_self_trap";
    case -28: return "task_self_trap";
    case -29: return "host_self_trap";
    case -31: return "mach_msg_trap";
    case -32: return "mach_msg_overwrite_trap";
    case -33: return "semaphore_signal_trap";
    case -34: return "semaphore_signal_all_trap";
    case -35: return "semaphore_signal_thread_trap";
    case -36: return "semaphore_wait_trap";
    case -37: return "semaphore_wait_signal_trap";
    case -38: return "semaphore_timedwait_trap";
    case -39: return "semaphore_timedwait_signal_trap";
    case -40: return "kernelrpc_mach_port_get_attributes_trap";
    case -41: return "kernelrpc_mach_port_guard_trap";
    case -42: return "kernelrpc_mach_port_unguard_trap";
    case -43: return "mach_generate_activity_id";
    case -44: return "task_name_for_pid";
    case -45: return "task_for_pid";
    case -46: return "pid_for_task";
    case -47: return "mach_msg2_trap";
    case -48: return "macx_swapon";
    case -58: return "pfz_exit";
    case -59: return "swtch_pri";
    case -60: return "swtch";
    case -61: return "thread_switch";
    case -62: return "clock_sleep_trap";
    case -70: return "host_create_mach_voucher_trap";
    case -72: return "mach_voucher_extract_attr_recipe_trap";
    case -76: return "kernelrpc_mach_port_type_trap";
    case -77: return "kernelrpc_mach_port_request_notification_trap";
    case -89: return "mach_timebase_info_trap";
    case -90: return "mach_wait_until_trap";
    case -91: return "mk_timer_create_trap";
    case -92: return "mk_timer_destroy_trap";
    case -93: return "mk_timer_arm_trap";
    case -94: return "mk_timer_cancel_trap";
    case -95: return "mk_timer_arm_leeway_trap";
    case -96: return "debug_control_port_for_pid";
    default: return NULL;
    }
}

static const char *errno_name(uint64_t err) {
    switch (err) {
    case EPERM: return "EPERM";
    case ENOENT: return "ENOENT";
    case ESRCH: return "ESRCH";
    case EINTR: return "EINTR";
    case EIO: return "EIO";
    case ENXIO: return "ENXIO";
    case EBADF: return "EBADF";
    case EAGAIN: return "EAGAIN";
    case ENOMEM: return "ENOMEM";
    case EACCES: return "EACCES";
    case EFAULT: return "EFAULT";
    case EBUSY: return "EBUSY";
    case EEXIST: return "EEXIST";
    case ENODEV: return "ENODEV";
    case ENOTDIR: return "ENOTDIR";
    case EISDIR: return "EISDIR";
    case EINVAL: return "EINVAL";
    case ENFILE: return "ENFILE";
    case EMFILE: return "EMFILE";
    case ENOTTY: return "ENOTTY";
    case EFBIG: return "EFBIG";
    case ENOSPC: return "ENOSPC";
    case ESPIPE: return "ESPIPE";
    case EROFS: return "EROFS";
    case EPIPE: return "EPIPE";
    case ERANGE: return "ERANGE";
    case ENOSYS: return "ENOSYS";
    case EOPNOTSUPP: return "EOPNOTSUPP";
    case ENAMETOOLONG: return "ENAMETOOLONG";
    default: return NULL;
    }
}

static int path_arg_index(int64_t num) {
    switch (num) {
    case 5: case 398:          // open, open_nocancel
    case 10: case 12: case 15: // unlink, chdir, chmod
    case 33: case 58: case 59: // access, readlink, execve
    case 128: case 136: case 137: // rename, mkdir, rmdir
    case 188: case 190:        // stat, lstat
    case 220: case 234: case 240: // getattrlist, getxattr, listxattr
    case 274:                  // sysctlbyname
    case 338: case 340:        // stat64, lstat64
    case 341: case 342:        // stat64_extended, lstat64_extended
    case 345:                  // statfs64
        return 0;
    case 446: case 447:        // openat, openat_nocancel
    case 449: case 452: case 453: // faccessat, fstatat, fstatat64
    case 455: case 456: case 458: // unlinkat, readlinkat, mkdirat
        return 1;
    default:
        return -1;
    }
}

static void format_escaped_str(char *dst, size_t cap, const char *src, size_t max_len) {
    size_t pos = 0;
    if (pos + 1 < cap) dst[pos++] = '"';
    for (size_t i = 0; i < max_len && src[i] != '\0'; ++i) {
        unsigned char c = (unsigned char)src[i];
        if (pos + 5 >= cap) break;
        if (c == '\n') { dst[pos++] = '\\'; dst[pos++] = 'n'; }
        else if (c == '\r') { dst[pos++] = '\\'; dst[pos++] = 'r'; }
        else if (c == '\t') { dst[pos++] = '\\'; dst[pos++] = 't'; }
        else if (c == '"' || c == '\\') { dst[pos++] = '\\'; dst[pos++] = (char)c; }
        else if (c >= 0x20 && c < 0x7f) { dst[pos++] = (char)c; }
        else { pos += (size_t)snprintf(dst + pos, cap - pos, "\\x%02x", c); }
    }
    if (pos + 2 < cap) dst[pos++] = '"';
    dst[pos] = '\0';
}

static void log_syscall(int64_t num, const uint64_t args[8],
                        uint64_t ret, int carry, int is_mach, const char *note) {
    if (!g_vtrace.opts.trace_enabled || g_vtrace.opts.quiet) return;
    char line[512];
    int pos = 0;
    const char *name = is_mach ? mach_trap_name(num) : bsd_syscall_name(num);
    if (name) {
        pos += snprintf(line + pos, sizeof(line) - (size_t)pos, "%s(", name);
    } else if (is_mach) {
        pos += snprintf(line + pos, sizeof(line) - (size_t)pos, "mach_trap_%lld(", (long long)num);
    } else {
        pos += snprintf(line + pos, sizeof(line) - (size_t)pos, "bsd_%lld(", (long long)num);
    }

    int pidx = is_mach ? -1 : path_arg_index(num);
    if (pidx == 0 && args[0] >= 0x10000) {
        char q[160];
        format_escaped_str(q, sizeof(q), (const char *)(uintptr_t)args[0], 96);
        pos += snprintf(line + pos, sizeof(line) - (size_t)pos,
                        "%s, 0x%" PRIx64 ", 0x%" PRIx64, q, args[1], args[2]);
    } else if (pidx == 1 && args[1] >= 0x10000) {
        char q[160];
        format_escaped_str(q, sizeof(q), (const char *)(uintptr_t)args[1], 96);
        pos += snprintf(line + pos, sizeof(line) - (size_t)pos,
                        "%d, %s, 0x%" PRIx64, (int)args[0], q, args[2]);
    } else if (!is_mach && (num == 4 || num == 397) && args[1] >= 0x10000) {
        // write / write_nocancel: show fd, preview, len
        char q[96];
        size_t preview = args[2] < 48 ? (size_t)args[2] : 48;
        char tmp[49];
        memcpy(tmp, (const void *)(uintptr_t)args[1], preview);
        tmp[preview] = '\0';
        format_escaped_str(q, sizeof(q), tmp, preview);
        pos += snprintf(line + pos, sizeof(line) - (size_t)pos,
                        "%d, %s%s, %" PRIu64,
                        (int)args[0], q, args[2] > 48 ? "..." : "", args[2]);
    } else if (!is_mach && num == 197) {
        pos += snprintf(line + pos, sizeof(line) - (size_t)pos,
                        "0x%" PRIx64 ", 0x%" PRIx64 ", prot=0x%" PRIx64 ", flags=0x%" PRIx64 ", fd=%d, off=0x%" PRIx64,
                        args[0], args[1], args[2], args[3], (int)args[4], args[5]);
    } else if (is_mach && num == -47) {
        uint32_t msgh_id = (uint32_t)(args[4] >> 32);
        uint32_t retcode = 0;
        if (args[0] >= 0x10000) retcode = ((const uint32_t *)(uintptr_t)args[0])[8];
        pos += snprintf(line + pos, sizeof(line) - (size_t)pos,
                        "msg=0x%" PRIx64 ", id=%u, retcode=%u",
                        args[0], msgh_id, retcode);
    } else {
        pos += snprintf(line + pos, sizeof(line) - (size_t)pos,
                        "0x%" PRIx64 ", 0x%" PRIx64 ", 0x%" PRIx64, args[0], args[1], args[2]);
    }

    if (carry && !is_mach) {
        const char *en = errno_name(ret);
        if (en) {
            pos += snprintf(line + pos, sizeof(line) - (size_t)pos,
                            ") = -1 %s (%" PRIu64 ")", en, ret);
        } else {
            pos += snprintf(line + pos, sizeof(line) - (size_t)pos,
                            ") = -1 errno=%" PRIu64, ret);
        }
    } else if (ret > 0xffff) {
        pos += snprintf(line + pos, sizeof(line) - (size_t)pos,
                        ") = 0x%" PRIx64, ret);
    } else {
        pos += snprintf(line + pos, sizeof(line) - (size_t)pos,
                        ") = %" PRIu64, ret);
    }

    if (note) {
        pos += snprintf(line + pos, sizeof(line) - (size_t)pos, " [%s]", note);
    }
    if ((size_t)pos + 2 <= sizeof(line)) {
        line[pos++] = '\n';
        line[pos] = '\0';
    }
    ssize_t ignored = write(g_vtrace.opts.trace_fd, line, (size_t)pos);
    (void)ignored;
}

static void set_bsd_result(AArch64ThreadState *state, uint64_t x0, uint64_t x1, int carry) {
    state->saved_x[0] = x0;
    state->saved_x[1] = x1;
    if (carry) state->saved_nzcv |= UINT64_C(0x20000000);
    else state->saved_nzcv &= ~UINT64_C(0x20000000);
}

static char **traced_argv(char *self, const char *path, char *const *guest_argv, char *gdb_port) {
    size_t argc = 0;
    if (guest_argv) while (guest_argv[argc]) ++argc;
    char **argv = calloc(argc + 13, sizeof(*argv));
    if (!argv) return NULL;

    size_t next = 0;
    argv[next++] = self;
    if (g_vtrace.opts.audit_path) {
        argv[next++] = "--session";
        argv[next++] = (char *)g_vtrace.opts.session;
        argv[next++] = "--audit-log";
        argv[next++] = (char *)g_vtrace.opts.audit_path;
    } else if (g_vtrace.opts.quiet) {
        argv[next++] = "-q";
    }
    if (gdb_port) {
        argv[next++] = "--gdb";
        argv[next++] = gdb_port;
    }
    if (argc) {
        argv[next++] = "--argv0";
        argv[next++] = guest_argv[0];
    }
    argv[next++] = "--";
    argv[next++] = (char *)path;
    for (size_t i = 1; i < argc; ++i) argv[next++] = guest_argv[i];
    return argv;
}

static int reexec_under_vtrace(const char *path, char *const *guest_argv, char *const *guest_envp) {
    char self[PATH_MAX];
    uint32_t size = sizeof(self);
    if (_NSGetExecutablePath(self, &size)) return -ENOENT;
    char port[16];
    snprintf(port, sizeof(port), "%d", g_vtrace.opts.gdb_port);
    char **argv = traced_argv(self, path, guest_argv, g_vtrace.opts.gdb_port > 0 ? port : NULL);
    if (!argv) return -ENOMEM;
    execve(self, argv, guest_envp ? guest_envp : environ);
    int error = errno;
    free(argv);
    return -error;
}

static void spawn_under_vtrace(AArch64ThreadState *state, const uint64_t args[8]) {
    char self[PATH_MAX];
    uint32_t size = sizeof(self);
    if (_NSGetExecutablePath(self, &size)) {
        set_bsd_result(state, ENOENT, 0, 1);
        return;
    }
    char **argv = traced_argv(self, (const char *)(uintptr_t)args[1], (char *const *)(uintptr_t)args[3], NULL);
    if (!argv) {
        set_bsd_result(state, ENOMEM, 0, 1);
        return;
    }
    uint64_t host_args[8];
    memcpy(host_args, args, sizeof(host_args));
    host_args[1] = (uintptr_t)self;
    host_args[3] = (uintptr_t)argv;
    uint64_t rx0 = 0, rx1 = 0;
    int carry = 0;
    // Keep the caller's file actions, attributes, and environment.
    host_svc80(host_args, 244, &rx0, &rx1, &carry);
    free(argv);
    set_bsd_result(state, rx0, rx1, carry);
}

static void dispatch_svc(AArch64ThreadState *state, uint64_t pc) {
    (void)pc;
    int64_t raw_num = (int64_t)state->saved_x[16];
    uint64_t args[8];
    for (int i = 0; i < 8; ++i) args[i] = state->saved_x[i];

    // Mach-dep fast TLS trap: x16 == 0x80000000 (x3 == 2 or 3), or 0x80000002/0x80000003
    uint32_t low32 = (uint32_t)raw_num;
    if (low32 == 0x80000000u || low32 == 0x80000002u || low32 == 0x80000003u) {
        state->tls = args[0];
        set_bsd_result(state, 0, 0, 0);
        if (g_vtrace.opts.trace_enabled && !g_vtrace.opts.quiet) {
            char buf[160];
            int n = snprintf(buf, sizeof(buf),
                             "thread_fast_set_cthread_self(0x%" PRIx64 ", sub=%" PRIu64 ") = 0 [virtual TLS]\n",
                             args[0], args[3]);
            if (n > 0) {
                ssize_t ignored = write(g_vtrace.opts.trace_fd, buf, (size_t)n);
                (void)ignored;
            }
        }
        return;
    }

    // Mach trap (negative x16).
    if (raw_num < 0) {
        // Virtualize mach_vm_deferred_reclamation_buffer_* (id 4822/4823/4826) since
        // the host process already owns the single per-task reclamation buffer in XNU.
        if (raw_num == -47 && args[0] >= 0x10000) {
            uint32_t msgh_id = (uint32_t)(args[4] >> 32);
            if (msgh_id == 4822 || msgh_id == 4823 || msgh_id == 4826 ||
                msgh_id == 8000 || msgh_id == 8001) {
                unsigned char *msg = (unsigned char *)(uintptr_t)args[0];
                uint32_t local_port = (uint32_t)(args[3] >> 32);
                uint32_t req_len = 0, req_max = 0;
                memcpy(&req_len, msg + 32, 4);
                memcpy(&req_max, msg + 36, 4);
                unsigned char ndr[8];
                memcpy(ndr, msg + 24, 8);
                if (msgh_id == 8000 || msgh_id == 8001) {
                    uint32_t bits = 0x1200u;
                    uint32_t rsize = 36u;
                    uint32_t zero = 0u;
                    uint32_t rid = msgh_id + 100u;
                    memcpy(msg + 0, &bits, 4);
                    memcpy(msg + 4, &rsize, 4);
                    memcpy(msg + 8, &zero, 4);
                    memcpy(msg + 12, &local_port, 4);
                    memcpy(msg + 16, &zero, 4);
                    memcpy(msg + 20, &rid, 4);
                    memcpy(msg + 24, ndr, 8);
                    memcpy(msg + 32, &zero, 4);
                    state->saved_x[0] = 0;
                    log_syscall(raw_num, args, 0, 0, 1, "virtual restartable_ranges");
                    return;
                }
                if (msgh_id == 4822) {
                    size_t alloc_sz = req_max ? (size_t)req_max : (req_len ? (size_t)req_len : 0x40000);
                    alloc_sz = (alloc_sz + 0x3fff) & ~(size_t)0x3fff;
                    void *buf = mmap(NULL, alloc_sz, PROT_READ | PROT_WRITE,
                                     MAP_PRIVATE | MAP_ANON, -1, 0);
                    uint64_t addr = (buf == MAP_FAILED) ? 0 : (uint64_t)(uintptr_t)buf;
                    if (addr) vtrace_hv_track(addr, alloc_sz, 0, 0);
                    uint64_t period = UINT64_C(1000000000);
                    uint32_t bits = 0x1200u;
                    uint32_t rsize = 52u;
                    uint32_t zero = 0u;
                    uint32_t rid = 4922u;
                    uint32_t retcode = (buf == MAP_FAILED) ? 3u : 0u;
                    memcpy(msg + 0, &bits, 4);
                    memcpy(msg + 4, &rsize, 4);
                    memcpy(msg + 8, &zero, 4);
                    memcpy(msg + 12, &local_port, 4);
                    memcpy(msg + 16, &zero, 4);
                    memcpy(msg + 20, &rid, 4);
                    memcpy(msg + 24, ndr, 8);
                    memcpy(msg + 32, &retcode, 4);
                    memcpy(msg + 36, &addr, 8);
                    memcpy(msg + 44, &period, 8);
                } else {
                    uint32_t bits = 0x1200u;
                    uint32_t rsize = 44u;
                    uint32_t zero = 0u;
                    uint32_t rid = msgh_id + 100u;
                    uint64_t zero64 = 0;
                    memcpy(msg + 0, &bits, 4);
                    memcpy(msg + 4, &rsize, 4);
                    memcpy(msg + 8, &zero, 4);
                    memcpy(msg + 12, &local_port, 4);
                    memcpy(msg + 16, &zero, 4);
                    memcpy(msg + 20, &rid, 4);
                    memcpy(msg + 24, ndr, 8);
                    memcpy(msg + 32, &zero, 4);
                    memcpy(msg + 36, &zero64, 8);
                }
                state->saved_x[0] = 0;
                log_syscall(raw_num, args, 0, 0, 1, "virtual xzm reclamation");
                return;
            }
        }
        uint32_t msgh_id_pre = (raw_num == -47) ? (uint32_t)(args[4] >> 32) : 0;
        uint64_t vm_addr = 0, vm_size = 0, vm_mask = 0;
        uint32_t vm_flags = 0;
        unsigned char saved_req[128];
        int can_retry_anywhere = 0;
        if (msgh_id_pre == 4811 && args[0] >= 0x10000) {
            const unsigned char *m = (const unsigned char *)(uintptr_t)args[0];
            memcpy(&vm_addr, m + 48, 8);
            memcpy(&vm_size, m + 56, 8);
            memcpy(&vm_mask, m + 64, 8);
            memcpy(&vm_flags, m + 72, 4);
            if ((vm_flags & 1u) == 0 && vm_size >= 0x10000000ULL) {
                memcpy(saved_req, m, sizeof(saved_req));
                can_retry_anywhere = 1;
            }
        }
        uint64_t rx0 = 0, rx1 = 0;
        int carry = 0;
        host_svc80(args, raw_num, &rx0, &rx1, &carry);
        if (can_retry_anywhere && rx0 == 0) {
            uint32_t rc = ((const uint32_t *)(uintptr_t)args[0])[8];
            if (rc == 3u) { // KERN_NO_SPACE on fixed host-colliding XZM reservation
                unsigned char *m = (unsigned char *)(uintptr_t)args[0];
                memcpy(m, saved_req, sizeof(saved_req));
                uint64_t new_addr = 0;
                uint64_t new_mask = vm_mask ? vm_mask : 0x3ffffffULL; // 64 MiB alignment
                uint32_t new_flags = vm_flags | 1u; // VM_FLAGS_ANYWHERE
                memcpy(m + 48, &new_addr, 8);
                memcpy(m + 64, &new_mask, 8);
                memcpy(m + 72, &new_flags, 4);
                host_svc80(args, raw_num, &rx0, &rx1, &carry);
            }
        }
        state->saved_x[0] = rx0;
        if (g_vtrace.opts.use_hv && msgh_id_pre == 4811 && vm_size && rx0 == 0) {
            uint32_t rc;
            uint64_t address;
            memcpy(&rc, (const unsigned char *)(uintptr_t)args[0] + 32, 4);
            memcpy(&address, (const unsigned char *)(uintptr_t)args[0] + 36, 8);
            if (!rc && address) vtrace_hv_track(address, vm_size, 0, 0);
        }
        if (msgh_id_pre == 4811 && g_vtrace.opts.trace_enabled && !g_vtrace.opts.quiet) {
            uint32_t rc = (args[0] >= 0x10000) ? ((const uint32_t *)(uintptr_t)args[0])[8] : 0;
            uint64_t out_addr = 0;
            if (args[0] >= 0x10000) memcpy(&out_addr, (const unsigned char *)(uintptr_t)args[0] + 36, 8);
            dprintf(g_vtrace.opts.trace_fd,
                    "mach_vm_map(addr=0x%" PRIx64 ", size=0x%" PRIx64 ", mask=0x%" PRIx64 ", flags=0x%x) -> rc=%u out=0x%" PRIx64 "\n",
                    vm_addr, vm_size, vm_mask, vm_flags, rc, out_addr);
        } else {
            log_syscall(raw_num, args, rx0, 0, 1, NULL);
        }
        return;
    }

    // Indirect BSD syscall (x16 == 0): real syscall number in x0, args shifted.
    int64_t num = raw_num;
    if (num == 0) {
        num = (int64_t)args[0];
        for (int i = 0; i < 7; ++i) args[i] = args[i + 1];
        args[7] = 0;
    }

    if (g_vtrace.opts.use_hv && (num == 2 || num == 59 || num == 66 || num == 244)) {
        set_bsd_result(state, ENOTSUP, 0, 1);
        log_syscall(num, args, ENOTSUP, 1, 0, NULL);
        return;
    }

    // Intercepted BSD syscalls.
    if (num == 1) { // exit
        int status = (int)args[0];
        if (g_vtrace.opts.trace_enabled && !g_vtrace.opts.quiet) {
            char buf[128];
            int n = snprintf(buf, sizeof(buf), "exit(%d) = ?\n+++ exited with %d +++\n", status, status);
            if (n > 0) {
                ssize_t ignored = write(g_vtrace.opts.trace_fd, buf, (size_t)n);
                (void)ignored;
            }
        }
        gdb_rsp_on_exit(NULL, (status & 0xff) << 8);
        _exit(status);
    }

    if (num == 294) { // shared_region_check_np
        if (args[0] == UINT64_MAX) {
            set_bsd_result(state, 0, 0, 0);
            log_syscall(num, args, 0, 0, 0, "intercept");
            return;
        }
        if (g_vtrace.shared_cache_base == 0) {
            set_bsd_result(state, ENOMEM, 0, 1);
            log_syscall(num, args, ENOMEM, 1, 0, "force CoW shared cache");
            return;
        }
        if (args[0] != 0) {
            *(uint64_t *)(uintptr_t)args[0] = g_vtrace.shared_cache_base;
        }
        set_bsd_result(state, 0, 0, 0);
        log_syscall(num, args, 0, 0, 0, "CoW shared cache");
        return;
    }

    if (num == 536 || num == 527) { // shared_region_map_and_slide_2_np
        int rc = vtrace_map_shared_cache(args[0], args[1], args[2], args[3]);
        if (rc < 0) {
            set_bsd_result(state, (uint64_t)(-rc), 0, 1);
            log_syscall(num, args, (uint64_t)(-rc), 1, 0, "CoW map failed");
        } else {
            set_bsd_result(state, 0, 0, 0);
            log_syscall(num, args, 0, 0, 0, "CoW mapped");
        }
        return;
    }

    if (num == 366) { // bsdthread_register
        // The guest libpthread passes its own TSD layout to the kernel at startup.
        g_vtrace.guest_bsdthread_start = args[0];
        g_vtrace.guest_wqthread_start = args[1];
        g_vtrace.guest_pthread_size = args[2];
        // Prefix of libpthread's Darwin pthread registration record. Its version is its size.
        struct {
            uint64_t size, dispatch_queue_offset, main_qos;
            uint32_t tsd_offset, return_to_kernel_offset, mach_self_offset;
        } registration = {0};
        const size_t prefix = offsetof(__typeof__(registration), mach_self_offset) + sizeof(uint32_t);
        if (args[3] && args[4] >= prefix) {
            memcpy(&registration, (const void *)(uintptr_t)args[3], prefix);
            uint64_t port_end = (uint64_t)registration.tsd_offset + registration.mach_self_offset + sizeof(uint64_t);
            if (registration.size == args[4] && port_end <= g_vtrace.guest_pthread_size) {
                g_vtrace.guest_tsd_offset = registration.tsd_offset;
                g_vtrace.guest_mach_self_offset = registration.mach_self_offset;
            }
        }
        uint32_t features = vtrace_workqueue_features();
        set_bsd_result(state, features, 0, 0);
        log_syscall(num, args, features, 0, 0, "intercept");
        return;
    }

    if (!g_vtrace.opts.use_hv) {
        uint64_t result = 0;
        int error = vtrace_workqueue_syscall(num, args, &result);
        if (error >= 0) {
            if (error) result = (uint64_t)error;
            set_bsd_result(state, result, 0, error != 0);
            log_syscall(num, args, result, error != 0, 0, "workqueue");
            return;
        }
    }

    if (num == 360 && g_vtrace.guest_bsdthread_start) { // bsdthread_create
        int error = g_vtrace.opts.use_hv ? vtrace_hv_start_thread(args) : vtrace_dbt_start_thread(args);
        uint64_t result = error ? (uint64_t)error : args[3];
        set_bsd_result(state, result, 0, error != 0);
        log_syscall(num, args, result, error != 0, 0, NULL);
        return;
    }

    if (num == 361) vtrace_pthread_finish(args); // bsdthread_terminate

    if (num == 59) { // execve: re-exec under vtrace_darwin so tracing continues!
        const char *path = (const char *)(uintptr_t)args[0];
        char *const *gargv = (char *const *)(uintptr_t)args[1];
        char *const *genvp = (char *const *)(uintptr_t)args[2];
        if (!path) {
            set_bsd_result(state, EFAULT, 0, 1);
            log_syscall(num, args, EFAULT, 1, 0, NULL);
            return;
        }
        log_syscall(num, args, 0, 0, 0, "follow exec");
        int rc = reexec_under_vtrace(path, gargv, genvp);
        set_bsd_result(state, (uint64_t)(-rc), 0, 1);
        log_syscall(num, args, (uint64_t)(-rc), 1, 0, "follow exec failed");
        return;
    }

    if (num == 244 && g_vtrace.opts.audit_path && args[1]) {
        spawn_under_vtrace(state, args);
        return;
    }

    if (num == 244 && args[1] >= 0x10000 && args[2] >= 0x10000) { // posix_spawn
        const uint64_t *desc = (const uint64_t *)(uintptr_t)args[2];
        uint64_t attr_size = desc[0];
        uint64_t attr_addr = desc[1];
        if (attr_size >= 2 && attr_addr >= 0x10000) {
            uint16_t psa_flags = *(const uint16_t *)(uintptr_t)attr_addr;
            if (psa_flags & POSIX_SPAWN_SETEXEC) {
                const char *path = (const char *)(uintptr_t)args[1];
                char *const *gargv = (char *const *)(uintptr_t)args[3];
                char *const *genvp = (char *const *)(uintptr_t)args[4];
                if (g_vtrace.opts.trace_enabled && !g_vtrace.opts.quiet) {
                    char q[160];
                    format_escaped_str(q, sizeof(q), path, 120);
                    dprintf(g_vtrace.opts.trace_fd,
                            "posix_spawn(%s, POSIX_SPAWN_SETEXEC) = 0 [follow exec]\n", q);
                }
                int rc = reexec_under_vtrace(path, gargv, genvp);
                set_bsd_result(state, (uint64_t)(-rc), 0, 1);
                log_syscall(num, args, (uint64_t)(-rc), 1, 0, "follow exec failed");
                return;
            }
        }
    }

    if (num == 46) { // sigaction
        if (args[2] != 0) memset((void *)(uintptr_t)args[2], 0, 24);
        set_bsd_result(state, 0, 0, 0);
        log_syscall(num, args, 0, 0, 0, "intercept");
        return;
    }

    if (num == 197) { // mmap
        uint64_t host_args[8];
        memcpy(host_args, args, sizeof(host_args));
        if (host_args[2] & PROT_EXEC) {
            host_args[2] = (host_args[2] & ~(uint64_t)PROT_EXEC) | PROT_READ;
        }
        uint64_t rx0 = 0, rx1 = 0;
        int carry = 0;
        host_svc80(host_args, num, &rx0, &rx1, &carry);
        set_bsd_result(state, rx0, rx1, carry);
        if (!carry && rx0 != UINT64_MAX && args[1] > 0) {
            if (!g_vtrace.opts.use_hv) vtrace_dbt_invalidate(rx0, (size_t)args[1]);
        }
        log_syscall(num, args, rx0, carry, 0, NULL);
        return;
    }

    if (num == 74) { // mprotect
        uint64_t host_args[8];
        memcpy(host_args, args, sizeof(host_args));
        if (host_args[2] & PROT_EXEC) {
            host_args[2] = (host_args[2] & ~(uint64_t)PROT_EXEC) | PROT_READ;
        }
        uint64_t rx0 = 0, rx1 = 0;
        int carry = 0;
        host_svc80(host_args, num, &rx0, &rx1, &carry);
        set_bsd_result(state, rx0, rx1, carry);
        if (!carry && args[1] > 0) {
            if (!g_vtrace.opts.use_hv) vtrace_dbt_invalidate(args[0], (size_t)args[1]);
        }
        log_syscall(num, args, rx0, carry, 0, NULL);
        return;
    }

    if (num == 73) { // munmap
        uint64_t rx0 = 0, rx1 = 0;
        int carry = 0;
        host_svc80(args, num, &rx0, &rx1, &carry);
        set_bsd_result(state, rx0, rx1, carry);
        if (!carry && args[1] > 0) {
            if (!g_vtrace.opts.use_hv) vtrace_dbt_invalidate(args[0], (size_t)args[1]);
        }
        log_syscall(num, args, rx0, carry, 0, NULL);
        return;
    }

    // Default: passthrough to host XNU kernel!
    uint64_t rx0 = 0, rx1 = 0;
    int carry = 0;
    host_svc80(args, num, &rx0, &rx1, &carry);
    set_bsd_result(state, rx0, rx1, carry);
    if (!carry && g_vtrace.opts.audit_path) vtrace_audit_file(num, args, rx0);
    log_syscall(num, args, rx0, carry, 0, NULL);
}

// Each HV guest pthread has a dedicated host thread. This standalone tool
// has no VMIA process table, so use the native thread identity in its session.
void vtrace_handle_darwin_svc(AArch64ThreadState *state, uint64_t pc) {
    static _Thread_local TaskRecording r;
    if (!g_vtrace.opts.record) {
        dispatch_svc(state, pc);
        return;
    }
    RecordEvent *e = &r.current;
    if (!r.log) {
        r.log = g_vtrace.opts.record;
        pthread_threadid_np(NULL, &e->identity);
        e->pid = getpid();
        e->process = (uint64_t)e->pid;
        e->tid = (int32_t)e->identity;
        e->worker = -1;
        e->abi = REC_DARWIN;
        e->kind = REC_START;
        e->time = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        memcpy(e->comm, "vtrace_darwin", sizeof("vtrace_darwin"));
        record_claim_state(&r);
        record_update(&r, 1);
    }
    e->entered = e->time = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    e->pc = pc;
    e->call = ++r.calls;
    e->number = (int)(state->saved_x[16] ? state->saved_x[16] : state->saved_x[0]);
    e->kind = REC_ENTER;
    e->result = 0;
    record_update(&r, 1);
    if (e->number == 1 || e->number == 361) {
        e->kind = REC_EXIT;
        record_update(&r, 1);
        if (r.state) __atomic_store_n(&r.state->owner, 0, __ATOMIC_RELEASE);
        r.state = NULL;
    }
    dispatch_svc(state, pc);
    e->time = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    e->kind = REC_RETURN;
    e->result = (int64_t)state->saved_x[0];
    record_update(&r, 1);
}
