// procfs (core/kernfs.h): /proc as the process sees it.

#include "core/fs/mount_space.h"
#include "core/sys_misc.h"
#include "kernfs.h"
#include "core/fd/shared_status.h"
#include "core/fs/proc_mem.h"
#include "core/fs/proc_userns.h"
#include "core/fs/binder.h"
#include "core/fs/cgroup.h"
#include <ctype.h>
#include "../abi_wire.h"
#include "../linux_errno.h"
#include "core/event/kernel_lock.h"
#include "core/event/pipe.h"
#include "core/event/waiter.h"
#include "core/fd/fd_events.h"
#include "core/fd/files.h"
#include "core/fd/sys_file.h"
#include "core/instance/instance.h"
#include "core/snapshot/snapshot.h"
#include "core/ipc/sysvipc.h"
#include "../net/identity.h"
#include "core/net/inet_local.h"
#include "core/net/socket.h"
#include "core/net/xtables.h"
#include "../net/loopback.h"
#include "core/task/policy.h"
#include "core/task/ptrace.h"
#include "core/task/clock.h"
#include "core/task/remote.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"
#include "core/task/sys_task.h"
#include "core/fs/fuse/dev.h"
#include "core/host_sync.h"
#include "core/instance/user_namespace.h"
#include "core/tty/pty.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#endif

void kernel_procfs_init(KernelProcFs *fs, GuestMachine machine, const GuestMemory *memory, GuestFdTable *files,
                        int64_t (*get_pid)(void), int64_t (*get_ppid)(void)) {
    memset(fs, 0, sizeof(*fs));
    fs->machine = machine;
    fs->memory = memory;
    fs->files = files;
    fs->get_pid = get_pid;
    fs->get_ppid = get_ppid;
    strcpy(fs->exe_path, "/bin/vmia");
}

void kernel_procfs_set_executable(KernelProcFs *fs, GuestFileDescription *file) {
    if (file) guest_file_retain(file);
    if (fs->exe_file) guest_file_release(fs->exe_file);
    fs->exe_file = file;
}

void kernel_procfs_set_process(KernelProcFs *fs, const char *exe_path, size_t argc, char *const argv[]) {
    if (exe_path && *exe_path) snprintf(fs->exe_path, sizeof(fs->exe_path), "%s", exe_path);
    size_t position = 0;
    for (size_t i = 0; i < argc && argv && argv[i]; ++i) {
        size_t length = strlen(argv[i]) + 1;
        if (position + length > sizeof(fs->cmdline)) break;
        memcpy(fs->cmdline + position, argv[i], length);
        position += length;
    }
    fs->cmdline_len = position;
}

static int64_t pid_of(const KernelProcFs *fs) {
    if (fs->instance && kernel_current && kernel_current->process->instance == fs->instance)
        return kernel_current->process->pid;
    return fs->get_pid ? fs->get_pid() : 1;
}
static int64_t ppid_of(const KernelProcFs *fs) { return fs->get_ppid ? fs->get_ppid() : 0; }
static int64_t tid_of(const KernelProcFs *fs) {
    return fs->instance && kernel_current && kernel_current->process->instance == fs->instance
               ? kernel_current->tid : pid_of(fs);
}

int kernel_online_cpus(void) {
    int count = host_online_cpus();
    if (count < 1) count = 4;
    if (count > 64) count = 64;
    return count;
}

// ---- File contents ----------------------------------------------------------------------------

static char *copy_bytes(const void *bytes, size_t size, size_t *length) {
    char *copy = malloc(size + 1);
    if (!copy) return NULL;
    memcpy(copy, bytes, size);
    copy[size] = 0;
    *length = size;
    return copy;
}

static char *copy_text(const char *text, size_t *length) {
    *length = strlen(text);
    char *copy = malloc(*length + 1);
    if (copy) memcpy(copy, text, *length + 1);
    return copy;
}

// A growable text buffer for files whose size depends on the process.
typedef struct {
    char *data;
    size_t length, cap;
} Text;

__attribute__((format(printf, 2, 3))) static int text_append(Text *text, const char *format, ...) {
    for (;;) {
        va_list args;
        va_start(args, format);
        int needed = vsnprintf(text->data + text->length, text->cap - text->length, format, args);
        va_end(args);
        if (needed < 0) return -1;
        if ((size_t)needed < text->cap - text->length) {
            text->length += (size_t)needed;
            return 0;
        }
        size_t cap = text->cap * 2 + (size_t)needed;
        char *grown = realloc(text->data, cap);
        if (!grown) return -1;
        text->data = grown;
        text->cap = cap;
    }
}

// `size` bytes, any bytes, at the end: 0, or -1 without memory.
static int text_add(Text *text, const void *bytes, size_t size) {
    if (size >= text->cap - text->length) {
        size_t cap = text->cap * 2 + size;
        char *grown = realloc(text->data, cap);
        if (!grown) return -1;
        text->data = grown;
        text->cap = cap;
    }
    memcpy(text->data + text->length, bytes, size);
    text->length += size;
    text->data[text->length] = 0;
    return 0;
}

static char *text_start(Text *text) {
    text->cap = 4096;
    text->length = 0;
    text->data = malloc(text->cap);
    if (text->data) text->data[0] = 0;
    return text->data;
}

static char *text_finish(Text *text, int failed, size_t *length) {
    if (failed) {
        free(text->data);
        return NULL;
    }
    *length = text->length;
    return text->data;
}

// The memory of the calling process: in a host process that runs several guest processes
// (refactor/22-single-process.md, section 15) the caller's own, not the one the file system was made
// with; that one without a caller.
static const GuestMemory *own_memory(const KernelProcFs *fs) {
    const KernelTask *task = kernel_current;
    return task && task->process && task->process->memory ? task->process->memory : fs->memory;
}

// Whether the caller is the process the file system was made with, whose executable it has
// (kernel_procfs_set_executable); another process of the same host process is known by what it
// published, as one in another host process.
static int made_for_caller(const KernelProcFs *fs) { return own_memory(fs) == fs->memory; }

static KernelFiles *proc_files(const KernelProcFs *fs);

static int describe_open_file(const KernelProcFs *fs, const KernelFiles *files, const GuestFdResource *resource,
                              char *out, size_t size) {
    int error = files ? kernel_files_describe_file(files, resource, out, size) : -LINUX_ENOENT;
    if (!error || error == KERNEL_RESTART_EXCLUSIVE) return error;
    if (resource->ops && resource->ops->describe && !resource->ops->describe(resource->metadata, out, size)) return 0;
    return fs && fs->describe_host_fd ? fs->describe_host_fd(*resource, out, size) : -LINUX_ENOENT;
}

static int map_line(Text *text, const KernelProcFs *fs, const KernelFiles *files, GuestRegion region, int stack) {
    GuestMapping mapping = region.mapping;
    // Decode the guest's Linux st_dev, even on hosts using another dev_t layout.
    unsigned major = (mapping.dev >> 8) & 0xfff;
    unsigned minor = (mapping.dev & 0xff) | ((mapping.dev >> 12) & 0xfff00);
    if (text_append(text, "%012llx-%012llx %c%c%c%c %08llx %02x:%02x %llu",
                    (unsigned long long)region.start.value, (unsigned long long)(region.start.value + region.size),
                    region.permissions & GUEST_READ ? 'r' : '-', region.permissions & GUEST_WRITE ? 'w' : '-',
                    region.permissions & GUEST_EXEC ? 'x' : '-', region.permissions & GUEST_SHARED ? 's' : 'p',
                    (unsigned long long)mapping.offset, major, minor, (unsigned long long)mapping.ino)) return -1;
    if (!mapping.file) return text_append(text, "%s\n", stack ? " [stack]" : "");
    char name[KERNEL_PATH_MAX];
    int error = describe_open_file(fs, files, guest_file_resource(mapping.file), name, sizeof(name));
    if (error == KERNEL_RESTART_EXCLUSIVE) return error;
    if (error) return text_append(text, "\n");
    // A newline is the only escaped character in a Linux maps pathname.
    const char *part = name, *newline;
    if (text_append(text, " ")) return -1;
    while ((newline = strchr(part, '\n'))) {
        if (text_append(text, "%.*s\\012", (int)(newline - part), part)) return -1;
        part = newline + 1;
    }
    return text_append(text, "%s\n", part);
}

// /proc/PID/maps of `memory`, whose mapped files `files` names (`fs`, when the process renders its
// own, names the host's files it has no path for).
static int maps(const KernelProcFs *fs, const GuestMemory *memory, const KernelFiles *files, char **data,
                size_t *length) {
    Text text;
    if (!text_start(&text)) return -LINUX_ENOMEM;
    int failed = 0;
    GuestRegion stack = memory ? memory->stack : (GuestRegion){0};
    for (const GuestRegion *r = memory ? guest_region_next(memory, NULL) : NULL; r && !failed;
         r = guest_region_next(memory, r)) {
        if (stack.size && stack.start.value < r->start.value) {
            failed = map_line(&text, fs, files, stack, 1);
            stack.size = 0;
        }
        int main_stack = memory->start_stack.value - r->start.value < r->size;
        if (!failed) failed = map_line(&text, fs, files, *r, main_stack);
    }
    if (stack.size && !failed) failed = map_line(&text, fs, files, stack, 1);
    *data = text_finish(&text, failed, length);
    if (failed == KERNEL_RESTART_EXCLUSIVE) return failed;
    return *data ? 0 : -LINUX_ENOMEM;
}


// What can be read of [start, end) of `memory`, as Linux's access_remote_vm reads /proc/PID/environ:
// up to the first byte the guest may not read.
static char *memory_text(const GuestMemory *memory, uint64_t start, uint64_t end, size_t *length) {
    size_t size = end > start && end - start <= (uint64_t)SIZE_MAX ? (size_t)(end - start) : 0;
    size = size ? guest_memory_prefix(memory, (GuestAddress){start}, size, GUEST_READ) : 0;
    char *data = malloc(size ? size : 1);
    if (!data) return NULL;
    if (size && guest_copy_in(memory, start, data, size)) size = 0;
    *length = size;
    return data;
}

static int render_fdinfo(GuestMachine machine, GuestFdTable *table, int32_t pid, int fd, char *out, size_t capacity);
enum { FDINFO_TEXT = 256 }; // the longest fdinfo text
#define FDINFO_DIRECTORY_MODE 0040555u

// `pid` and `machine`: the process's, for fdinfo.
static int private_file(const KernelProcFs *fs, int32_t pid, GuestMachine machine, const GuestMemory *memory,
                        const KernelFiles *files, uint32_t request, char **data, size_t *length) {
    *data = NULL;
    *length = 0;
    char path[KERNEL_PATH_MAX];
    int error;
    KernelProcPrivate what = (KernelProcPrivate)(request & KERNEL_PROC_PRIVATE_KIND);
    uint32_t argument = request >> KERNEL_PROC_PRIVATE_ARGUMENT_SHIFT;
    if (what != KERNEL_PROC_PRIVATE_FDINFO && argument) return -LINUX_EINVAL;
    switch (what) {
    case KERNEL_PROC_PRIVATE_MAPS: return maps(fs, memory, files, data, length);
    case KERNEL_PROC_PRIVATE_ENVIRON:
        *data = memory ? memory_text(memory, memory->program.env_start, memory->program.env_end, length)
                       : copy_bytes("", 0, length);
        break;
    case KERNEL_PROC_PRIVATE_AUXV:
        if (memory && memory->program.auxv_words) {
            *data = copy_bytes(memory->program.auxv, memory->program.auxv_words * sizeof(uint64_t), length);
        } else {
            // No program the loader started (a restored process, say): AT_PAGESZ, AT_CLKTCK, AT_NULL.
            uint64_t auxv[6] = {0}, *end = auxv;
            if (memory) *end++ = 6, *end++ = memory->page_size;
            *end++ = 17;
            *end++ = KERNEL_USER_HZ;
            *data = copy_bytes(auxv, (size_t)(end + 2 - auxv) * sizeof(*auxv), length);
        }
        break;
    case KERNEL_PROC_PRIVATE_CWD:
        if (!files || !files->fs->cwd.mount) return -LINUX_ENOENT;
        *data = copy_bytes(files->fs->cwd.path, strlen(files->fs->cwd.path) + 1, length);
        break;
    case KERNEL_PROC_PRIVATE_ROOT:
        if (!files) return -LINUX_ENOENT;
        error = kernel_files_root_name(files, path, sizeof(path));
        if (error < 0) return error;
        *data = copy_bytes(path, (size_t)error, length);
        break;
    case KERNEL_PROC_PRIVATE_FDINFO: {
        if (!files || argument >= GUEST_FD_LIMIT) return -LINUX_ENOENT;
        char text[FDINFO_TEXT];
        error = render_fdinfo(machine, files->table, pid, (int)argument, text, sizeof(text));
        if (error < 0) return error;
        *data = copy_bytes(text, (size_t)error, length);
        break;
    }
    default: return -LINUX_EINVAL;
    }
    return *data ? 0 : -LINUX_ENOMEM;
}

int kernel_procfs_private(const KernelProcess *process, uint32_t request, char **data, size_t *length) {
    return private_file(NULL, process->pid, process->machine, process->memory, process->files, request, data, length);
}

static char *cpuinfo(const KernelProcFs *fs, size_t *length) {
    Text text;
    if (!text_start(&text)) return NULL;
    int failed = 0;
    GuestMachine machine = (kernel_current && kernel_current->process) ? kernel_current->process->machine : fs->machine;
    int aarch64 = machine == GUEST_AARCH64;
    const char *features = (fs->cpu_features && machine == fs->machine) ? fs->cpu_features
                           : aarch64                                    ? "fp asimd aes pmull sha1 sha2 crc32"
                                                                        : "fpu sse sse2 ssse3 sse4_1 sse4_2 popcnt";
    // x86-64: the vendor CPUID leaf 0 shows the guest, and leaf 1's family, model and stepping
    // when the model has them (abi/cpu_model.h), decoded as Linux does.
    const GuestCpuModel *model = fs->cpu && fs->cpu->machine == (uint16_t)machine ? fs->cpu : NULL;
    const char *vendor = guest_cpu_vendor_name(guest_cpu_vendor(model));
    uint32_t signature = model ? model->signature : 0;
    unsigned family = signature >> 8 & 0xf, number = signature >> 4 & 0xf;
    if (family == 0xf) family += signature >> 20 & 0xff;
    if (family >= 6) number += (signature >> 16 & 0xf) << 4;
    char identity[96] = "";
    if (signature)
        snprintf(identity, sizeof(identity), "cpu family\t: %u\nmodel\t\t: %u\n", family, number);
    char stepping[32] = "";
    if (signature) snprintf(stepping, sizeof(stepping), "stepping\t: %u\n", signature & 0xf);
    for (int cpu = 0; cpu < kernel_online_cpus() && !failed; ++cpu)
        failed = aarch64
            ? text_append(&text, "processor\t: %d\nBogoMIPS\t: 48.00\nFeatures\t: %s\n"
                                 "CPU implementer\t: 0x41\nCPU architecture: 8\n\n", cpu, features)
            : text_append(&text, "processor\t: %d\nvendor_id\t: %s\n%smodel name\t: VMIA Virtual x86_64 CPU\n%s"
                                 "cpu MHz\t\t: 3000.000\nflags\t\t: %s\n\n", cpu, vendor, identity, stepping, features);
    return text_finish(&text, failed, length);
}

static char *uptime(size_t *length) {
    double seconds = (double)kernel_clock_boottime_ns() / 1e9;
    char line[64];
    snprintf(line, sizeof(line), "%.2f %.2f\n", seconds, seconds * 4.0);
    return copy_text(line, length);
}

// The types accepted by mount(2), from its registry. Bind mounts have no type of their own.
static char *filesystems(size_t *length) {
    Text text;
    if (!text_start(&text)) return NULL;
    int failed = 0;
    for (uint32_t i = 0; !failed; ++i) {
        const KernelFsType *type = kernel_fs_registered_type_at(i);
        if (!type) break;
        if (type->name) failed = text_append(&text, "%s%s\n", type->nodev ? "nodev\t" : "", type->name);
    }
    return text_finish(&text, failed, length);
}

// The character devices' majors, as Linux's /proc/devices names them: those of the devices
// devfs, the terminals (core/tty/pty.h), the misc devices (/dev/fuse, the binder and ashmem
// devices, /dev/net/tun), the camera (core/instance/camera.h) and the GPU have. No block device.
static char *devices(size_t *length) {
    static const struct {
        unsigned major;
        const char *name;
    } character[] = {
        {1, "mem"}, {5, "/dev/tty"}, {5, "/dev/console"}, {KERNEL_PTMX_MAJOR, "/dev/ptmx"},
        {KERNEL_FUSE_DEVICE_MAJOR, "misc"}, {81, "video4linux"}, {KERNEL_PTS_MAJOR, "pts"}, {226, "drm"},
    };
    Text text;
    if (!text_start(&text)) return NULL;
    int failed = text_append(&text, "Character devices:\n");
    for (size_t i = 0; i < sizeof(character) / sizeof(character[0]) && !failed; ++i)
        failed = text_append(&text, "%3u %s\n", character[i].major, character[i].name);
    if (!failed) failed = text_append(&text, "\nBlock devices:\n");
    return text_finish(&text, failed, length);
}

// A random (version 4) UUID, a new one each time the file is opened, as Linux's.
static char *random_uuid(size_t *length) {
    unsigned char b[16];
    if (host_random_bytes(b, sizeof(b))) return NULL;
    b[6] = (unsigned char)((b[6] & 0x0f) | 0x40);
    b[8] = (unsigned char)((b[8] & 0x3f) | 0x80);
    char line[40];
    snprintf(line, sizeof(line), "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x\n",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
    return copy_text(line, length);
}

static const struct {
    const char *name;
    uint64_t ino;
    const char *text;
} fixed_files[] = {
    {"version", 1004, "Linux version 6.6.0-vmia (gcc 14.2.0) #1 SMP\n"},
    {"loadavg", 1005, "0.05 0.05 0.05 1/16 1\n"},
    {"stat", 1006, "cpu  100 0 100 10000 0 0 0 0 0 0\ncpu0 25 0 25 2500 0 0 0 0 0 0\nbtime 1700000000\n"},
    {"sys/fs/inotify/max_user_watches", 1007, "524288\n"},
    {"sys/fs/inotify/max_user_instances", 1008, "1024\n"},
    // Hard links to another user's file are refused as Linux's protected_hardlinks refuses them
    // (kernel_cred_may_link), always.
    {"sys/fs/protected_hardlinks", 1015, "1\n"},
    // System V IPC's limits (core/ipc/sysvipc.h), Linux's defaults; read only.
    {"sys/kernel/shmmax", 1020, "18446744073692774399\n"},
    {"sys/kernel/shmall", 1021, "18446744073692774399\n"},
    {"sys/kernel/shmmni", 1022, "4096\n"},
    {"sys/kernel/shm_rmid_forced", 1023, "0\n"},
    {"sys/kernel/msgmax", 1024, "8192\n"},
    {"sys/kernel/msgmnb", 1025, "16384\n"},
    {"sys/kernel/msgmni", 1026, "32000\n"},
    {"sys/kernel/sem", 1027, "32000\t1024000000\t500\t32000\n"},
    // The process table's ids (core/instance/process_table.h): 1 .. pid_max - 1, then around.
    {"sys/kernel/pid_max", 1028, "32768\n"},
    // A socket's buffers (core/net): what SO_SNDBUF and SO_RCVBUF start at, and the most a set
    // asks for before Linux doubles it. Programs read these to size their buffers; read only.
    {"sys/net/core/rmem_default", 1029, "212992\n"},
    {"sys/net/core/wmem_default", 1030, "212992\n"},
    {"sys/net/core/rmem_max", 1031, "212992\n"},
    {"sys/net/core/wmem_max", 1032, "212992\n"},
    // The capabilities the kernel knows (core/task/cred.h) and the id an unmapped user or group shows
    // as (core/instance/user_namespace.h). randomize_va_space is a setting (sysctl_names).
    {"sys/kernel/cap_last_cap", 1033, "40\n"},
    {"sys/kernel/overflowuid", 1034, "65534\n"},
    {"sys/kernel/overflowgid", 1035, "65534\n"},
    // Linux's defaults, read only. vmia keeps no count of a process's mappings to refuse one past
    // max_map_count, and no window starts below mmap_min_addr (the Linux worker's starts there).
    {"sys/vm/max_map_count", 1037, "65530\n"},
    {"sys/vm/mmap_min_addr", 1038, "65536\n"},
    {"sys/vm/overcommit_memory", 1039, "0\n"},
    // POSIX message queues' limits (core/ipc/mqueue.h), Linux's defaults; read only.
    {"sys/fs/mqueue/queues_max", 1060, "256\n"},
    {"sys/fs/mqueue/msg_max", 1061, "10\n"},
    {"sys/fs/mqueue/msgsize_max", 1062, "8192\n"},
    {"sys/fs/mqueue/msg_default", 1063, "10\n"},
    {"sys/fs/mqueue/msgsize_default", 1064, "8192\n"},
    {"cmdline", 1011, "vmia\n"},
};
_Static_assert(KERNEL_CAP_LAST == 40, "/proc/sys/kernel/cap_last_cap shows KERNEL_CAP_LAST");
_Static_assert(KERNEL_OVERFLOW_ID == 65534, "/proc/sys/kernel/overflow[ug]id show KERNEL_OVERFLOW_ID");
_Static_assert(KERNEL_MQ_QUEUES == 256 && KERNEL_MQ_MSG_MAX == 10 && KERNEL_MQ_MSGSIZE_MAX == 8192,
               "/proc/sys/fs/mqueue shows core/ipc/mqueue.h's limits");
_Static_assert(KERNEL_PID_MAX == 32768, "/proc/sys/kernel/pid_max shows KERNEL_PID_MAX");
_Static_assert(KERNEL_INET_BUFFER_MAX == 212992, "/proc/sys/net/core/[rw]mem_max show KERNEL_INET_BUFFER_MAX");

enum { SYSCTL_MMAP_RND, SYSCTL_MMAP_COMPAT, SYSCTL_KPTR_RESTRICT, SYSCTL_RANDOMIZE_VA, SYSCTL_DMESG_RESTRICT,
       SYSCTL_DISABLE_IPV6, SYSCTL_USE_TEMPADDR, SYSCTL_TCP_RMEM, SYSCTL_TCP_WMEM,
       SYSCTL_ARP_RETRANS, SYSCTL_ARP_UCAST, SYSCTL_ND_RETRANS, SYSCTL_ND_UCAST, SYSCTL_LIMIT };
static const char *const sysctl_names[SYSCTL_LIMIT] = {
    "sys/vm/mmap_rnd_bits", "sys/vm/mmap_rnd_compat_bits", "sys/kernel/kptr_restrict",
    "sys/kernel/randomize_va_space", "sys/kernel/dmesg_restrict",
    "sys/net/ipv6/conf/eth0/disable_ipv6", "sys/net/ipv6/conf/eth0/use_tempaddr",
    "sys/net/ipv4/tcp_rmem", "sys/net/ipv4/tcp_wmem",
    "sys/net/ipv4/neigh/eth0/retrans_time_ms", "sys/net/ipv4/neigh/eth0/ucast_solicit",
    "sys/net/ipv6/neigh/eth0/retrans_time_ms", "sys/net/ipv6/neigh/eth0/ucast_solicit",
};

typedef struct {
    Instance *instance;
    unsigned setting, flags;
    size_t position;
    KernelAslrRange aslr;
    int randomized;
} ProcSysctl;

static int proc_sysctl_find(const KernelProcFs *fs, const char *path) {
    if (!fs->instance) return -1;
    for (int i = 0; i < SYSCTL_LIMIT; ++i) {
        if (strcmp(path, sysctl_names[i])) continue;
        if (i == SYSCTL_TCP_RMEM || i == SYSCTL_TCP_WMEM)
            return fs->instance->unix_sockets && fs->instance->unix_sockets->area ? i : -1;
        if (i >= SYSCTL_DISABLE_IPV6) return fs->instance->netlink ? i : -1;
        if (i == SYSCTL_MMAP_RND) return fs->instance->mmap_rnd_bits ? i : -1;
        if (i == SYSCTL_MMAP_COMPAT) return fs->instance->mmap_rnd_compat_bits ? i : -1;
        if (i == SYSCTL_DMESG_RESTRICT) return fs->instance->kmsg ? i : -1;
        return i;
    }
    return -1;
}

// Whether the guest's memory layout is randomized: macOS's 4 KiB window places a program's
// mappings by vm.mmap_rnd_bits at each exec (host/darwin/window_memory.c). Everywhere else core
// places memory where its layout says (core/mm/mm.h), the same on every run, as Linux does with
// kernel.randomize_va_space 0; the ASLR sysctls are then the instance's policy, held and shown as
// Linux holds them, which nothing applies.
static int layout_randomized(const KernelProcFs *fs) {
    return fs->memory && fs->memory->window && fs->memory->window->subpages;
}

static KernelAslrRange guest_aslr_range(const KernelProcFs *fs) {
    GuestMachine machine = kernel_current && kernel_current->process ? kernel_current->process->machine : fs->machine;
    return kernel_aslr_range(machine == GUEST_AARCH64);
}

static void proc_sysctl_status(unsigned setting, KernelStat *out) {
    *out = (KernelStat){.ino = 1040 + setting, .mode = 0100644, .nlink = 1, .blksize = 4096};
}

static int proc_sysctl_stat(void *object, KernelStat *out) {
    proc_sysctl_status(((ProcSysctl *)object)->setting, out);
    return 0;
}

static _Atomic int32_t *proc_neighbor_parameter(const ProcSysctl *file) {
    KernelNetlinkShared *table = file->instance->netlink;
    switch (file->setting) {
    case SYSCTL_ARP_RETRANS: return &table->uplink_neigh[0].retrans_ms;
    case SYSCTL_ARP_UCAST: return &table->uplink_neigh[0].ucast_solicit;
    case SYSCTL_ND_RETRANS: return &table->uplink_neigh[1].retrans_ms;
    case SYSCTL_ND_UCAST: return &table->uplink_neigh[1].ucast_solicit;
    default: return NULL;
    }
}

static int32_t proc_sysctl_get(const ProcSysctl *file) {
    _Atomic int32_t *neighbor = proc_neighbor_parameter(file);
    if (neighbor) return atomic_load(neighbor);
    switch (file->setting) {
    case SYSCTL_DISABLE_IPV6: return atomic_load(&file->instance->netlink->uplink_disable_ipv6);
    case SYSCTL_USE_TEMPADDR: return atomic_load(&file->instance->netlink->uplink_use_tempaddr);
    case SYSCTL_MMAP_RND: {
        unsigned bits = atomic_load(file->instance->mmap_rnd_bits);
        return (int32_t)(bits ? bits : file->aslr.min);
    }
    case SYSCTL_MMAP_COMPAT: {
        unsigned bits = atomic_load(file->instance->mmap_rnd_compat_bits);
        return (int32_t)(bits ? bits : file->aslr.compat_min);
    }
    case SYSCTL_RANDOMIZE_VA: return file->randomized ? 2 : 0;
    case SYSCTL_DMESG_RESTRICT: return (int32_t)kernel_kmsg_dmesg_restrict(file->instance);
    // Procfs never exposes guest kernel addresses, which fixes the kptr policy at 2.
    default: return 2;
    }
}

static _Atomic uint32_t *tcp_vector(const ProcSysctl *file) {
    if (file->setting == SYSCTL_TCP_RMEM) return file->instance->unix_sockets->area->tcp_rmem;
    if (file->setting == SYSCTL_TCP_WMEM) return file->instance->unix_sockets->area->tcp_wmem;
    return NULL;
}

// proc_dointvec_minmax with SYSCTL_ONE. A short vector replaces its prefix. Values
// before an invalid token are already committed, as in Linux's per-integer conversion.
static int64_t tcp_vector_write(ProcSysctl *file, _Atomic uint32_t *values, const char *buf, size_t len) {
    if (file->position) {
        file->position += len;
        return (int64_t)len;
    }
    size_t pos = 0;
    for (unsigned i = 0; i < 3; ++i) {
        while (pos < len && isspace((unsigned char)buf[pos])) ++pos;
        if (pos == len) {
            if (!i) return -LINUX_EINVAL;
            break;
        }
        char token[22];
        size_t start = pos;
        while (pos < len && !isspace((unsigned char)buf[pos])) {
            if (pos - start == sizeof(token) - 1) return -LINUX_EINVAL;
            token[pos - start] = buf[pos];
            ++pos;
        }
        token[pos - start] = 0;
        if (!isdigit((unsigned char)token[0])) return -LINUX_EINVAL;
        char *end;
        unsigned long n = strtoul(token, &end, 0);
        if (end != token + (pos - start) || !n || n > INT32_MAX) return -LINUX_EINVAL;
        atomic_store(values + i, (uint32_t)n);
    }
    while (pos < len && isspace((unsigned char)buf[pos])) ++pos;
    file->position = pos;
    return (int64_t)pos;
}

static int64_t proc_sysctl_read(void *object, void *buffer, size_t length, unsigned flags) {
    (void)flags;
    ProcSysctl *file = object;
    if ((file->flags & KOPEN_ACCMODE) == KOPEN_WRONLY) return -LINUX_EBADF;
    char value[40];
    _Atomic uint32_t *v = tcp_vector(file);
    if (v && file->position) return 0;
    size_t size = v ? (size_t)snprintf(value, sizeof(value), "%u\t%u\t%u\n",
                                       atomic_load(v), atomic_load(v + 1), atomic_load(v + 2))
                    : (size_t)snprintf(value, sizeof(value), "%d\n", proc_sysctl_get(file));
    if (file->position >= size) return 0;
    if (length > size - file->position) length = size - file->position;
    memcpy(buffer, value + file->position, length);
    file->position += length;
    return (int64_t)length;
}

static int64_t proc_sysctl_write(void *object, const void *bytes, size_t length, unsigned flags) {
    (void)flags;
    ProcSysctl *file = object;
    if (!(file->flags & KOPEN_ACCMODE)) return -LINUX_EBADF;
    int capability = file->setting >= SYSCTL_DISABLE_IPV6 ? KERNEL_CAP_NET_ADMIN : KERNEL_CAP_SYS_ADMIN;
    if (!kernel_cred_capable(kernel_cred_current(), capability)) return -LINUX_EPERM;
    if (!length) return 0;
    _Atomic uint32_t *v = tcp_vector(file);
    if (v) return tcp_vector_write(file, v, bytes, length);
    char value[16];
    if (file->position || length >= sizeof(value)) return -LINUX_EINVAL;
    memcpy(value, bytes, length);
    value[length] = 0;
    char *end;
    long number = strtol(value, &end, 10);
    if (end == value || number < INT32_MIN || number > INT32_MAX) return -LINUX_EINVAL;
    end += strspn(end, " \t\r\n");
    if (end != value + length) return -LINUX_EINVAL;
    _Atomic int32_t *neighbor = proc_neighbor_parameter(file);
    if (neighbor) {
        if (number < 0) return -LINUX_EINVAL;
        atomic_store(neighbor, (int32_t)number);
    } else if (file->setting == SYSCTL_DISABLE_IPV6) {
        if (number != 0 && number != 1) return -LINUX_EINVAL;
        atomic_store(&file->instance->netlink->uplink_disable_ipv6, (uint32_t)number);
    } else if (file->setting == SYSCTL_USE_TEMPADDR) {
        // RFC 4941 preference for future autoconfiguration. No SLAAC prefix is advertised.
        atomic_store(&file->instance->netlink->uplink_use_tempaddr, (int32_t)number);
    } else if (file->setting == SYSCTL_MMAP_RND) {
        if (number < (long)file->aslr.min || number > (long)file->aslr.max) return -LINUX_EINVAL;
        atomic_store(file->instance->mmap_rnd_bits, (uint32_t)number);
    } else if (file->setting == SYSCTL_MMAP_COMPAT) {
        if (number < (long)file->aslr.compat_min || number > (long)file->aslr.compat_max) return -LINUX_EINVAL;
        atomic_store(file->instance->mmap_rnd_compat_bits, (uint32_t)number);
    } else if (file->setting == SYSCTL_DMESG_RESTRICT) { // proc_dointvec_minmax_sysadmin, 0 to 1
        if (number != 0 && number != 1) return -LINUX_EINVAL;
        kernel_kmsg_set_dmesg_restrict(file->instance, (unsigned)number);
    } else if (number != proc_sysctl_get(file)) {
        return -LINUX_EINVAL;
    }
    file->position += length;
    return (int64_t)length;
}

static int64_t proc_seek_position(size_t *position, int64_t offset, int whence) {
    if (whence == 1) {
        if (offset > INT64_MAX - (int64_t)*position) return -LINUX_EINVAL;
        offset += (int64_t)*position;
    } else if (whence != 0) {
        return -LINUX_EINVAL;
    }
    if (offset < 0 || (uint64_t)offset > SIZE_MAX) return -LINUX_EINVAL;
    *position = (size_t)offset;
    return offset;
}

static int64_t proc_sysctl_seek(void *object, int64_t offset, int whence) {
    return proc_seek_position(&((ProcSysctl *)object)->position, offset, whence);
}

static int proc_sysctl_flags(void *object) { return (int)((ProcSysctl *)object)->flags; }

static const KernelFileOps proc_sysctl_ops = {
    .scope = KSCOPE_PROCESS, .get_flags = proc_sysctl_flags, .stat = proc_sysctl_stat,
    .read = proc_sysctl_read, .write = proc_sysctl_write, .lseek = proc_sysctl_seek, .close = free,
};

static int proc_sysctl_open(KernelProcFs *fs, unsigned setting, uint64_t flags, KernelOpened *out) {
    if (flags & KOPEN_DIRECTORY) return -LINUX_ENOTDIR;
    ProcSysctl *file = malloc(sizeof(*file));
    if (!file) return -LINUX_ENOMEM;
    *file = (ProcSysctl){.instance = fs->instance, .setting = setting, .flags = (unsigned)flags,
                         .aslr = guest_aslr_range(fs), .randomized = layout_randomized(fs)};
    *out = (KernelOpened){.resource = {.kind = GUEST_FILE_KERNEL, .ops = &proc_sysctl_ops, .metadata = file}};
    return 0;
}

// PSI measures time spent in guest reclaim, not host load or time off CPU.
// A guest whose memory has no pager of the instance's (every engine but ESP32's swap) has no swap
// pager, direct reclaim or reclaim workers: nothing in the instance reclaims (the host's paging of
// the worker's memory is the host's, as its CPU queueing is). Its stall totals stay zero, so an
// armed trigger cannot generate POLLPRI. Do not advertise this model for a pager that can actually
// stall.
static int resident_pressure(const KernelProcFs *fs) {
    return fs->memory && !fs->memory->swap;
}

typedef struct {
    KernelWaiterQueue wait;
    unsigned flags;
    int privileged;
    Instance *instance;
    _Atomic int armed;
    size_t position;
} MemoryPressure;

static int pressure_stat(void *object, KernelStat *out) {
    Instance *instance = object ? ((MemoryPressure *)object)->instance : NULL;
    *out = (KernelStat){.ino = 1601, .mode = 0100666, .nlink = 1, .blksize = 4096};
    if (instance && instance->pressure_attr) {
        kernel_ptable_lock_word(instance->processes, &instance->power->lock);
        KernelAttribute a = *instance->pressure_attr;
        kernel_ptable_unlock_word(&instance->power->lock);
        if (a.changed) {
            out->uid = a.uid;
            out->gid = a.gid;
            out->mode = 0100000 | a.mode;
        } else if (instance->psi_legacy) out->mode = 0100444;
    }
    return 0;
}

static int64_t pressure_read(void *object, void *buffer, size_t length, unsigned flags) {
    (void)flags;
    MemoryPressure *file = object;
    static const char report[] = "some avg10=0.00 avg60=0.00 avg300=0.00 total=0\n"
                                 "full avg10=0.00 avg60=0.00 avg300=0.00 total=0\n";
    if (file->position >= sizeof(report) - 1) return 0;
    size_t available = sizeof(report) - 1 - file->position;
    if (length > available) length = available;
    memcpy(buffer, report + file->position, length);
    file->position += length;
    return (int64_t)length;
}

static int64_t pressure_write(void *object, const void *bytes, size_t length, unsigned flags) {
    (void)flags;
    MemoryPressure *file = object;
    if (!length) return 0;
    if (atomic_load(&file->armed)) return -LINUX_EBUSY;
    char line[32];
    size_t n = length < sizeof(line) - 1 ? length : sizeof(line) - 1;
    memcpy(line, bytes, n);
    line[n] = 0;
    unsigned threshold, window;
    if (sscanf(line, "some %u %u", &threshold, &window) != 2 &&
        sscanf(line, "full %u %u", &threshold, &window) != 2) return -LINUX_EINVAL;
    // The old ABI uses file permissions and a 500 ms minimum. Modern
    // unprivileged monitors run at the 2 s averaging cadence.
    int legacy = file->instance && file->instance->psi_legacy;
    int error = 0;
    if (!threshold || threshold > window || window > 10000000 ||
        (legacy ? window < 500000 : (!file->privileged && window % 2000000))) error = -LINUX_EINVAL;
    else if (atomic_exchange(&file->armed, 1)) error = -LINUX_EBUSY;
    if (kernel_current && kernel_current->record.log)
        record_ipc(kernel_current, REC_PSI, window, 0, 0, 0, 0, threshold, error,
                   (line[0] == 'f') | (file->privileged << 1) | (legacy << 2));
    if (error) return error;
    return (int64_t)length;
}

static int64_t pressure_seek(void *object, int64_t offset, int whence) {
    return proc_seek_position(&((MemoryPressure *)object)->position, offset, whence);
}

static uint32_t pressure_poll(void *object) {
    MemoryPressure *file = object;
    return GUEST_EVENT_DEFAULT_POLL | (atomic_load(&file->armed) ? 0 : GUEST_EVENT_ERR | GUEST_EVENT_PRI);
}

static KernelWaiterQueue *pressure_wait(void *object, int for_write) {
    return for_write ? NULL : &((MemoryPressure *)object)->wait;
}

static int pressure_after_fork(void *object, int in_child) {
    if (in_child) kernel_wq_forked(&((MemoryPressure *)object)->wait);
    return 0;
}

static int pressure_flags(void *object) { return (int)((MemoryPressure *)object)->flags; }

static void pressure_close(void *object) {
    MemoryPressure *file = object;
    kernel_wq_destroy(&file->wait);
    free(file);
}

static int pressure_chown(void *context, KernelFsNode dir, const char *path, uint32_t uid,
                          uint32_t gid, uint32_t mode, int nofollow) {
    (void)nofollow;
    KernelProcFs *fs = kernel_procfs_process(context);
    char full[KERNEL_PATH_MAX];
    int error = kernel_generated_path(dir, path, full, sizeof(full));
    if (error) return error;
    Instance *i = fs->instance;
    if (!i || !i->pressure_attr || !resident_pressure(fs) || strcmp(full, "pressure/memory")) return -LINUX_EPERM;
    kernel_ptable_lock_word(i->processes, &i->power->lock);
    KernelAttribute *a = i->pressure_attr;
    if (uid != UINT32_MAX) a->uid = uid;
    if (gid != UINT32_MAX) a->gid = gid;
    a->mode = mode & 07777;
    a->changed = 1;
    kernel_ptable_unlock_word(&i->power->lock);
    return 0;
}

static int pressure_chmod(void *fs, KernelFsNode dir, const char *path, uint32_t mode, int nofollow) {
    return pressure_chown(fs, dir, path, UINT32_MAX, UINT32_MAX, mode, nofollow);
}

static int pressure_fchmod(void *object, uint32_t mode) {
    MemoryPressure *f = object;
    Instance *i = f->instance;
    if (!i || !i->pressure_attr) return -LINUX_EPERM;
    kernel_ptable_lock_word(i->processes, &i->power->lock);
    i->pressure_attr->mode = mode & 07777;
    i->pressure_attr->changed = 1;
    kernel_ptable_unlock_word(&i->power->lock);
    return 0;
}

static int pressure_open(Instance *instance, uint64_t flags, KernelOpened *out) {
    static const KernelFileOps pressure_ops = {
        .scope = KSCOPE_PROCESS, .get_flags = pressure_flags, .stat = pressure_stat, .chmod = pressure_fchmod,
        .read = pressure_read, .write = pressure_write, .lseek = pressure_seek,
        .poll_mask = pressure_poll, .wait_queue = pressure_wait,
        .after_fork = pressure_after_fork, .close = pressure_close,
    };
    if (flags & KOPEN_DIRECTORY) return -LINUX_ENOTDIR;
    MemoryPressure *file = calloc(1, sizeof(*file));
    if (!file) return -LINUX_ENOMEM;
    file->flags = (unsigned)flags;
    file->instance = instance;
    file->privileged = kernel_cred_capable(kernel_cred_current(), KERNEL_CAP_SYS_RESOURCE);
    kernel_wq_init(&file->wait);
    atomic_init(&file->armed, 0);
    *out = (KernelOpened){.resource = {.kind = GUEST_FILE_KERNEL, .ops = &pressure_ops, .metadata = file}};
    return 0;
}

// /proc/kmsg: the instance's log as syslog(2)'s READ gives it (core/fs/kmsg.h), one reader for all
// its opens: a read takes what it returns. Opening it needs CAP_SYSLOG (or CAP_SYS_ADMIN), as
// Linux's kmsg_open; a read waits for a record unless O_NONBLOCK.
typedef struct {
    Instance *instance;
    unsigned flags;
    KernelWakeWatch watch; // of the log's wake point
} ProcKmsg;

static void proc_kmsg_status(KernelStat *out) {
    *out = (KernelStat){.ino = 1016, .mode = 0100400, .nlink = 1, .blksize = 4096};
}

static int proc_kmsg_stat(void *object, KernelStat *out) {
    (void)object;
    proc_kmsg_status(out);
    return 0;
}

static int64_t proc_kmsg_read(void *object, void *buffer, size_t length, unsigned flags) {
    (void)flags;
    ProcKmsg *file = object;
    if ((file->flags & KOPEN_ACCMODE) == KOPEN_WRONLY) return -LINUX_EBADF;
    if (!length) return 0;
    kernel_wake_arm(file->instance->wake, file->watch.point); // before looking (core/event/wake.h)
    return kernel_kmsg_syslog(file->instance, KERNEL_SYSLOG_READ, buffer, length, 1);
}

static int64_t proc_kmsg_write(void *object, const void *bytes, size_t length, unsigned flags) {
    (void)object, (void)bytes, (void)length, (void)flags;
    return -LINUX_EINVAL; // no write operation: Linux's VFS says EINVAL
}

static uint32_t proc_kmsg_poll(void *object) {
    ProcKmsg *file = object;
    kernel_wake_arm(file->instance->wake, file->watch.point);
    return kernel_kmsg_syslog(file->instance, KERNEL_SYSLOG_SIZE_UNREAD, NULL, 0, 1) > 0
               ? GUEST_EVENT_IN | GUEST_EVENT_RDNORM : 0;
}

static KernelWaiterQueue *proc_kmsg_wait(void *object, int for_write) {
    return for_write ? NULL : &((ProcKmsg *)object)->watch.queue;
}

// A thread of the parent that waited on the file as it forked is not in the child.
static int proc_kmsg_after_fork(void *object, int in_child) {
    if (in_child) kernel_wq_forked(&((ProcKmsg *)object)->watch.queue);
    return 0;
}

static int proc_kmsg_flags(void *object) { return (int)((ProcKmsg *)object)->flags; }

static int proc_kmsg_set_flags(void *object, unsigned flags) {
    ProcKmsg *file = object;
    file->flags = (file->flags & ~(unsigned)KOPEN_NONBLOCK) | (flags & KOPEN_NONBLOCK);
    return 0;
}

static void proc_kmsg_close(void *object) {
    ProcKmsg *file = object;
    kernel_wake_unwatch(file->instance->wake, &file->watch);
    free(file);
}

static int proc_kmsg_open(Instance *instance, uint64_t flags, KernelOpened *out) {
    static const KernelFileOps proc_kmsg_ops = {
        .scope = KSCOPE_PROCESS, .get_flags = proc_kmsg_flags, .set_flags = proc_kmsg_set_flags,
        .stat = proc_kmsg_stat, .read = proc_kmsg_read, .write = proc_kmsg_write, .poll_mask = proc_kmsg_poll,
        .wait_queue = proc_kmsg_wait, .after_fork = proc_kmsg_after_fork, .close = proc_kmsg_close,
    };
    if (flags & KOPEN_DIRECTORY) return -LINUX_ENOTDIR;
    const KernelCredentials *cred = kernel_cred_current();
    int privileged = kernel_cred_capable(cred, KERNEL_CAP_SYSLOG) || kernel_cred_capable(cred, KERNEL_CAP_SYS_ADMIN);
    int error = kernel_kmsg_syslog_allowed(instance, KERNEL_SYSLOG_OPEN, privileged, 1);
    if (error) return error;
    ProcKmsg *file = calloc(1, sizeof(*file));
    if (!file) return -LINUX_ENOMEM;
    file->instance = instance;
    file->flags = (unsigned)flags;
    kernel_wake_watch(instance->wake, &file->watch, kernel_kmsg_point(instance));
    *out = (KernelOpened){.resource = {.kind = GUEST_FILE_KERNEL, .ops = &proc_kmsg_ops, .metadata = file}};
    return 0;
}

// Android's legacy xt_qtaguid ABI. The socket layer has no dependency on procfs.
enum { QTAG_STATS_GID = 3006, QTAG_ACCT_GID = 3007 };
#define QTAG_DIR "net/xt_qtaguid"
enum { QTAG_ALL = 1221, QTAG_FMT, QTAG_STATS, QTAG_CTRL };

static int traffic_line(Text *text, const KernelNetTraffic *traffic) {
    KernelNetCount rx = kernel_net_total(traffic, KNET_RX), tx = kernel_net_total(traffic, KNET_TX);
    return text_append(text, " %llu %llu %llu %llu", (unsigned long long)rx.bytes, (unsigned long long)rx.units,
                       (unsigned long long)tx.bytes, (unsigned long long)tx.units);
}

static int traffic_detail(Text *text, const KernelNetTraffic *traffic) {
    if (traffic_line(text, traffic)) return -1;
    for (unsigned d = 0; d < KNET_DIRECTIONS; d++) {
        const KernelNetCount *flow = traffic->flow[d];
        if (text_append(text, " %llu %llu %llu %llu 0 0",
                        (unsigned long long)flow[KNET_TCP].bytes, (unsigned long long)flow[KNET_TCP].units,
                        (unsigned long long)flow[KNET_UDP].bytes, (unsigned long long)flow[KNET_UDP].units)) return -1;
    }
    return text_append(text, "\n");
}

static int traffic_present(const KernelNetTraffic *traffic) {
    return kernel_net_total(traffic, KNET_RX).units || kernel_net_total(traffic, KNET_TX).units;
}

static char *qtag_report(Instance *instance, unsigned kind, size_t *length) {
    Text text;
    if (!text_start(&text)) return NULL;
    KernelNetTraffic totals[KNET_INTERFACES];
    KernelNetRow *rows = kind == QTAG_STATS ? malloc(sizeof(*rows) * KNET_ACCOUNTS) : NULL;
    if (kind == QTAG_STATS && !rows) return text_finish(&text, 1, length);
    unsigned count = kernel_net_snapshot(instance, totals, rows, NULL);
    const KernelCredentials *cred = kernel_cred_current();
    int read_all = !cred->fsuid || kernel_cred_in_group(cred, QTAG_STATS_GID);
    int failed = 0;
    if (kind != QTAG_ALL)
        failed = text_append(&text, "%s rx_tcp_bytes rx_tcp_packets rx_udp_bytes rx_udp_packets rx_other_bytes"
                             " rx_other_packets tx_tcp_bytes tx_tcp_packets tx_udp_bytes tx_udp_packets"
                             " tx_other_bytes tx_other_packets\n", kind == QTAG_FMT ?
                             "ifname total_skb_rx_bytes total_skb_rx_packets total_skb_tx_bytes total_skb_tx_packets" :
                             "idx iface acct_tag_hex uid_tag_int cnt_set rx_bytes rx_packets tx_bytes tx_packets");
    unsigned index = 1; // the header is line 1; NetworkStatsFactory rejects gaps
    for (unsigned i = 0; i < KNET_INTERFACES && !failed; i++) {
        const char *name = kernel_net_identity.interfaces[i].name;
        if (kind == QTAG_ALL) {
            // Active interfaces have no retired counters. Live counts follow the four retired ones.
            failed = text_append(&text, "%s 1 0 0 0 0", name) || traffic_line(&text, &totals[i]) || text_append(&text, "\n");
        } else if (kind == QTAG_FMT) {
            failed = text_append(&text, "%s", name) || traffic_detail(&text, &totals[i]);
        } else for (unsigned j = 0; j < count && !failed; j++) {
            const KernelNetRow *row = &rows[j];
            if (row->uid != cred->fsuid && !read_all) continue;
            if (!traffic_present(&row->traffic[i][0]) && !traffic_present(&row->traffic[i][1])) continue;
            uint32_t uid = kernel_cred_guest_id(kernel_current, KERNEL_UID_MAP, row->uid);
            for (unsigned set = 0; set < KNET_SETS && !failed; set++)
                failed = text_append(&text, "%u %s 0x%llx %u %u", ++index, name,
                                     (unsigned long long)row->tag << 32, uid, set) ||
                         traffic_detail(&text, &row->traffic[i][set]);
        }
    }
    free(rows);
    return text_finish(&text, failed, length);
}

// The network as the guest sees it (core/net/identity.h): its interfaces, routes and host name,
// and the instance's sockets (core/net/loopback.h).
static const struct {
    const char *name;
    uint64_t ino;
    KernelNetFile file;
} identity_files[] = {
    {"net/dev", 1201, KERNEL_NET_PROC_DEV},
    {"net/route", 1202, KERNEL_NET_PROC_ROUTE},
    {"net/if_inet6", 1203, KERNEL_NET_PROC_IF_INET6},
    {"sys/kernel/hostname", 1210, KERNEL_NET_PROC_HOSTNAME},
    {"sys/kernel/domainname", 1211, KERNEL_NET_PROC_DOMAINNAME},
};

static const struct {
    const char *name;
    uint64_t ino;
    int protocol, ipv6;
} socket_files[] = {
    {"net/tcp", 1204, KERNEL_LOOPBACK_TCP, 0},
    {"net/tcp6", 1205, KERNEL_LOOPBACK_TCP, 1},
    {"net/udp", 1206, KERNEL_LOOPBACK_UDP, 0},
    {"net/udp6", 1207, KERNEL_LOOPBACK_UDP, 1},
};

static int64_t next_socket(void *context, KernelLoopbackName *cursor, KernelLoopbackName *out) {
    Instance *instance = context;
    return instance->loopback ? instance->loopback(instance, KERNEL_LOOPBACK_NEXT, cursor, out) : -LINUX_ENOENT;
}

// ---- Processes ----------------------------------------------------------------------------------
//
// /proc/PID for every process of the instance, and /proc/PID/task/TID for its threads, from the
// process table (core/instance/process_table.h): ids, parents, groups, sessions, states, names, and the
// program each published (KernelPidProgram). What lives only in a process's own memory (its
// address space, environment, descriptors, working directory) is shown to that process alone;
// another process gets EACCES, as Linux gives for a process that is not dumpable. Its descriptors,
// environment and map (maps) are the exceptions: a process ptrace's READ_FSCREDS lets look (Linux's
// proc_fd_access_allowed, proc_maps_open) lists and reads them, asking the process itself
// (core/task/remote.h); its signals, umask and size (status, stat, statm) it tells anyone. Without a
// table, the process sees its own task records.

enum {
    CLOCK_TICK_NS = 1000000000 / KERNEL_USER_HZ,
    // Inode numbers below a process's directory: (id << 32) | what. Its files are below
    // INO_DESCRIPTORS, its descriptor links from there up, then their fdinfo files.
    INO_DIRECTORY = 1,
    INO_DESCRIPTORS = 0x1000,
    INO_FDINFO = INO_DESCRIPTORS + GUEST_FD_LIMIT,
};

static uint64_t process_ino(int32_t id, unsigned what) { return (uint64_t)(uint32_t)id << 32 | what; }

int32_t kernel_procfs_process_directory(const GuestFdResource *file, uint64_t *identity) {
    KernelStat status;
    // Only a top-level directory has a subject (procfs_open).
    if (!kernel_generated_owns(&kernel_procfs_ops, NULL, file) || !(*identity = kernel_listing_subject_of(file)) ||
        !file->ops->stat || file->ops->stat(file->metadata, &status) || (status.ino & 0xffffffffu) != INO_DIRECTORY ||
        status.ino >> 32 > INT32_MAX)
        return 0;
    return (int32_t)(status.ino >> 32);
}

typedef enum {
    FILE_STAT = 2, FILE_STATUS, FILE_CMDLINE, FILE_COMM, FILE_ENVIRON, FILE_MAPS, FILE_STATM, FILE_LIMITS,
    FILE_AUXV, FILE_OOM_SCORE_ADJ, LINK_EXE, LINK_CWD, DIR_FD, DIR_TASK, DIR_FDINFO,
    FILE_UID_MAP, FILE_GID_MAP, FILE_SETGROUPS, DIR_NAMESPACES, LINK_USER_NAMESPACE,
    // LINK_USER_NAMESPACE + 1 and + 2 are the pid namespace links' inodes.
    FILE_MEM = LINK_USER_NAMESPACE + 3, LINK_MOUNT_NAMESPACE, FILE_MOUNTINFO, FILE_MOUNTS, FILE_CGROUP,
    // LINK_INITIAL_NAMESPACES + i is initial_namespaces[i]'s link.
    LINK_INITIAL_NAMESPACES,
    LINK_ROOT = LINK_INITIAL_NAMESPACES + 8,
    FILE_OOM_SCORE, FILE_SYSCALL,
} ProcessEntry;

// What a process's directory holds. `own`: only the process itself may read it.
static const struct {
    const char *name;
    ProcessEntry what;
    uint8_t type;
    uint8_t own;
} process_entries[] = {
    {"stat", FILE_STAT, KERNEL_DT_REG, 0},       {"status", FILE_STATUS, KERNEL_DT_REG, 0},
    {"cmdline", FILE_CMDLINE, KERNEL_DT_REG, 0}, {"comm", FILE_COMM, KERNEL_DT_REG, 0},
    // environ, maps, auxv, cwd and root: whoever may read the process as ptrace's READ_FSCREDS lets
    // (Linux's mm_access and proc_fd_access_allowed), from its own memory (private_of).
    {"environ", FILE_ENVIRON, KERNEL_DT_REG, 0}, {"maps", FILE_MAPS, KERNEL_DT_REG, 0},
    {"statm", FILE_STATM, KERNEL_DT_REG, 0},     {"limits", FILE_LIMITS, KERNEL_DT_REG, 1},
    {"auxv", FILE_AUXV, KERNEL_DT_REG, 0},       {"oom_score_adj", FILE_OOM_SCORE_ADJ, KERNEL_DT_REG, 0},
    {"oom_score", FILE_OOM_SCORE, KERNEL_DT_REG, 0},
    {"exe", LINK_EXE, KERNEL_DT_LNK, 0},         {"cwd", LINK_CWD, KERNEL_DT_LNK, 0},
    {"root", LINK_ROOT, KERNEL_DT_LNK, 0},
    {"fd", DIR_FD, KERNEL_DT_DIR, 0},            {"task", DIR_TASK, KERNEL_DT_DIR, 0},
    // fd and fdinfo of another process: whoever ptrace's READ_FSCREDS lets look (may_see_descriptors).
    {"fdinfo", DIR_FDINFO, KERNEL_DT_DIR, 0},
    {"uid_map", FILE_UID_MAP, KERNEL_DT_REG, 0}, {"gid_map", FILE_GID_MAP, KERNEL_DT_REG, 0},
    {"setgroups", FILE_SETGROUPS, KERNEL_DT_REG, 0},
    {"ns", DIR_NAMESPACES, KERNEL_DT_DIR, 0},
    {"mountinfo", FILE_MOUNTINFO, KERNEL_DT_REG, 0}, {"mounts", FILE_MOUNTS, KERNEL_DT_REG, 0},
    {"mem", FILE_MEM, KERNEL_DT_REG, 0}, // whoever may trace it (core/fs/proc_mem.h)
    {"syscall", FILE_SYSCALL, KERNEL_DT_REG, 0},
    {"cgroup", FILE_CGROUP, KERNEL_DT_REG, 0}, // the thread's (core/fs/cgroup.h)
};

static int userns_entry(ProcessEntry entry) {
    return entry == FILE_UID_MAP || entry == FILE_GID_MAP || entry == FILE_SETGROUPS;
}

static int userns_visible(void) {
    return kernel_current && kernel_process_table(kernel_current->process);
}

static int userns_target_id(int32_t pid, KernelUserNamespaceId *id) {
    return userns_visible() ? kernel_ptable_userns_target(kernel_process_table(kernel_current->process), pid,
                                                         kernel_cred_current(), id) : -LINUX_ENOENT;
}

static int pidns_target_id(int32_t pid, uint32_t *id) {
    return userns_visible() ? kernel_ptable_pidns_target(kernel_process_table(kernel_current->process), pid,
                                                        kernel_cred_current(), id) : -LINUX_ENOENT;
}

static int pidns_name(const char *leaf) {
    return !strcmp(leaf, "pid") || !strcmp(leaf, "pid_for_children");
}

// The links of /proc/PID/ns to the namespaces every process is in (core/instance/user_namespace.h).
static const struct {
    const char *name;
    uint32_t nstype, ino;
} initial_namespaces[] = {
    {"net", KERNEL_CLONE_NEWNET, KERNEL_INITIAL_NET_INODE}, {"uts", KERNEL_CLONE_NEWUTS, KERNEL_INITIAL_UTS_INODE},
    {"ipc", KERNEL_CLONE_NEWIPC, KERNEL_INITIAL_IPC_INODE}, {"cgroup", KERNEL_CLONE_NEWCGROUP, KERNEL_INITIAL_CGROUP_INODE},
    {"time", KERNEL_CLONE_NEWTIME, KERNEL_INITIAL_TIME_INODE},
    {"time_for_children", KERNEL_CLONE_NEWTIME, KERNEL_INITIAL_TIME_INODE},
};
enum { INITIAL_NAMESPACES = sizeof(initial_namespaces) / sizeof(initial_namespaces[0]) };

static int initial_namespace(const char *leaf) {
    for (int i = 0; i < INITIAL_NAMESPACES; ++i)
        if (!strcmp(leaf, initial_namespaces[i].name)) return i;
    return -1;
}

// "net:[4026531841]": what the link of initial namespace `index` reads.
static void initial_namespace_link(int index, char *link, size_t size) {
    const char *name = initial_namespaces[index].name;
    snprintf(link, size, "%.*s:[%u]", (int)strcspn(name, "_"), name, initial_namespaces[index].ino);
}

static KernelProcessTable *process_table(const KernelProcFs *fs) {
    return fs->instance ? fs->instance->processes : NULL;
}

// A process's or thread's directory, /proc/ID or /proc/PID/task/TID, and what a path names in it.
typedef struct {
    KernelPidView view;
    int own;           // of the process that asks
    int thread_dir;    // reached as PID/task/TID, which has no task directory
    const char *sub;   // the path below the directory: "" for the directory itself
} Target;

// What the table says of `id`; without a table, the local process and its available threads.
static int view_of(const KernelProcFs *fs, int32_t id, KernelPidView *out) {
    KernelProcessTable *table = process_table(fs);
    if (table) return kernel_ptable_view(table, id, out);
    int32_t own = (int32_t)pid_of(fs);
    uint64_t user_ns = 0, system_ns = 0;
    if (id != own && (!fs->local_cpu_times || !fs->local_cpu_times(id, &user_ns, &system_ns)))
        return -LINUX_ENOENT;
    *out = (KernelPidView){.threads = 1, .foreground = -1};
    out->process = (KernelPidRecord){.id = own, .tgid = own, .parent = (int32_t)ppid_of(fs), .pgid = own,
                                     .sid = own, .state = KERNEL_PID_RUNNING, .kind = KERNEL_PID_PROCESS,
                                     .exit_signal = 17, .dumpable = KERNEL_PID_DUMPABLE_DEFAULT};
    out->process.cred = *kernel_cred_current(); // the process's, which is the caller
    const char *slash = strrchr(fs->exe_path, '/');
    snprintf(out->process.comm, sizeof(out->process.comm), "%.15s", slash ? slash + 1 : fs->exe_path);
    out->task = out->process;
    if (id != own) {
        out->task.id = id;
        out->task.kind = KERNEL_PID_THREAD;
        out->task.user_ns = user_ns;
        out->task.system_ns = system_ns;
    }
    return 0;
}

typedef struct {
    KernelProcessTable *table;
    int32_t tid;
    uint64_t identity;
    size_t position;
    unsigned flags;
    KernelStat status;
    // The procfs that made it and the path it was opened by there, which /proc/PID/fd names it by.
    const KernelProcFs *fs;
    char path[96];
} OomFile;

// oom_score as proc_oom_score shows it: oom_badness (the resident pages, the instance's memory being
// all there is, plus oom_score_adj thousandths of it) scaled to 0..1333, and 0 for a process that
// OOM_SCORE_ADJ_MIN exempts. The worker has no swap and no page tables to count.
static long oom_score(const KernelPidRecord *process, uint64_t resident_pages) { // 4 KiB pages
    enum { OOM_SCORE_ADJ_MIN = -1000 };
    if (process->oom_score_adj == OOM_SCORE_ADJ_MIN) return 0;
    long total = (long)KERNEL_RAM_KB / 4;
    long badness = (long)resident_pages + process->oom_score_adj * (total / 1000);
    return (1000 + badness * 1000 / total) * 2 / 3;
}

static void oom_status(const Target *target, KernelStat *out) {
    const KernelPidRecord *t = &target->view.task;
    const KernelPidRecord *p = &target->view.process;
    *out = (KernelStat){.ino = process_ino(t->id, FILE_OOM_SCORE_ADJ), .mode = 0100644,
                        .nlink = 1, .blksize = 4096};
    if (p->dumpable == 1) {
        out->uid = t->cred.euid;
        out->gid = t->cred.egid;
    }
}

static int oom_stat(void *object, KernelStat *out) {
    *out = ((OomFile *)object)->status;
    return 0;
}

static int64_t oom_read(void *object, void *buffer, size_t length, unsigned flags) {
    (void)flags;
    OomFile *file = object;
    int value;
    int error = kernel_ptable_oom_adj(file->table, file->tid, file->identity, &value, 0, 0);
    if (error) return error;
    char line[16];
    size_t size = (size_t)snprintf(line, sizeof(line), "%d\n", value);
    if (file->position >= size) return 0;
    if (length > size - file->position) length = size - file->position;
    memcpy(buffer, line + file->position, length);
    file->position += length;
    return (int64_t)length;
}

static int64_t oom_write(void *object, const void *bytes, size_t length, unsigned flags) {
    (void)flags;
    OomFile *file = object;
    if (!length) return 0;
    char line[32], *end;
    if (length >= sizeof(line)) length = sizeof(line) - 1;
    memcpy(line, bytes, length);
    line[length] = 0;
    long parsed = strtol(line, &end, 0);
    if (end == line || parsed < -1000 || parsed > 1000) return -LINUX_EINVAL;
    while (isspace((unsigned char)*end)) ++end;
    if (*end) return -LINUX_EINVAL;
    int value = (int)parsed;
    const KernelCredentials *cred = kernel_cred_current();
    int privileged = !cred->user_namespace && kernel_cred_capable(cred, KERNEL_CAP_SYS_RESOURCE);
    int error = kernel_ptable_oom_adj(file->table, file->tid, file->identity, &value, 1, privileged);
    if (kernel_current && kernel_current->record.log)
        record_ipc(kernel_current, REC_OOM_ADJ, file->identity, 0, 0, 0, file->tid,
                   (uint32_t)value, error, (unsigned)privileged);
    return error ? error : (int64_t)length;
}

static int oom_flags(void *object) { return (int)((OomFile *)object)->flags; }
static int64_t oom_seek(void *object, int64_t offset, int whence) {
    return proc_seek_position(&((OomFile *)object)->position, offset, whence);
}

static const KernelFileOps oom_ops = {
    .scope = KSCOPE_PROCESS, .stat = oom_stat, .read = oom_read, .write = oom_write,
    .get_flags = oom_flags, .lseek = oom_seek, .close = free,
};

// `path`: in its procfs `fs`, as Linux's d_path names it ("PID/oom_score_adj").
static int oom_open(const KernelProcFs *fs, KernelProcessTable *table, const Target *target, const char *path,
                    uint64_t flags, KernelOpened *out) {
    if (flags & KOPEN_DIRECTORY) return -LINUX_ENOTDIR;
    if ((flags & (KOPEN_CREAT | KOPEN_EXCL)) == (KOPEN_CREAT | KOPEN_EXCL)) return -LINUX_EEXIST;
    OomFile *file = calloc(1, sizeof(*file));
    if (!file) return -LINUX_ENOMEM;
    file->tid = target->view.task.id;
    file->identity = target->view.task.identity;
    file->table = table;
    file->flags = (unsigned)flags;
    file->fs = fs;
    snprintf(file->path, sizeof(file->path), "%s", path);
    oom_status(target, &file->status);
    *out = (KernelOpened){.resource = {.kind = GUEST_FILE_KERNEL, .ops = &oom_ops, .metadata = file}};
    return 0;
}

// A pid or tid at the start of `text`, followed by its end or a slash: the id and what follows.
static int32_t leading_id(const char *text, const char **rest) {
    int64_t value = 0;
    const char *p = text;
    for (; *p >= '0' && *p <= '9'; ++p)
        if ((value = value * 10 + (*p - '0')) > INT32_MAX) return 0;
    if (p == text || (*p && *p != '/') || *text == '0') return 0;
    *rest = p;
    return (int32_t)value;
}

// hidepid= and gid= (refactor/15-credentials.md, section 30): what the caller may do with process
// or thread `view` in a procfs of `options`, as Linux's has_pid_permissions decides it for
// proc_pid_lookup, pid_getattr and proc_pid_permission. `inside`: a path in its directory, or the
// directory opened, where `inside` 0 is a stat of the directory. 0; -ENOENT where the process is not
// there for the caller (hidepid=invisible and ptraceable); -EPERM where it is, but not what is in it
// (noaccess). The caller's own process is always its own; members of the gid= group (root's group
// when none is given) see every process but under ptraceable; ptrace's read check passes the rest.
static int hidepid_check(const KernelProcFs *fs, uint64_t options, const KernelPidView *view, int thread_dir,
                         int inside) {
    unsigned hide = (unsigned)(options & KERNEL_PROC_HIDEPID_MASK);
    if (!hide || view->process.id == (int32_t)pid_of(fs)) return 0;
    if (hide == KERNEL_PROC_HIDEPID_NO_ACCESS && !inside) return 0; // pid_getattr's HIDEPID_INVISIBLE minimum
    const KernelCredentials *cred = kernel_current ? kernel_task_cred(kernel_current) : kernel_cred_current();
    uint32_t gid = options & KERNEL_PROC_GID ? (uint32_t)(options >> 32) : 0;
    if (hide != KERNEL_PROC_HIDEPID_NOT_PTRACEABLE && kernel_cred_in_group(cred, gid)) return 0;
    // The directory /proc/PID is the process's (its leader's); /proc/TID, the thread's.
    const KernelPidRecord *task = thread_dir ? &view->process : &view->task;
    KernelPtraceCredentials target = kernel_ptrace_credentials(&task->cred);
    if (!kernel_ptrace_may_attach(cred, &target, (int)view->process.dumpable, KERNEL_PTRACE_FSCREDS)) return 0;
    return hide == KERNEL_PROC_HIDEPID_NO_ACCESS ? -LINUX_EPERM : -LINUX_ENOENT;
}

// hidepid_check of process `pid` for a path in its directory reached through an open descriptor.
static int hidepid_of(const KernelProcFs *fs, uint64_t options, int32_t pid) {
    KernelPidView view;
    if (!(options & KERNEL_PROC_HIDEPID_MASK) || view_of(fs, pid, &view)) return 0;
    return hidepid_check(fs, options, &view, 1, 1);
}

// Whether `path` is in a process's directory: 1 with `target` filled, 0 when it is not, or
// a negative errno when the named process or thread is unavailable to the caller (`getattr`: a
// stat of the path, which hidepid=noaccess allows of the directory itself).
static int process_target(const KernelProcFs *fs, uint64_t options, const char *path, int getattr, Target *target) {
    int32_t own = (int32_t)pid_of(fs), id = 0;
    const char *rest = NULL;
    static const char *const links[] = {"self", "thread-self"};
    for (size_t i = 0; i < sizeof(links) / sizeof(links[0]) && !id; ++i) {
        size_t length = strlen(links[i]);
        if (!strncmp(path, links[i], length) && (!path[length] || path[length] == '/')) {
            id = i ? (int32_t)tid_of(fs) : own;
            rest = path + length;
        }
    }
    if (!id && !(id = leading_id(path, &rest))) return 0;
    *target = (Target){.sub = *rest ? rest + 1 : ""};
    if (view_of(fs, id, &target->view)) return -LINUX_ENOENT;
    int32_t pid = target->view.process.id;
    if (!strncmp(target->sub, "task/", 5)) {
        int32_t tid = leading_id(target->sub + 5, &rest);
        if (tid) {
            if (view_of(fs, tid, &target->view) || target->view.process.id != pid) return -LINUX_ENOENT;
            target->thread_dir = 1;
            target->sub = *rest ? rest + 1 : "";
        }
    }
    int error = hidepid_check(fs, options, &target->view, target->thread_dir, *target->sub || !getattr);
    if (!error) error = kernel_policy_errno(kernel_policy_process(pid, KERNEL_POLICY_PROCESS_INFO));
    if (error) return error;
    if (!strncmp(target->sub, "fd/", 3) || !strncmp(target->sub, "fdinfo/", 7)) {
        error = kernel_policy_errno(kernel_policy_process(pid, KERNEL_POLICY_PROCESS_FILES));
        if (error) return error;
    }
    if (!strcmp(target->sub, "stat")) {
        error = kernel_policy_errno(kernel_policy_process(pid, KERNEL_POLICY_PROCESS_USAGE));
        if (error) return error;
    }
    target->own = pid == own;
    return 1;
}

// The entry `name` of a process's directory, or -1.
static int process_entry(const Target *target, const char *name) {
    for (size_t i = 0; i < sizeof(process_entries) / sizeof(process_entries[0]); ++i)
        if (!strcmp(name, process_entries[i].name))
            return (target->thread_dir && process_entries[i].what == DIR_TASK) ||
                   ((userns_entry(process_entries[i].what) || process_entries[i].what == DIR_NAMESPACES) &&
                    !userns_visible()) ? -1 : (int)i;
    return -1;
}

// Whether the thread ended and is not reaped: its process did, or it is a group's first thread
// that exited before the others, a zombie on Linux until they have.
static int thread_ended(const Target *target) {
    const KernelPidRecord *task = &target->view.task, *process = &target->view.process;
    return task->state == KERNEL_PID_ZOMBIE || process->state == KERNEL_PID_ZOMBIE ||
           (process->leader_exited && task->id == process->id);
}

static char state_of(const Target *target, const char **name) {
    if (thread_ended(target)) return *name = "zombie", 'Z';
    uint8_t state = target->view.process.state == KERNEL_PID_RUNNING ? target->view.task.state
                                                                     : target->view.process.state;
    if (state == KERNEL_PID_STOPPED) return *name = "stopped", 'T';
    // As the thread published it (kernel_task_sleeping): /proc/PID shows the process's first
    // thread, as Linux shows its group leader's.
    if (atomic_load_explicit(&target->view.task.sleeping, memory_order_acquire)) return *name = "sleeping", 'S';
    return *name = "running", 'R';
}

static uint64_t virtual_size(const GuestMemory *memory) { return memory ? guest_total_vm(memory) : 0; }

// The thread's priority as field 18 of stat shows it (task_prio): -1 - sched_priority under a
// real-time policy, else 20 + nice. Fields 19, 40 and 41 are the nice value, sched_priority and
// the policy (KernelPidSched, as sched_setattr left them).
static int stat_priority(const KernelPidSched *sched) {
    int realtime = sched->policy == KERNEL_SCHED_FIFO || sched->policy == KERNEL_SCHED_RR;
    return realtime ? -1 - (int)sched->priority : 20 + sched->nice;
}

static char *process_stat(const KernelProcFs *fs, const Target *target, size_t *length) {
    const KernelPidRecord *task = &target->view.task, *process = &target->view.process;
    const char *name;
    char state = state_of(target, &name);
    size_t page = fs->memory && fs->memory->page_size ? fs->memory->page_size : 4096;
    unsigned long long resident = target->view.resident / page;
    const GuestMemory *memory = target->own ? own_memory(fs) : NULL;
    // What only the process knows: its size, and the first 31 signals' masks, which are all this
    // file shows of them, as Linux's do_task_stat. Its own process's; not another's, which only its
    // relay could tell (kernel_remote_task_status, some ten times the cost of the file without it),
    // and which programs read often and for other fields (a CPU tracker reads every process's).
    KernelTaskStatus status;
    int known = target->own && process->state != KERNEL_PID_ZOMBIE && kernel_current &&
                !kernel_remote_task_status(kernel_current, process->id, task->id, &status);
    if (!known) status = (KernelTaskStatus){0};
    unsigned long long size = known ? status.vm_size : virtual_size(memory);
    const KernelSignalStatus *signals = &status.signals;
    const uint64_t low = 0x7fffffffu;
    unsigned long long start_stack = memory ? memory->start_stack.value : 0;
    uint64_t user_ns = task->user_ns, system_ns = task->system_ns;
    int alive = task->state != KERNEL_PID_ZOMBIE && process->state != KERNEL_PID_ZOMBIE;
    if (target->own) {
        if (fs->local_cpu_times && task->id == process->id) {
            fs->local_cpu_times(target->thread_dir ? task->id : 0, &user_ns, &system_ns);
        } else if (alive && kernel_current && kernel_current->process) {
            KernelCpuTime cpu;
            int err = target->thread_dir ? kernel_process_task_cpu(kernel_current->process, task->id, &cpu)
                                         : kernel_process_cpu(kernel_current->process, &cpu);
            if (!err) {
                user_ns = cpu.user_ns;
                system_ns = cpu.system_ns;
            }
        }
    } else if (alive && kernel_current) {
        uint64_t u = 0, s = 0;
        if (!kernel_remote_cpu_time(kernel_current, process->id, target->thread_dir ? task->id : 0, &u, &s)) {
            user_ns = u;
            system_ns = s;
        }
    }
    Text text;
    if (!text_start(&text)) return NULL;
    int failed = text_append(
        &text,
        "%d (%s) %c %d %d %d 0 %d 0 0 0 0 0 %llu %llu 0 0 %d %d %d 0 %llu %llu %llu 18446744073709551615 "
        "0 0 %llu 0 0 %llu %llu %llu %llu 0 0 0 %d 0 %u %u 0 0 0 0 0 0 %llu %llu %llu %llu %d\n",
        task->id, task->comm, state, process->parent, process->pgid, process->sid, target->view.foreground,
        (unsigned long long)(user_ns / CLOCK_TICK_NS), (unsigned long long)(system_ns / CLOCK_TICK_NS),
        stat_priority(&task->sched), task->sched.nice, target->view.threads,
        (unsigned long long)(task->start_ns / CLOCK_TICK_NS), size, resident, start_stack,
        (unsigned long long)(signals->pending & low), (unsigned long long)(signals->blocked & low),
        (unsigned long long)(signals->ignored & low), (unsigned long long)(signals->caught & low), process->exit_signal,
        (unsigned)task->sched.priority, (unsigned)task->sched.policy, (unsigned long long)(memory ? memory->program.arg_start : 0),
        (unsigned long long)(memory ? memory->program.arg_end : 0), (unsigned long long)(memory ? memory->program.env_start : 0),
        (unsigned long long)(memory ? memory->program.env_end : 0), process->state == KERNEL_PID_ZOMBIE ? process->status : 0);
    return text_finish(&text, failed, length);
}

static GuestFdTable *proc_fds(const KernelProcFs *fs);

// FDSize: the descriptors the table has room for now (Linux's fdt->max_fds).
static int fd_size(const GuestFdTable *table) { return table ? guest_fd_table_end(table) : GUEST_FD_CHUNK; }

// A CPU mask of `count` CPUs, all set, as Linux's %*pb prints one: hex, most significant first, a
// comma between groups of 32 bits.
static int cpu_mask(Text *text, int count) {
    int digits = (count + 3) / 4, failed = 0;
    for (int digit = digits - 1; !failed && digit >= 0; --digit) {
        int bits = count - digit * 4;
        failed = text_append(text, "%x", bits >= 4 ? 0xf : (1 << bits) - 1);
        if (!failed && digit && digit % 8 == 0) failed = text_append(text, ",");
    }
    return failed;
}

// What /proc/ID/status shows of process or thread `target`, as Linux's proc_pid_status: what the
// table has, and what only the process knows (its signals, umask, address space and seccomp filters:
// kernel_remote_task_status), in Linux's order.
static char *process_status(const KernelProcFs *fs, const Target *target, size_t *length) {
    const KernelPidRecord *task = &target->view.task, *process = &target->view.process;
    const char *name;
    char state = state_of(target, &name);
    const KernelCredentials *cred = &task->cred; // the thread's, as its process table record has them
    int zombie = process->state == KERNEL_PID_ZOMBIE;
    KernelTaskStatus status = {.umask = UINT32_MAX};
    int known = !zombie && kernel_current &&
                !kernel_remote_task_status(kernel_current, process->id, task->id, &status);
    if (!known) status = (KernelTaskStatus){.umask = UINT32_MAX};
    KernelProcessTable *table = process_table(fs);
    uint64_t sigpending[2] = {UINT64_MAX, UINT64_MAX};
    enum { RLIMIT_SIGPENDING_ = 11 };
    if (table) kernel_ptable_rlimit(table, process->id, NULL, process->id, RLIMIT_SIGPENDING_, NULL, sigpending, 0, 0, 0);
    Text text;
    if (!text_start(&text)) return NULL;
    int failed = text_append(&text, "Name:\t%s\n", task->comm);
    if (!failed && status.umask != UINT32_MAX) failed = text_append(&text, "Umask:\t%04o\n", status.umask);
    if (!failed)
        failed = text_append(&text,
                             "State:\t%c (%s)\nTgid:\t%d\nNgid:\t0\nPid:\t%d\nPPid:\t%d\nTracerPid:\t%d\n"
                             "Uid:\t%u\t%u\t%u\t%u\nGid:\t%u\t%u\t%u\t%u\nFDSize:\t%d\nGroups:\t",
                             state, name, process->id, task->id, process->parent,
                             zombie ? 0 : kernel_ptable_tracer(table, task->id),
                             kernel_cred_guest_id(kernel_current, KERNEL_UID_MAP, cred->uid),
                             kernel_cred_guest_id(kernel_current, KERNEL_UID_MAP, cred->euid),
                             kernel_cred_guest_id(kernel_current, KERNEL_UID_MAP, cred->suid),
                             kernel_cred_guest_id(kernel_current, KERNEL_UID_MAP, cred->fsuid),
                             kernel_cred_guest_id(kernel_current, KERNEL_GID_MAP, cred->gid),
                             kernel_cred_guest_id(kernel_current, KERNEL_GID_MAP, cred->egid),
                             kernel_cred_guest_id(kernel_current, KERNEL_GID_MAP, cred->sgid),
                                                          kernel_cred_guest_id(kernel_current, KERNEL_GID_MAP, cred->fsgid),
                             fd_size(proc_fds(fs)));
    // The groups as the record has them now: a list of the instance's is read under the table's lock.
    const uint32_t *groups = NULL;
    uint32_t *copy = NULL;
    int64_t count = kernel_cred_groups(cred, &groups);
    if (table && cred->group_list) {
        copy = malloc((size_t)cred->ngroups * sizeof(*copy));
        count = copy ? kernel_ptable_cred_groups(table, task->id, copy, cred->ngroups) : 0;
        if (count < 0) count = 0;
        if (count > (int64_t)cred->ngroups) count = cred->ngroups; // grown since: what fit
        groups = copy;
    }
    for (int64_t index = 0; !failed && index < count; ++index)
        failed = text_append(&text, "%u ", kernel_cred_guest_id(kernel_current, KERNEL_GID_MAP, groups[index]));
    free(copy);
    // Each group is followed by a space, and Linux puts one there when there are none too.
    if (!failed) failed = text_append(&text, count ? "\n" : " \n");
    const char *labels[] = {"NStgid", "NSpid", "NSpgid", "NSsid"};
    const uint16_t *ids[] = {process->ns_pid, task->ns_pid, process->ns_pgid, process->ns_sid};
    const int32_t root[] = {process->id, task->id, process->pgid, process->sid};
    for (unsigned i = 0; !failed && i < sizeof(labels) / sizeof(labels[0]); ++i) {
        failed = text_append(&text, "%s:\t%d", labels[i], root[i]);
        for (unsigned depth = 0; !failed && depth < KERNEL_PID_NS_DEPTH && task->ns_pid[depth]; ++depth)
            failed = text_append(&text, "\t%u", ids[i][depth]);
        if (!failed) failed = text_append(&text, "\n");
    }
    if (!failed) failed = text_append(&text, "Kthread:\t0\n");
    if (!failed && known)
        failed = text_append(&text, "VmSize:\t%8llu kB\nVmLck:\t%8llu kB\n", (unsigned long long)(status.vm_size / 1024),
                             (unsigned long long)(status.vm_locked / 1024));
    if (!failed && !zombie)
        failed = text_append(&text, "VmRSS:\t%8llu kB\n", (unsigned long long)(target->view.resident / 1024));
    const KernelSignalStatus *signals = &status.signals;
    if (!failed)
        failed = text_append(&text,
                             "Threads:\t%d\nSigQ:\t%u/%llu\nSigPnd:\t%016llx\nShdPnd:\t%016llx\nSigBlk:\t%016llx\n"
                             "SigIgn:\t%016llx\nSigCgt:\t%016llx\n",
                             target->view.threads, signals->queued, (unsigned long long)sigpending[0],
                             (unsigned long long)signals->pending, (unsigned long long)signals->shared,
                             (unsigned long long)signals->blocked, (unsigned long long)signals->ignored,
                             (unsigned long long)signals->caught);
    if (!failed)
        failed = text_append(&text, "CapInh:\t%016llx\nCapPrm:\t%016llx\nCapEff:\t%016llx\nCapBnd:\t%016llx\n"
                                    "CapAmb:\t%016llx\nNoNewPrivs:\t%u\nSeccomp:\t%u\nSeccomp_filters:\t%u\n",
                             (unsigned long long)cred->cap_inheritable, (unsigned long long)cred->cap_permitted,
                             (unsigned long long)cred->cap_effective, (unsigned long long)cred->cap_bounding,
                             (unsigned long long)cred->cap_ambient, (unsigned)cred->no_new_privs, status.seccomp,
                             status.seccomp_filters);
    // Every CPU the guest is shown, as sched_getaffinity answers, and one memory node.
    int cpus = kernel_online_cpus();
    if (!failed) failed = text_append(&text, "Cpus_allowed:\t");
    if (!failed) failed = cpu_mask(&text, cpus);
    if (!failed)
        failed = cpus > 1 ? text_append(&text, "\nCpus_allowed_list:\t0-%d\n", cpus - 1)
                          : text_append(&text, "\nCpus_allowed_list:\t0\n");
    if (!failed) failed = text_append(&text, "Mems_allowed:\t1\nMems_allowed_list:\t0\n");
    return text_finish(&text, failed, length);
}



static int mountinfo_path(Text *text, const char *path) {
    int failed = 0;
    for (const char *p = path; !failed && *p; ++p) {
        unsigned char c = (unsigned char)*p;
        failed = (c == ' ' || c == '\t' || c == '\n' || c == '\\')
                     ? text_append(text, "\\%03o", c) : text_append(text, "%c", c);
    }
    return failed;
}

static const char *mountinfo_type(const KernelMount *mount, KernelFsSnapshot *snapshot) {
    if (mount->type && mount->type->name) return mount->type->name;
    if (mount->ops == &kernel_procfs_ops) return "proc";
    if (mount->ops == &kernel_devfs_ops) return "devtmpfs";
    if (mount->ops->snapshot && !mount->ops->snapshot(mount->fs, snapshot) && snapshot->kind[0])
        return snapshot->kind;
    return "none";
}

static char *mounts_text(const KernelProcFs *fs, int info, size_t *length) {
    const KernelFiles *files = proc_files(fs);
    if (!files) files = fs->mounts;
    KernelMountPeer peers[KERNEL_MOUNT_MAX];
    Text text;
    if (!text_start(&text)) return NULL;
    int failed = 0;
    if (files && info) kernel_mount_space_peers(fs->instance, files, peers);
    for (unsigned i = 0; files && !failed && i < files->fs->mount_count; ++i) {
        const KernelMount *mount = &files->fs->mounts[i];
        if (mount->detached) continue;
        const KernelMount *parent = mount;
        if (info && mount->prefix_length > 1) {
            char path[sizeof(mount->prefix)];
            strcpy(path, mount->prefix);
            char *last = strrchr(path, '/');
            last[last == path ? 1 : 0] = 0;
            const char *rest;
            const KernelMount *ancestor = kernel_files_find_mount(files, path, &rest);
            if (ancestor) parent = ancestor;
        }
        KernelFsSnapshot snapshot = {0};
        const char *type = mountinfo_type(mount, &snapshot);
        const char *rw = mount->flags & KERNEL_MOUNT_READ_ONLY ? "ro" : "rw";
        // The file system's own options (show_options): procfs's hidepid= and gid=.
        char super[64] = "";
        if (mount->ops == &kernel_procfs_ops) kernel_proc_options_text(kernel_procfs_options(mount->fs), super, sizeof(super));
        if (info) {
            uint64_t dev = __atomic_load_n(&mount->has_root_id, __ATOMIC_ACQUIRE) == 1 ? mount->root_id.dev : 0;
            failed = text_append(&text, "%u %u %llu:%llu ", mount->mountinfo_id, parent->mountinfo_id,
                                 (unsigned long long)((dev >> 8 & 0xfff) | (dev >> 32 & ~0xfffULL)),
                                 (unsigned long long)((dev & 0xff) | (dev >> 12 & ~0xffULL)));
            if (!failed) failed = mountinfo_path(&text, mount->bind_origin ? mount->bind_root : "/");
            if (!failed) failed = text_append(&text, " ");
        } else {
            failed = text_append(&text, "%s ", type);
        }
        if (!failed) failed = mountinfo_path(&text, mount->prefix);
        if (!failed && !info) failed = text_append(&text, " %s", type);
        if (!failed) failed = text_append(&text, " %s%s%s%s%s", rw,
                    mount->flags & KERNEL_MOUNT_NOSUID ? ",nosuid" : "",
                    mount->flags & KERNEL_MOUNT_NODEV ? ",nodev" : "",
                    mount->flags & KERNEL_MOUNT_NOEXEC ? ",noexec" : "", info ? "" : super);
        if (!failed && info) {
            if (peers[i].group == UINT32_MAX) failed = text_append(&text, " unbindable");
            else if (peers[i].group) failed = text_append(&text, " shared:%u", peers[i].group);
            if (!failed && peers[i].master) failed = text_append(&text, " master:%u", peers[i].master);
            if (!failed) failed = text_append(&text, " - %s %s %s%s\n", type, type, rw, super);
        } else if (!failed) {
            failed = text_append(&text, " 0 0\n");
        }
    }
    return text_finish(&text, failed, length);
}

// /proc/PID/cmdline from the process's memory as it is now, as Linux's get_mm_cmdline: the
// arguments [arg_start, arg_end); when their last byte is no longer a NUL (setproctitle), what was
// written there, on into the environment but no further, to the first NUL within a page. 1 with
// *data, 0 where the process's memory does not say where they are (a memory restored from a
// snapshot, a process that cannot answer), or a negative errno. environ is a private file
// (private_of).
enum { PROC_ARGS_MAX = 1 << 20 }; // what of a process's arguments is read at most
static int memory_cmdline(const KernelProcFs *fs, const Target *target, char **data, size_t *length) {
    KernelTask *task = kernel_current;
    int32_t pid = target->view.process.id;
    KernelMmAreas areas;
    if (!task || !task->process || kernel_remote_mm_areas(task, pid, &areas) || !areas.arg_end) return 0;
    uint64_t start = areas.arg_start, end = areas.arg_end;
    int title = 0;
    // The arguments run on into the environment only where it follows them.
    uint64_t env_start = areas.env_start, env_end = areas.env_end;
    if (env_start != areas.arg_end || env_end < env_start) env_end = areas.arg_end;
    char last = 0;
    if (start < end && kernel_remote_read(task, pid, 0, end - 1, &last, 1, 0) == 1 && last) {
        size_t page = fs->memory && fs->memory->page_size ? fs->memory->page_size : 4096;
        end = env_end - start < page ? env_end : start + page;
        title = 1;
    }
    size_t size = start < end ? (size_t)(end - start) : 0;
    if (size > PROC_ARGS_MAX) size = PROC_ARGS_MAX;
    char *bytes = malloc(size + 1);
    if (!bytes) return -LINUX_ENOMEM;
    int64_t got = size ? kernel_remote_read(task, pid, 0, start, bytes, size, 0) : 0;
    size_t count = got > 0 ? (size_t)got : 0;
    if (title) {
        size_t text = strnlen(bytes, count);
        count = text < count ? text + 1 : count; // its NUL too, when there is one
    }
    bytes[count] = 0;
    *data = bytes;
    *length = count;
    return 1;
}

static int may_see_descriptors(const Target *target);

// Private file `what` of `target` (kernel_procfs_private): the caller's own, or, if ptrace's
// READ_FSCREDS lets it look, another process's, which that process's relay renders. A zombie has
// no memory or file state left: ENOENT, as Linux's.
static int private_of(const KernelProcFs *fs, const Target *target, uint32_t request, char **data,
                      size_t *length) {
    if (target->own) {
        const KernelFiles *files = proc_files(fs);
        return private_file(fs, pid_of(fs), fs->machine, own_memory(fs), files ? files : fs->mounts, request, data,
                            length);
    }
    int error = may_see_descriptors(target);
    if (error) return error;
    if (target->view.process.state == KERNEL_PID_ZOMBIE) return -LINUX_ENOENT;
    Text text;
    if (!text_start(&text)) return -LINUX_ENOMEM;
    char *block = malloc(KERNEL_TRANSFER_BLOCK);
    int64_t got = block ? 0 : -LINUX_ENOMEM;
    for (uint64_t offset = 0; block;) {
        got = kernel_remote_proc_file(kernel_current, target->view.process.id, request, offset, block,
                                      KERNEL_TRANSFER_BLOCK);
        if (got <= 0) break;
        if (text_add(&text, block, (size_t)got)) {
            got = -LINUX_ENOMEM;
            break;
        }
        offset += (uint64_t)got;
    }
    free(block);
    *data = text_finish(&text, got < 0, length);
    if (got < 0) return got == -LINUX_ESRCH ? -LINUX_ENOENT : (int)got;
    return *data ? 0 : -LINUX_ENOMEM;
}

// The contents of file `what` of `target`'s directory: 0 with *data, or a negative errno.
static int process_file(const KernelProcFs *fs, const Target *target, ProcessEntry what, char **data,
                        size_t *length) {
    char line[256];
    switch (what) {
    case FILE_STAT: *data = process_stat(fs, target, length); break;
    case FILE_STATUS: *data = process_status(fs, target, length); break;
    case FILE_COMM:
        snprintf(line, sizeof(line), "%s\n", target->view.task.comm);
        *data = copy_text(line, length);
        break;
    case FILE_SYSCALL: {
        // As Linux's proc_pid_syscall: "running" for a thread that runs; for one that sleeps, the
        // call it published (kernel_task_sleeping), "-1 SP PC" outside a call; "-1 0x0 0x0" for a
        // zombie, whose stack Linux has let go of (collect_syscall).
        const KernelPidSleepCall *call = &target->view.call;
        if (thread_ended(target))
            snprintf(line, sizeof(line), "-1 0x0 0x0\n");
        else if (!atomic_load_explicit(&target->view.task.sleeping, memory_order_acquire))
            snprintf(line, sizeof(line), "running\n");
        else if (call->number < 0)
            snprintf(line, sizeof(line), "%lld 0x%llx 0x%llx\n", (long long)call->number,
                     (unsigned long long)call->sp, (unsigned long long)call->pc);
        else
            snprintf(line, sizeof(line), "%lld 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx\n",
                     (long long)call->number, (unsigned long long)call->args[0], (unsigned long long)call->args[1],
                     (unsigned long long)call->args[2], (unsigned long long)call->args[3],
                     (unsigned long long)call->args[4], (unsigned long long)call->args[5],
                     (unsigned long long)call->sp, (unsigned long long)call->pc);
        *data = copy_text(line, length);
        break;
    }
    case FILE_CMDLINE:
        // Its memory says first (memory_cmdline). Where it cannot, a process reads its own arguments
        // whole, and another's as it published them, and so does another process of the same host
        // process (refactor/22-single-process.md, section 15), for the file system's are the
        // process's it was made with. A zombie has none left, as on Linux.
        if (target->view.process.state == KERNEL_PID_ZOMBIE) {
            *data = copy_text("", length);
            break;
        } else {
            int read = memory_cmdline(fs, target, data, length);
            if (read) return read < 0 ? read : 0;
        }
        if (target->own && made_for_caller(fs))
            *data = fs->cmdline_len ? copy_bytes(fs->cmdline, fs->cmdline_len, length) : copy_bytes("vmia", 5, length);
        else
            *data = copy_bytes(target->view.program.cmdline, target->view.program.cmdline_length, length);
        break;
    case FILE_ENVIRON: return private_of(fs, target, KERNEL_PROC_PRIVATE_ENVIRON, data, length);
    case FILE_MAPS: return private_of(fs, target, KERNEL_PROC_PRIVATE_MAPS, data, length);
    case FILE_AUXV: return private_of(fs, target, KERNEL_PROC_PRIVATE_AUXV, data, length);
    case FILE_STATM: {
        const GuestMemory *memory = own_memory(fs);
        size_t page = memory && memory->page_size ? memory->page_size : 4096;
        uint64_t size = target->own ? virtual_size(memory) : 0;
        KernelTaskStatus status;
        if (!target->own && target->view.process.state != KERNEL_PID_ZOMBIE && kernel_current &&
            !kernel_remote_task_status(kernel_current, target->view.process.id, target->view.process.id, &status))
            size = status.vm_size;
        // No per-page file/anonymous breakdown is published by the worker.
        snprintf(line, sizeof(line), "%llu %llu 0 0 0 0 0\n", (unsigned long long)(size / page),
                 (unsigned long long)(target->view.resident / page));
        *data = copy_text(line, length);
        break;
    }
    case FILE_OOM_SCORE_ADJ: *data = copy_text("0\n", length); break;
    case FILE_CGROUP: *data = kernel_cgroup_proc_show(fs->instance, target->view.task.cgroup, length); break;
    case FILE_OOM_SCORE:
        snprintf(line, sizeof(line), "%ld\n", oom_score(&target->view.process, target->view.resident / 4096));
        *data = copy_text(line, length);
        break;
    case FILE_MOUNTINFO: case FILE_MOUNTS:
        *data = mounts_text(fs, what == FILE_MOUNTINFO, length);
        break;
    case FILE_LIMITS: {
        // The process's own where it set them, else the instance's (kernel_ptable_nofile).
        const KernelPidRecord *process = &target->view.process;
        uint64_t nofile[2];
        kernel_ptable_nofile(process_table(fs), nofile);
        if (process->rlimits_set & (1u << 7)) memcpy(nofile, process->rlimits[7], sizeof(nofile));
        snprintf(line, sizeof(line),
                 "Limit                     Soft Limit           Hard Limit           Units     \n"
                 "Max open files            %-20llu %-20llu files     \n",
                 (unsigned long long)nofile[0], (unsigned long long)nofile[1]);
        *data = copy_text(line, length);
        break;
    }
    default: return -LINUX_ENOENT;
    }
    return *data ? 0 : -LINUX_ENOMEM;
}

// A descriptor number below fd/, or -1.
static int descriptor_number(const char *text) {
    if (!*text) return -1;
    long value = 0;
    for (const char *p = text; *p; ++p) {
        if (*p < '0' || *p > '9') return -1;
        value = value * 10 + (*p - '0');
        if (value >= GUEST_FD_LIMIT) return -1;
    }
    return (int)value;
}

// ---- The instance's memory: /proc/meminfo, /proc/zoneinfo, /proc/vmstat ---------------------------
//
// One model, which sysinfo(2) shares (core/sys_misc.h): the guest's RAM is KERNEL_RAM_KB, in one zone
// (Normal, node 0) of 4 KiB pages; what is used is the resident memory the instance's processes
// publish (kernel_ptable_usage), all of it anonymous and active; the rest is free. The instance keeps
// no page cache, slab, swap or kernel stacks of its own (the host's are the host's), so those are 0,
// as are the event counters (page faults, reclaim scans): nothing in the instance reclaims. The
// zone's watermarks are Linux's for its size (mm/page_alloc.c: min_free_kbytes = sqrt(16 * lowmem
// kB), then low and high a watermark_scale_factor of 10 apart), so that lmkd's reserve is as on a
// machine of that memory.
enum { MEMORY_MEMINFO, MEMORY_ZONEINFO, MEMORY_VMSTAT };

typedef struct {
    uint64_t total, used, free; // in 4 KiB pages
    uint64_t min, low, high;
} MemoryModel;

static MemoryModel memory_model(const KernelProcFs *fs) {
    uint64_t resident;
    kernel_ptable_usage(process_table(fs), &resident);
    MemoryModel m = {.total = (uint64_t)KERNEL_RAM_KB / 4, .free = kernel_free_kb(resident) / 4};
    m.used = m.total - m.free;
    uint64_t min_kb = 0;
    while ((min_kb + 1) * (min_kb + 1) <= (uint64_t)KERNEL_RAM_KB * 16) ++min_kb; // int_sqrt
    if (min_kb < 128) min_kb = 128;
    if (min_kb > 262144) min_kb = 262144;
    m.min = min_kb / 4;
    uint64_t step = m.total * 10 / 10000;
    if (step < m.min / 4) step = m.min / 4;
    m.low = m.min + step;
    m.high = m.low + step;
    return m;
}

static char *memory_report(const KernelProcFs *fs, int which, size_t *length) {
    MemoryModel m = memory_model(fs);
    unsigned long long total = m.total, used = m.used, free_pages = m.free;
    size_t size = 16384;
    char *text = malloc(size);
    if (!text) return NULL;
    size_t n = 0;
#define PUT(...) (n += (size_t)snprintf(text + n, n < size ? size - n : 0, __VA_ARGS__))
    if (which == MEMORY_MEMINFO) {
        // fs/proc/meminfo.c's lines, in its order, as x86-64 has them.
        PUT("MemTotal:       %8llu kB\nMemFree:        %8llu kB\nMemAvailable:   %8llu kB\n", total * 4,
            free_pages * 4, free_pages * 4);
        PUT("Buffers:        %8d kB\nCached:         %8d kB\nSwapCached:     %8d kB\n", 0, 0, 0);
        PUT("Active:         %8llu kB\nInactive:       %8d kB\n", used * 4, 0);
        PUT("Active(anon):   %8llu kB\nInactive(anon): %8d kB\n", used * 4, 0);
        PUT("Active(file):   %8d kB\nInactive(file): %8d kB\n", 0, 0);
        PUT("Unevictable:    %8d kB\nMlocked:        %8d kB\n", 0, 0);
        PUT("SwapTotal:      %8d kB\nSwapFree:       %8d kB\n", 0, 0);
        PUT("Dirty:          %8d kB\nWriteback:      %8d kB\n", 0, 0);
        PUT("AnonPages:      %8llu kB\nMapped:         %8d kB\nShmem:          %8d kB\n", used * 4, 0, 0);
        PUT("KReclaimable:   %8d kB\nSlab:           %8d kB\nSReclaimable:   %8d kB\nSUnreclaim:     %8d kB\n",
            0, 0, 0, 0);
        PUT("KernelStack:    %8d kB\nPageTables:     %8d kB\n", 0, 0);
        PUT("NFS_Unstable:   %8d kB\nBounce:         %8d kB\nWritebackTmp:   %8d kB\n", 0, 0, 0);
        PUT("CommitLimit:    %8llu kB\nCommitted_AS:   %8llu kB\n", total * 4 / 2, used * 4);
        PUT("VmallocTotal:   %8llu kB\nVmallocUsed:    %8d kB\nVmallocChunk:   %8d kB\n", 34359738367ull, 0, 0);
        PUT("Percpu:         %8d kB\nHardwareCorrupted: %5d kB\n", 0, 0);
        PUT("AnonHugePages:  %8d kB\nShmemHugePages: %8d kB\nShmemPmdMapped: %8d kB\n", 0, 0, 0);
        PUT("FileHugePages:  %8d kB\nFilePmdMapped:  %8d kB\n", 0, 0);
        PUT("HugePages_Total:   %5d\nHugePages_Free:    %5d\nHugePages_Rsvd:    %5d\nHugePages_Surp:    %5d\n",
            0, 0, 0, 0);
        PUT("Hugepagesize:   %8d kB\nHugetlb:        %8d kB\n", 2048, 0);
    } else if (which == MEMORY_ZONEINFO) {
        // mm/vmstat.c's zoneinfo_show_print for the one zone; its per-node stats are the node's.
        PUT("Node 0, zone   Normal\n  per-node stats\n");
        PUT("      nr_inactive_anon 0\n      nr_active_anon %llu\n      nr_inactive_file 0\n"
            "      nr_active_file 0\n      nr_unevictable 0\n      nr_slab_reclaimable 0\n"
            "      nr_slab_unreclaimable 0\n      nr_isolated_anon 0\n      nr_isolated_file 0\n"
            "      workingset_nodes 0\n      workingset_refault_anon 0\n      workingset_refault_file 0\n"
            "      workingset_activate_anon 0\n      workingset_activate_file 0\n"
            "      workingset_restore_anon 0\n      workingset_restore_file 0\n      workingset_nodereclaim 0\n"
            "      nr_anon_pages %llu\n      nr_mapped    0\n      nr_file_pages 0\n      nr_dirty     0\n"
            "      nr_writeback 0\n      nr_writeback_temp 0\n      nr_shmem     0\n      nr_shmem_hugepages 0\n"
            "      nr_shmem_pmdmapped 0\n      nr_file_hugepages 0\n      nr_file_pmdmapped 0\n"
            "      nr_anon_transparent_hugepages 0\n      nr_vmscan_write 0\n"
            "      nr_vmscan_immediate_reclaim 0\n      nr_dirtied   0\n      nr_written   0\n"
            "      nr_kernel_misc_reclaimable 0\n      nr_kernel_stack 0\n      nr_page_table_pages 0\n"
            "      nr_swapcached 0\n", used, used);
        PUT("  pages free     %llu\n        boost    0\n        min      %llu\n        low      %llu\n"
            "        high     %llu\n        spanned  %llu\n        present  %llu\n        managed  %llu\n"
            "        cma      0\n        protection: (0, 0, 0, 0, 0)\n",
            free_pages, (unsigned long long)m.min, (unsigned long long)m.low, (unsigned long long)m.high, total,
            total, total);
        PUT("      nr_free_pages %llu\n      nr_zone_inactive_anon 0\n      nr_zone_active_anon %llu\n"
            "      nr_zone_inactive_file 0\n      nr_zone_active_file 0\n      nr_zone_unevictable 0\n"
            "      nr_zone_write_pending 0\n      nr_mlock     0\n      nr_bounce    0\n      nr_zspages   0\n"
            "      nr_free_cma  0\n      numa_hit     0\n      numa_miss    0\n      numa_foreign 0\n"
            "      numa_interleave 0\n      numa_local   0\n      numa_other   0\n  pagesets\n",
            free_pages, used);
        for (int cpu = 0; cpu < kernel_online_cpus() && n < size; ++cpu)
            PUT("    cpu: %d\n              count: 0\n              high:  0\n              batch: 1\n"
                "  vm stats threshold: 0\n", cpu);
        PUT("  node_unreclaimable:  0\n  start_pfn:           %llu\n", 1048576ull);
    } else {
        // mm/vmstat.c's vmstat_text: the zone, node and event counters Linux has.
        PUT("nr_free_pages %llu\nnr_zone_inactive_anon 0\nnr_zone_active_anon %llu\nnr_zone_inactive_file 0\n"
            "nr_zone_active_file 0\nnr_zone_unevictable 0\nnr_zone_write_pending 0\nnr_mlock 0\nnr_bounce 0\n"
            "nr_zspages 0\nnr_free_cma 0\nnuma_hit 0\nnuma_miss 0\nnuma_foreign 0\nnuma_interleave 0\n"
            "numa_local 0\nnuma_other 0\n", free_pages, used);
        PUT("nr_inactive_anon 0\nnr_active_anon %llu\nnr_inactive_file 0\nnr_active_file 0\nnr_unevictable 0\n"
            "nr_slab_reclaimable 0\nnr_slab_unreclaimable 0\nnr_isolated_anon 0\nnr_isolated_file 0\n"
            "workingset_nodes 0\nworkingset_refault_anon 0\nworkingset_refault_file 0\n"
            "workingset_activate_anon 0\nworkingset_activate_file 0\nworkingset_restore_anon 0\n"
            "workingset_restore_file 0\nworkingset_nodereclaim 0\nnr_anon_pages %llu\nnr_mapped 0\n"
            "nr_file_pages 0\nnr_dirty 0\nnr_writeback 0\nnr_writeback_temp 0\nnr_shmem 0\n"
            "nr_shmem_hugepages 0\nnr_shmem_pmdmapped 0\nnr_file_hugepages 0\nnr_file_pmdmapped 0\n"
            "nr_anon_transparent_hugepages 0\nnr_vmscan_write 0\nnr_vmscan_immediate_reclaim 0\nnr_dirtied 0\n"
            "nr_written 0\nnr_kernel_misc_reclaimable 0\nnr_kernel_stack 0\nnr_page_table_pages 0\n"
            "nr_swapcached 0\n", used, used);
        // vm_dirty_thresholds: dirty_background_ratio 10 and dirty_ratio 20 of what is free.
        PUT("nr_dirty_threshold %llu\nnr_dirty_background_threshold %llu\n", free_pages / 5, free_pages / 10);
        static const char *const events[] = {
            "pgpgin", "pgpgout", "pswpin", "pswpout", "pgalloc_dma", "pgalloc_dma32", "pgalloc_normal",
            "pgalloc_movable", "allocstall_dma", "allocstall_dma32", "allocstall_normal", "allocstall_movable",
            "pgskip_dma", "pgskip_dma32", "pgskip_normal", "pgskip_movable", "pgfree", "pgactivate",
            "pgdeactivate", "pglazyfree", "pgfault", "pgmajfault", "pglazyfreed", "pgrefill", "pgreuse",
            "pgsteal_kswapd", "pgsteal_direct", "pgscan_kswapd", "pgscan_direct", "pgscan_direct_throttle",
            "pgscan_anon", "pgscan_file", "pgsteal_anon", "pgsteal_file", "pginodesteal", "slabs_scanned",
            "kswapd_inodesteal", "kswapd_low_wmark_hit_quickly", "kswapd_high_wmark_hit_quickly", "pageoutrun",
            "pgrotated", "drop_pagecache", "drop_slab", "oom_kill", "pgmigrate_success", "pgmigrate_fail",
            "compact_stall", "compact_fail", "compact_success", "unevictable_pgs_culled",
            "unevictable_pgs_scanned", "unevictable_pgs_rescued", "unevictable_pgs_mlocked",
            "unevictable_pgs_munlocked", "unevictable_pgs_cleared", "unevictable_pgs_stranded",
            "thp_fault_alloc", "thp_fault_fallback", "swap_ra", "swap_ra_hit",
        };
        for (size_t i = 0; i < sizeof(events) / sizeof(events[0]); ++i) PUT("%s 0\n", events[i]);
    }
#undef PUT
    if (n >= size) {
        free(text);
        return NULL;
    }
    *length = n;
    return text;
}

// The contents of the regular file at `path` outside the process directories, or NULL with *ino
// 0 when there is none.
static char *generate(const KernelProcFs *fs, const char *path, size_t *length, uint64_t *ino) {
    *ino = 0;
    if (!strcmp(path, "meminfo")) {
        *ino = 1002;
        return memory_report(fs, MEMORY_MEMINFO, length);
    }
    if (!strcmp(path, "zoneinfo")) {
        *ino = 1018;
        return memory_report(fs, MEMORY_ZONEINFO, length);
    }
    if (!strcmp(path, "vmstat")) {
        *ino = 1019;
        return memory_report(fs, MEMORY_VMSTAT, length);
    }
    if (!strcmp(path, QTAG_DIR "/stats")) *ino = QTAG_STATS;
    else if (!strcmp(path, QTAG_DIR "/iface_stat_all")) *ino = QTAG_ALL;
    else if (!strcmp(path, QTAG_DIR "/iface_stat_fmt")) *ino = QTAG_FMT;
    if (*ino) return qtag_report(fs->instance, (unsigned)*ino, length);
    if (!strcmp(path, "binder/trace")) {
        *ino = 1501;
        return kernel_binder_trace_render(fs->instance, 1, length);
    }
    if (!strcmp(path, "binder/stats")) {
        *ino = 1502;
        return kernel_binder_trace_render(fs->instance, 0, length);
    }
    for (size_t i = 0; i < sizeof(fixed_files) / sizeof(fixed_files[0]); ++i)
        if (!strcmp(path, fixed_files[i].name)) {
            *ino = fixed_files[i].ino;
            return copy_text(fixed_files[i].text, length);
        }
    for (size_t i = 0; i < sizeof(identity_files) / sizeof(identity_files[0]); ++i)
        if (!strcmp(path, identity_files[i].name)) {
            *ino = identity_files[i].ino;
            if (identity_files[i].file == KERNEL_NET_PROC_DEV) {
                KernelNetTraffic totals[KNET_INTERFACES];
                kernel_net_snapshot(fs->instance, totals, NULL, NULL);
                return kernel_net_render_dev(totals, length);
            }
            return kernel_net_render_instance(fs->instance, identity_files[i].file, length);
        }
    for (size_t i = 0; i < sizeof(socket_files) / sizeof(socket_files[0]); ++i)
        if (!strcmp(path, socket_files[i].name)) {
            *ino = socket_files[i].ino;
            return kernel_loopback_render_proc(socket_files[i].protocol, socket_files[i].ipv6,
                                               fs->instance ? next_socket : NULL, fs->instance, length);
        }
    if (!strcmp(path, "sys/fs/lease-break-time")) {
        char line[16];
        snprintf(line, sizeof(line), "%u\n", kernel_lease_break_time(fs->instance));
        return *ino = 1009, copy_text(line, length);
    }
    static const char *const sysvipc[] = {"sysvipc/msg", "sysvipc/sem", "sysvipc/shm"};
    for (unsigned kind = 0; kind < 3; ++kind)
        if (!strcmp(path, sysvipc[kind])) {
            *ino = 1401 + kind;
            return kernel_sysv_render_proc(fs->instance, kind, length);
        }
    if (!strcmp(path, "filesystems")) return *ino = 1010, filesystems(length);
    if (!strcmp(path, "cgroups")) return *ino = 1017, kernel_cgroup_proc_list(fs->instance, length);
    if (!strcmp(path, "cpuinfo")) return *ino = 1001, cpuinfo(fs, length);
    if (!strcmp(path, "uptime")) return *ino = 1003, uptime(length);
    if (!strcmp(path, "devices")) return *ino = 1012, devices(length);
    if (!strcmp(path, "sys/kernel/random/uuid")) return *ino = 1013, random_uuid(length);
    return NULL;
}

// /proc/sys/user/max_user_namespaces: the user namespace the opener is in has one of its own
// (core/instance/user_namespace.h), so the file is proc_userns.c's, as uid_map is.
#define MAX_USER_NAMESPACES "sys/user/max_user_namespaces"
enum { MAX_USER_NAMESPACES_INO = 1014 };

static int user_namespace_limits(const KernelProcFs *fs) { return process_table(fs) != NULL; }

// ---- Directories ------------------------------------------------------------------------------

// /proc/sys and the directories below it hold the generated files whose names start with "sys/".
static size_t sys_names(const KernelProcFs *fs, const char **names) {
    size_t count = 0;
    for (size_t i = 0; i < sizeof(fixed_files) / sizeof(fixed_files[0]); ++i)
        if (!strncmp(fixed_files[i].name, "sys/", 4)) names[count++] = fixed_files[i].name;
    for (size_t i = 0; i < sizeof(identity_files) / sizeof(identity_files[0]); ++i)
        if (!strncmp(identity_files[i].name, "sys/", 4)) names[count++] = identity_files[i].name;
    names[count++] = "sys/fs/lease-break-time";
    names[count++] = "sys/fs/binfmt_misc/status";
    names[count++] = "sys/kernel/random/uuid";
    if (user_namespace_limits(fs)) names[count++] = MAX_USER_NAMESPACES;
    for (size_t i = 0; i < SYSCTL_LIMIT; ++i)
        if (proc_sysctl_find(fs, sysctl_names[i]) >= 0) names[count++] = sysctl_names[i];
    return count;
}
enum { SYS_NAMES = sizeof(fixed_files) / sizeof(fixed_files[0]) + sizeof(identity_files) / sizeof(identity_files[0]) +
                   4 + SYSCTL_LIMIT };

// The name below `directory` that `name` starts with, as its length, or 0 when it is not below.
static size_t below(const char *directory, const char *name) {
    size_t length = strlen(directory);
    if (strncmp(name, directory, length) || name[length] != '/') return 0;
    const char *slash = strchr(name + length + 1, '/');
    return slash ? (size_t)(slash - name) : strlen(name);
}

// A directory's inode: 1300 for /proc/sys, and one from its name for those below it.
static uint64_t sys_ino(const char *path) {
    uint64_t hash = 5381;
    for (const char *p = path; *p; ++p) hash = hash * 33 + (unsigned char)*p;
    return strcmp(path, "sys") ? 1301 + hash % 699 : 1300;
}

static int sys_directory(const KernelProcFs *fs, const char *path) {
    const char *names[SYS_NAMES];
    size_t count = sys_names(fs, names);
    for (size_t i = 0; i < count; ++i)
        if (below(path, names[i])) return 1;
    return 0;
}

static int sys_entries(const KernelProcFs *fs, const char *path, KernelDirEntry **entries, size_t *count) {
    const char *names[SYS_NAMES];
    size_t total = sys_names(fs, names);
    if (!(*entries = malloc((total + 2) * sizeof(**entries)))) return -LINUX_ENOMEM;
    const char *parent_end = strrchr(path, '/');
    char parent[KERNEL_PATH_MAX];
    snprintf(parent, sizeof(parent), "%.*s", parent_end ? (int)(parent_end - path) : 0, path);
    (*entries)[0] = (KernelDirEntry){".", sys_ino(path), KERNEL_DT_DIR};
    (*entries)[1] = (KernelDirEntry){"..", parent_end ? sys_ino(parent) : 1000, KERNEL_DT_DIR};
    *count = 2;
    for (size_t i = 0; i < total; ++i) {
        size_t end = below(path, names[i]);
        if (!end) continue;
        char child[KERNEL_PATH_MAX];
        snprintf(child, sizeof(child), "%.*s", (int)end, names[i]);
        const char *leaf = child + strlen(path) + 1;
        int seen = 0;
        for (size_t j = 2; j < *count && !seen; ++j) seen = !strcmp((*entries)[j].name, leaf);
        if (seen) continue;
        KernelDirEntry *entry = &(*entries)[(*count)++];
        *entry = (KernelDirEntry){.ino = sys_ino(child), .type = KERNEL_DT_DIR};
        if (!names[i][end]) {
            int setting = proc_sysctl_find(fs, child);
            if (setting >= 0) entry->ino = 1040 + (unsigned)setting;
            else if (!strcmp(child, MAX_USER_NAMESPACES)) entry->ino = MAX_USER_NAMESPACES_INO;
            else {
                size_t length = 0;
                free(generate(fs, child, &length, &entry->ino));
            }
            entry->type = KERNEL_DT_REG;
        }
        snprintf(entry->name, sizeof(entry->name), "%s", leaf);
    }
    return 0;
}

static KernelDirEntry *grow_entries(KernelDirEntry *entries, size_t count, size_t more) {
    KernelDirEntry *grown = realloc(entries, (count + more) * sizeof(*entries));
    if (!grown) free(entries);
    return grown;
}

static int list_numbers(KernelDirEntry **entries, size_t *count, const int32_t *ids, int found) {
    if (found <= 0) return 0;
    if (!(*entries = grow_entries(*entries, *count, (size_t)found))) return -LINUX_ENOMEM;
    for (int i = 0; i < found; ++i) {
        KernelDirEntry *entry = &(*entries)[(*count)++];
        *entry = (KernelDirEntry){.ino = process_ino(ids[i], INO_DIRECTORY), .type = KERNEL_DT_DIR};
        snprintf(entry->name, sizeof(entry->name), "%d", ids[i]);
    }
    return 0;
}

// /proc itself: its files, and a directory for each process.
static int root_entries(const KernelProcFs *fs, uint64_t options, KernelDirEntry **entries, size_t *count) {
    static const KernelDirEntry root[] = {
        {".", 1000, KERNEL_DT_DIR}, {"..", 1, KERNEL_DT_DIR}, {"self", 1100, KERNEL_DT_LNK},
        {"thread-self", 1101, KERNEL_DT_LNK}, {"mounts", 1102, KERNEL_DT_LNK},
        {"cpuinfo", 1001, KERNEL_DT_REG}, {"meminfo", 1002, KERNEL_DT_REG},
        {"uptime", 1003, KERNEL_DT_REG}, {"version", 1004, KERNEL_DT_REG}, {"loadavg", 1005, KERNEL_DT_REG},
        {"stat", 1006, KERNEL_DT_REG}, {"net", 1200, KERNEL_DT_DIR}, {"sys", 1300, KERNEL_DT_DIR},
        {"filesystems", 1010, KERNEL_DT_REG}, {"cmdline", 1011, KERNEL_DT_REG},
        {"devices", 1012, KERNEL_DT_REG}, {"cgroups", 1017, KERNEL_DT_REG},
        {"sysvipc", 1400, KERNEL_DT_DIR}, {"binder", 1500, KERNEL_DT_DIR},
        {"zoneinfo", 1018, KERNEL_DT_REG}, {"vmstat", 1019, KERNEL_DT_REG},
        {"kmsg", 1016, KERNEL_DT_REG}, {"pressure", 1600, KERNEL_DT_DIR}, // optional, these two
    };
    if (!(*entries = malloc(sizeof(root)))) return -LINUX_ENOMEM;
    *count = 0;
    for (size_t i = 0; i < sizeof(root) / sizeof(root[0]); ++i) {
        if (root[i].ino == 1016 && !(fs->instance && fs->instance->kmsg)) continue;
        if (root[i].ino == 1600 && !resident_pressure(fs)) continue;
        (*entries)[(*count)++] = root[i];
    }
    KernelProcessTable *table = process_table(fs);
    int32_t own = (int32_t)pid_of(fs);
    if (!table) return list_numbers(entries, count, &own, 1);
    if (kernel_policy_process(0, KERNEL_POLICY_PROCESS_LIST)) return 0;
    int32_t *ids = malloc(KERNEL_PID_SLOTS * sizeof(*ids));
    if (!ids) return -LINUX_ENOMEM;
    int found = kernel_ptable_list(table, 0, 0, ids, KERNEL_PID_SLOTS);
    // hidepid=invisible and ptraceable: what the caller may not stat is not listed (proc_pid_readdir).
    unsigned hide = (unsigned)(options & KERNEL_PROC_HIDEPID_MASK);
    if (hide == KERNEL_PROC_HIDEPID_INVISIBLE || hide == KERNEL_PROC_HIDEPID_NOT_PTRACEABLE) {
        int kept = 0;
        for (int i = 0; i < found; ++i) {
            KernelPidView view;
            if (!view_of(fs, ids[i], &view) && !hidepid_check(fs, options, &view, 0, 0)) ids[kept++] = ids[i];
        }
        found = kept;
    }
    int error = list_numbers(entries, count, ids, found);
    free(ids);
    return error;
}

static int process_entries_of(const Target *target, KernelDirEntry **entries, size_t *count) {
    int32_t id = target->view.task.id;
    size_t fixed = sizeof(process_entries) / sizeof(process_entries[0]);
    if (!(*entries = malloc((fixed + 2) * sizeof(**entries)))) return -LINUX_ENOMEM;
    uint64_t parent = target->thread_dir ? process_ino(target->view.process.id, DIR_TASK) : 1000;
    (*entries)[0] = (KernelDirEntry){".", process_ino(id, INO_DIRECTORY), KERNEL_DT_DIR};
    (*entries)[1] = (KernelDirEntry){"..", parent, KERNEL_DT_DIR};
    *count = 2;
    for (size_t i = 0; i < fixed; ++i) {
        if (target->thread_dir && process_entries[i].what == DIR_TASK) continue;
        if ((userns_entry(process_entries[i].what) || process_entries[i].what == DIR_NAMESPACES) &&
            !userns_visible()) continue;
        KernelDirEntry *entry = &(*entries)[(*count)++];
        *entry = (KernelDirEntry){.ino = process_ino(id, process_entries[i].what), .type = process_entries[i].type};
        snprintf(entry->name, sizeof(entry->name), "%s", process_entries[i].name);
    }
    return 0;
}

// A procfs mount lives in a worker, but self refers to the calling task's
// active file state. An inline process can use a different table or cwd.
static KernelFiles *proc_files(const KernelProcFs *fs) {
    KernelTask *task = kernel_current;
    return task && task->process && task->process->instance == fs->instance ? kernel_task_files(task) : NULL;
}

static GuestFdTable *proc_fds(const KernelProcFs *fs) {
    KernelFiles *files = proc_files(fs);
    return files ? files->table : fs->files;
}

typedef struct {
    KernelProcFs *fs;
    unsigned flags;
} QtagControl;

static int qtag_stat(void *object, KernelStat *out) {
    (void)object;
    *out = (KernelStat){.ino = QTAG_CTRL, .mode = 0100222, .gid = QTAG_ACCT_GID, .nlink = 1, .blksize = 4096};
    return 0;
}

// t fd [tag [uid]], u fd, s set uid, d tag [uid]. Decimal tags occupy bits 63..32.
static int64_t qtag_write(void *object, const void *data, size_t size, unsigned flags) {
    (void)flags;
    QtagControl *ctrl = object;
    if (!size || size > 128) return -LINUX_EINVAL;
    const unsigned char *p = data, *end = p + size;
    unsigned cmd = *p++, n = 0;
    uint64_t args[3] = {0};
    while (p < end) {
        if (!isspace(*p)) return -LINUX_EINVAL;
        while (p < end && isspace(*p)) p++;
        if (p == end) break;
        if (n == 3 || !isdigit(*p)) return -LINUX_EINVAL;
        while (p < end && isdigit(*p)) {
            unsigned digit = *p++ - '0';
            if (args[n] > (UINT64_MAX - digit) / 10) return -LINUX_EINVAL;
            args[n] = args[n] * 10 + digit;
        }
        n++;
    }
    if (!n || (cmd == 's' && (n != 2 || args[0] >= KNET_SETS)) ||
        (cmd == 'u' && n != 1) || (cmd == 'd' && n > 2) ||
        (cmd != 's' && cmd != 'u' && cmd != 'd' && cmd != 't')) return -LINUX_EINVAL;
    const KernelCredentials *cred = kernel_cred_current();
    unsigned uid_arg = cmd == 't' ? 2 : 1;
    uint32_t uid = cred->fsuid;
    if (n > uid_arg) {
        if (args[uid_arg] >= UINT32_MAX) return -LINUX_EINVAL;
        uid = kernel_cred_canonical_id(kernel_current, KERNEL_UID_MAP, (uint32_t)args[uid_arg]);
        if (uid == UINT32_MAX) return -LINUX_EINVAL;
    }
    if ((cmd == 's' || uid != cred->fsuid) && cred->fsuid && !kernel_cred_in_group(cred, QTAG_ACCT_GID))
        return -LINUX_EPERM;
    uint64_t raw = cmd == 'd' ? args[0] : cmd == 't' ? args[1] : 0;
    if ((uint32_t)raw) return -LINUX_EINVAL;
    uint32_t tag = (uint32_t)(raw >> 32);
    int result;
    if (cmd == 's') result = kernel_net_set_counter(ctrl->fs->instance, uid, (unsigned)args[0]);
    else if (cmd == 'd') result = kernel_net_delete(ctrl->fs->instance, uid, tag);
    else {
        if (args[0] >= GUEST_FD_LIMIT) return -LINUX_EBADF;
        GuestFileDescription *file = guest_fd_acquire(proc_fds(ctrl->fs), (int)args[0]);
        if (!file) return -LINUX_EBADF;
        result = guest_socket_account_tag(*guest_file_resource(file), cmd == 'u', uid, tag);
        guest_file_release(file);
    }
    return result ? result : (int64_t)size;
}

static int qtag_flags(void *object) { return (int)((QtagControl *)object)->flags; }

static int qtag_open(KernelProcFs *fs, uint64_t flags, KernelOpened *out) {
    static const KernelFileOps qtag_ops = {
        .scope = KSCOPE_PROCESS, .get_flags = qtag_flags, .stat = qtag_stat, .write = qtag_write, .close = free,
    };
    if (flags & KOPEN_DIRECTORY) return -LINUX_ENOTDIR;
    if (!(flags & KOPEN_PATH) && (flags & KOPEN_ACCMODE) != KOPEN_WRONLY) return -LINUX_EACCES;
    QtagControl *file = malloc(sizeof(*file));
    if (!file) return -LINUX_ENOMEM;
    *file = (QtagControl){.fs = fs, .flags = (unsigned)flags};
    *out = (KernelOpened){.resource = {.kind = GUEST_FILE_KERNEL, .ops = &qtag_ops, .metadata = file}};
    return 0;
}

#define QUOTA_DIR "net/xt_quota"
typedef struct {
    Instance *instance;
    uint32_t generation;
    unsigned flags;
    size_t position;
    char name[KXT_NAME];
} QuotaFile;

static uint64_t quota_ino(uint32_t generation) { return (UINT64_C(1) << 40) + generation; }
static int quota_stat(void *obj, KernelStat *out) {
    QuotaFile *file = obj;
    *out = (KernelStat){.ino = quota_ino(file->generation), .mode = 0100644, .nlink = 1, .blksize = 4096};
    return 0;
}

static int64_t quota_read(void *obj, void *buffer, size_t length, unsigned flags) {
    (void)flags;
    QuotaFile *file = obj;
    if ((file->flags & KOPEN_ACCMODE) == KOPEN_WRONLY) return -LINUX_EBADF;
    uint64_t value;
    int error = kernel_xt_quota(file->instance, file->name, &file->generation, &value, 0);
    if (error) return error;
    char line[24];
    size_t size = (size_t)snprintf(line, sizeof(line), "%llu\n", (unsigned long long)value);
    if (file->position >= size) return 0;
    if (length > size - file->position) length = size - file->position;
    memcpy(buffer, line + file->position, length);
    file->position += length;
    return (int64_t)length;
}

static int64_t quota_write(void *obj, const void *buffer, size_t length, unsigned flags) {
    (void)flags;
    QuotaFile *file = obj;
    if (!(file->flags & KOPEN_ACCMODE)) return -LINUX_EBADF;
    const uint8_t *p = buffer;
    if (!length || length > 21) return -LINUX_EINVAL;
    size_t digits = length - (p[length - 1] == '\n');
    if (!digits) return -LINUX_EINVAL;
    uint64_t value = 0;
    for (size_t n = 0; n < digits; n++) {
        unsigned digit = p[n] - '0';
        if (digit > 9 || value > (UINT64_MAX - digit) / 10) return -LINUX_EINVAL;
        value = value * 10 + digit;
    }
    int error = kernel_xt_quota(file->instance, file->name, &file->generation, &value, 1);
    return error ? error : (int64_t)length;
}

static int quota_flags(void *obj) { return (int)((QuotaFile *)obj)->flags; }
static int64_t quota_seek(void *obj, int64_t offset, int whence) {
    return proc_seek_position(&((QuotaFile *)obj)->position, offset, whence);
}

static int quota_open(KernelProcFs *fs, const char *name, uint64_t flags, KernelOpened *out) {
    static const KernelFileOps quota_ops = {
        .scope = KSCOPE_PROCESS, .get_flags = quota_flags, .stat = quota_stat, .read = quota_read,
        .write = quota_write, .lseek = quota_seek, .close = free,
    };
    uint32_t generation = 0;
    uint64_t value;
    int error = kernel_xt_quota(fs->instance, name, &generation, &value, 0);
    if (error) return error;
    if (flags & KOPEN_DIRECTORY) return -LINUX_ENOTDIR;
    const KernelCredentials *cred = kernel_cred_current();
    if (!(flags & KOPEN_PATH) && (flags & KOPEN_ACCMODE) && cred->fsuid &&
        !kernel_cred_capable(cred, KERNEL_CAP_DAC_OVERRIDE)) return -LINUX_EACCES;
    QuotaFile *file = malloc(sizeof(*file));
    if (!file) return -LINUX_ENOMEM;
    *file = (QuotaFile){.instance = fs->instance, .generation = generation, .flags = (unsigned)flags};
    strcpy(file->name, name);
    *out = (KernelOpened){.resource = {.kind = GUEST_FILE_KERNEL, .ops = &quota_ops, .metadata = file}};
    return 0;
}

static int quota_entries(Instance *instance, KernelDirEntry **entries, size_t *count) {
    KernelXtQuota names[KXT_QUOTAS];
    unsigned n = kernel_xt_names(instance, names);
    *count = n + 2;
    KernelDirEntry *dir = calloc(*count, sizeof(*dir));
    if (!dir) return -LINUX_ENOMEM;
    dir[0] = (KernelDirEntry){".", 1230, KERNEL_DT_DIR};
    dir[1] = (KernelDirEntry){"..", 1200, KERNEL_DT_DIR};
    for (unsigned j = 0; j < n; j++) {
        dir[j+2].ino = quota_ino(names[j].generation);
        dir[j+2].type = KERNEL_DT_REG;
        strcpy(dir[j+2].name, names[j].name);
    }
    *entries = dir;
    return 0;
}

// May the caller look at the descriptors of process `target`, not its own (ptrace's READ_FSCREDS),
// judged by the record this /proc shows of it? 0, or -EACCES, as Linux's proc_fd_access_allowed.
static int may_see_descriptors(const Target *target) {
    if (!kernel_current) return -LINUX_EACCES;
    KernelPtraceCredentials cred = kernel_ptrace_credentials(&target->view.task.cred);
    return kernel_ptrace_may_attach(kernel_task_cred(kernel_current), &cred, (int)target->view.process.dumpable,
                                    KERNEL_PTRACE_FSCREDS)
               ? -LINUX_EACCES
               : 0;
}

static int descriptor_entries(const KernelProcFs *fs, const Target *target, ProcessEntry kind,
                              KernelDirEntry **entries, size_t *count) {
    int32_t id = target->view.task.id;
    unsigned base = kind == DIR_FD ? INO_DESCRIPTORS : INO_FDINFO;
    uint8_t type = kind == DIR_FD ? KERNEL_DT_LNK : KERNEL_DT_REG;
    if (!target->own) {
        int error = may_see_descriptors(target);
        if (error) return error;
        // A transfer block at a time, each from the one after the last: as many as are open.
        enum { REMOTE_BATCH = KERNEL_TRANSFER_BLOCK / sizeof(int32_t) };
        int32_t *fds = NULL;
        size_t n = 0, capacity = 0;
        for (;;) {
            if (capacity - n < REMOTE_BATCH) {
                int32_t *grown = realloc(fds, (capacity + REMOTE_BATCH) * sizeof(*fds));
                if (!grown) {
                    free(fds);
                    return -LINUX_ENOMEM;
                }
                fds = grown;
                capacity += REMOTE_BATCH;
            }
            int first = n ? fds[n - 1] + 1 : 0;
            int64_t got = kernel_remote_fd_list(kernel_current, target->view.process.id, first, fds + n, REMOTE_BATCH);
            if (got < 0 || got > REMOTE_BATCH) { // more than asked for is a broken answer
                free(fds);
                return got < 0 ? (int)got : -LINUX_EIO;
            }
            n += (size_t)got;
            if ((size_t)got < REMOTE_BATCH || n >= GUEST_FD_LIMIT) break;
        }
        size_t total = 2 + n;
        if (!(*entries = malloc(total * sizeof(**entries)))) {
            free(fds);
            return -LINUX_ENOMEM;
        }
        (*entries)[0] = (KernelDirEntry){".", process_ino(id, kind), KERNEL_DT_DIR};
        (*entries)[1] = (KernelDirEntry){"..", process_ino(id, INO_DIRECTORY), KERNEL_DT_DIR};
        *count = 2;
        for (size_t i = 0; i < n; ++i) {
            KernelDirEntry *entry = &(*entries)[(*count)++];
            *entry = (KernelDirEntry){.ino = process_ino(id, base + (unsigned)fds[i]), .type = type};
            snprintf(entry->name, sizeof(entry->name), "%d", fds[i]);
        }
        free(fds);
        return 0;
    }
    const GuestFdTable *table = proc_fds(fs);
    size_t available = 2;
    for (int fd = guest_fd_next(table, 0); fd >= 0; fd = guest_fd_next(table, fd + 1)) ++available;
    if (!(*entries = malloc(available * sizeof(**entries)))) return -LINUX_ENOMEM;
    (*entries)[0] = (KernelDirEntry){".", process_ino(id, kind), KERNEL_DT_DIR};
    (*entries)[1] = (KernelDirEntry){"..", process_ino(id, INO_DIRECTORY), KERNEL_DT_DIR};
    *count = 2;
    // Another thread sharing the table may open descriptors after they were counted: those are
    // left out, as they would be had they been opened after the listing.
    for (int fd = guest_fd_next(table, 0); fd >= 0 && *count < available; fd = guest_fd_next(table, fd + 1)) {
        KernelDirEntry *entry = &(*entries)[(*count)++];
        *entry = (KernelDirEntry){.ino = process_ino(id, base + (unsigned)fd), .type = type};
        snprintf(entry->name, sizeof(entry->name), "%d", fd);
    }
    return 0;
}

static int task_entries(const KernelProcFs *fs, const Target *target, KernelDirEntry **entries, size_t *count) {
    int32_t pid = target->view.process.id;
    if (!(*entries = malloc(2 * sizeof(**entries)))) return -LINUX_ENOMEM;
    (*entries)[0] = (KernelDirEntry){".", process_ino(pid, DIR_TASK), KERNEL_DT_DIR};
    (*entries)[1] = (KernelDirEntry){"..", process_ino(pid, INO_DIRECTORY), KERNEL_DT_DIR};
    *count = 2;
    KernelProcessTable *table = process_table(fs);
    if (!table) return list_numbers(entries, count, &pid, 1);
    int32_t *ids = malloc(KERNEL_PID_SLOTS * sizeof(*ids));
    if (!ids) return -LINUX_ENOMEM;
    int found = kernel_ptable_threads(table, pid, ids, KERNEL_PID_SLOTS);
    // The threads of a zombie are gone, as on Linux; its own entry stays.
    int error = list_numbers(entries, count, ids, found);
    free(ids);
    return error;
}

// ---- KernelFsOps ------------------------------------------------------------------------------

// A link of another process that the table cannot answer, or a link or directory of its memory.
static int forbidden(const Target *target, int entry) { return process_entries[entry].own && !target->own; }

// fdinfo identifies a slot in this process's table. Its open file holds no reference to
// the description in that slot. Even an unread fdinfo sees what next occupies the slot.
// Its mode, which every way of looking at it gives: a regular file anyone may read, as Linux's
// (fs/proc/fd.c, proc_fdinfo_instantiate).
enum { FDINFO_MODE = 0100444u };
typedef struct {
    KernelProcFs *fs;
    int32_t pid, tid;
    uint64_t start_ns;
    int fd;
    uint32_t uid, gid, open_flags;
    uint8_t remote; // another process's: its relay renders the text
    size_t position, size;
    char data[FDINFO_TEXT];
    // Once a second process holds the description: the text as it was then, the instance's
    // (core/fs/kernfs.c, "Generated text"), which another process cannot make again from this
    // process's descriptors.
    KernelGeneratedText text;
    // Opened through /proc/PID/task/TID, which /proc/PID/fd names it by. A restored one is not.
    unsigned thread_dir : 1;
} ProcFdInfo;

// Every user may read an fdinfo file, as Linux's (proc_fdinfo_instantiate: S_IFREG | 0444). Its stat by
// path and the stat of its open file are the same.
#define FDINFO_MODE 0100444u

// The text of fdinfo/`fd` of the process `pid` whose descriptors `table` holds: its length, or a
// negative errno (ENOENT for a closed descriptor).
static int render_fdinfo(GuestMachine machine, GuestFdTable *table, int32_t pid, int fd, char *out, size_t capacity) {
    GuestFileDescription *file = table ? guest_fd_acquire(table, fd) : NULL;
    if (!file) return -LINUX_ENOENT;
    int fd_flags = guest_fd_get_flags(table, fd);
    const GuestFdResource *resource = guest_file_resource(file);
    const KernelFileOps *ops = resource->ops;
    KernelStat status;
    int error = kernel_file_stat(file, &status);
    if (error) {
        guest_file_release(file);
        return error;
    }
    int flags = ops && ops->get_flags ? ops->get_flags(resource->metadata) : 0;
    if (flags < 0) {
        guest_file_release(file);
        return flags;
    }
    if (fd_flags & GUEST_FD_CLOEXEC) flags |= KOPEN_CLOEXEC;
    if (guest_file_async(file)->async) flags |= KOPEN_FASYNC;
    // Seekable files have a position. A stream's offset is always zero.
    int64_t offset = ops && ops->lseek && !(flags & KOPEN_PATH) ? ops->lseek(resource->metadata, 0, 1) : 0;
    // The mount the file was opened through (GuestFdResource.mount_id), or a pipe's pipefs.
    char mount[32] = {0};
    if (resource->mount_id) {
        snprintf(mount, sizeof(mount), "mnt_id:\t%u\n", resource->mount_id);
    } else if ((status.mode & 0170000u) == 0010000u && ops && ops->statfs) {
        KernelStatfs filesystem = {0};
        if (!ops->statfs(resource->metadata, &filesystem) && filesystem.f_type == KERNEL_PIPEFS_MAGIC)
            snprintf(mount, sizeof(mount), "mnt_id:\t%d\n", KERNEL_PIPEFS_MOUNT_ID);
    }
    // What the file shows of its own (KernelFileOps.fdinfo).
    char own[128] = {0};
    if (ops && ops->fdinfo) error = ops->fdinfo(resource->metadata, pid, own, sizeof(own));
    guest_file_release(file);
    if (error) return error;
    int size = snprintf(out, capacity, "pos:\t%lld\nflags:\t0%o\n%sino:\t%llu\n%s",
                        (long long)(offset < 0 ? 0 : offset),
                        (unsigned)kernel_open_flags_to_arch(machine, (uint64_t)flags), mount,
                        (unsigned long long)status.ino, own);
    if (size < 0 || (size_t)size >= capacity) return -LINUX_EOVERFLOW;
    return size;
}

// Another process's text comes from its relay (KERNEL_PROC_PRIVATE_FDINFO), rendered anew each
// time, as the caller's own is.
static int fill_fdinfo(ProcFdInfo *info) {
    KernelProcFs *fs = info->fs;
    int size;
    if (info->remote) {
        int64_t got = kernel_remote_proc_file(kernel_current, info->pid,
                                              kernel_proc_private_request(KERNEL_PROC_PRIVATE_FDINFO, (uint32_t)info->fd),
                                              0, info->data, sizeof(info->data));
        if (got == -LINUX_ESRCH || !got) return -LINUX_ENOENT;
        if (got < 0) return (int)got;
        size = (int)got;
    } else {
        if (pid_of(fs) != info->pid) return -LINUX_ENOENT;
        if (info->tid != info->pid) {
            KernelPidView view;
            if (view_of(fs, info->tid, &view) || view.process.id != info->pid || view.task.start_ns != info->start_ns)
                return -LINUX_ENOENT;
        }
        size = render_fdinfo(fs->machine, proc_fds(fs), info->pid, info->fd, info->data, sizeof(info->data));
        if (size < 0) return size;
    }
    info->size = (size_t)size;
    return 0;
}

static int64_t fdinfo_read(void *object, void *buffer, size_t length, unsigned flags) {
    (void)flags;
    ProcFdInfo *info = object;
    if (kernel_text_shared(&info->text)) return kernel_text_read(&info->text, buffer, length);
    if (!length) return 0;
    if (!info->size) {
        int error = fill_fdinfo(info);
        if (error) return error;
    }
    if (info->position >= info->size) return 0;
    size_t available = info->size - info->position;
    if (length > available) length = available;
    memcpy(buffer, info->data + info->position, length);
    info->position += length;
    return (int64_t)length;
}

static int64_t fdinfo_seek(void *object, int64_t offset, int whence) {
    ProcFdInfo *info = object;
    if (kernel_text_shared(&info->text)) return whence > 1 ? -LINUX_EINVAL : kernel_text_lseek(&info->text, offset, whence);
    if (whence != 0 && whence != 1) return -LINUX_EINVAL;
    int64_t position;
    if (__builtin_add_overflow(whence == 0 ? 0 : (int64_t)info->position, offset, &position) || position < 0)
        return -LINUX_EINVAL;
    if ((uint64_t)position > SIZE_MAX) return -LINUX_EOVERFLOW;
    if (!position && (whence == 0 || offset)) info->size = 0;
    info->position = (size_t)position;
    return position;
}

static int64_t fdinfo_pread(void *object, void *buffer, size_t length, int64_t offset) {
    if (kernel_text_shared(&((ProcFdInfo *)object)->text))
        return kernel_text_pread(&((ProcFdInfo *)object)->text, buffer, length, offset);
    ProcFdInfo info = *(const ProcFdInfo *)object;
    if (offset < 0 || (uint64_t)offset > SIZE_MAX) return -LINUX_EINVAL;
    info.size = 0;
    info.position = (size_t)offset;
    return fdinfo_read(&info, buffer, length, 0);
}

static int fdinfo_stat(void *object, KernelStat *out) {
    const ProcFdInfo *info = object;
    *out = (KernelStat){.ino = process_ino(info->tid, INO_FDINFO + (unsigned)info->fd), .mode = FDINFO_MODE,
                        .nlink = 1, .uid = info->uid, .gid = info->gid, .blksize = 4096};
    return 0;
}

static int fdinfo_statfs(void *object, KernelStatfs *out) {
    (void)object;
    *out = (KernelStatfs){.f_type = LINUX_PROC_SUPER_MAGIC, .f_bsize = 4096, .f_frsize = 4096, .f_namelen = 255};
    return 0;
}

static int fdinfo_get_flags(void *object) {
    ProcFdInfo *info = object;
    return kernel_text_shared(&info->text) ? (int)kernel_text_flags(&info->text) : (int)info->open_flags;
}

static int fdinfo_set_flags(void *object, unsigned flags) {
    ProcFdInfo *info = object;
    if (kernel_text_shared(&info->text)) return kernel_text_set_flags(&info->text, flags);
    info->open_flags = (info->open_flags & KOPEN_PATH) | (flags & KOPEN_NONBLOCK);
    return 0;
}

// Another process holds the description: the text as it is now (made now if no read made it),
// where the reader is, the flags, into the instance (KernelFileOps.share).
static int fdinfo_share(void *object, int create, KernelObjectId *id, uint64_t *identity) {
    ProcFdInfo *info = object;
    *identity = process_ino(info->tid, INO_FDINFO + (unsigned)info->fd);
    if (!kernel_text_shared(&info->text) && create) {
        if (!info->size) {
            int error = fill_fdinfo(info);
            if (error) return error;
        }
        char *data = malloc(info->size ? info->size : 1);
        if (!data) return -LINUX_ENOMEM;
        memcpy(data, info->data, info->size);
        info->text = (KernelGeneratedText){.data = data, .size = info->size, .offset = (int64_t)info->position,
                                           .flags = KOPEN_RDONLY | info->open_flags, .wrapper = info->text.wrapper};
        int shared = kernel_text_share(&info->text, 1, id);
        if (shared <= 0) {
            free(info->text.data);
            info->text = (KernelGeneratedText){.wrapper = info->text.wrapper};
        }
        return shared;
    }
    return kernel_text_share(&info->text, create, id);
}

static void fdinfo_description_created(void *object, GuestFileDescription *wrapper) {
    kernel_text_created(&((ProcFdInfo *)object)->text, wrapper);
}

static int fdinfo_fork_prepare(void *object, int32_t child, int undo) {
    ProcFdInfo *info = object;
    KernelObjectId id;
    uint64_t identity;
    int shared = undo ? kernel_text_shared(&info->text) : fdinfo_share(info, 1, &id, &identity);
    return shared > 0 ? kernel_text_fork_prepare(&info->text, child, undo) : shared;
}

static int fdinfo_after_fork(void *object, int in_child) {
    return kernel_text_after_fork(&((ProcFdInfo *)object)->text, in_child);
}

static void fdinfo_close(void *object) {
    ProcFdInfo *info = object;
    kernel_text_close(&info->text);
    free(info);
}

static int fdinfo_snapshot(void *object, SnapshotWriter *out) {
    ProcFdInfo *info = object;
    // Shared, it is a text as it was made (KernelGeneratedText), which a restore makes a generated file.
    if (kernel_text_shared(&info->text))
        return kernel_text_snapshot(&info->text, process_ino(info->tid, INO_FDINFO + (unsigned)info->fd),
                                    LINUX_PROC_SUPER_MAGIC, out);
    snapshot_put_u32(out, KERNEL_SNAPSHOT_FILE_PROC_FDINFO);
    snapshot_put_u32(out, (uint32_t)info->pid);
    snapshot_put_u32(out, (uint32_t)info->tid);
    snapshot_put_u64(out, info->start_ns);
    snapshot_put_u32(out, (uint32_t)info->fd);
    snapshot_put_u32(out, info->uid);
    snapshot_put_u32(out, info->gid);
    snapshot_put_u32(out, info->open_flags);
    snapshot_put_u64(out, info->position);
    snapshot_put_u32(out, (uint32_t)info->size);
    snapshot_put_bytes(out, info->data, info->size);
    return 0;
}

static const KernelFileOps fdinfo_ops = {
    .scope = KSCOPE_PROCESS,
    .read = fdinfo_read,
    .pread = fdinfo_pread,
    .lseek = fdinfo_seek,
    .stat = fdinfo_stat,
    .statfs = fdinfo_statfs,
    .get_flags = fdinfo_get_flags,
    .set_flags = fdinfo_set_flags,
    .snapshot = fdinfo_snapshot,
    .description_created = fdinfo_description_created,
    .fork_prepare = fdinfo_fork_prepare,
    .after_fork = fdinfo_after_fork,
    .share = fdinfo_share,
    .remade_by = KERNEL_REMADE_BY_MOUNT,
    .close = fdinfo_close,
};

static int fdinfo_restore(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in, GuestFdResource *out) {
    (void)version;
    if (!restore->proc) return -LINUX_ENODEV;
    ProcFdInfo info = {.fs = restore->proc};
    info.pid = (int32_t)snapshot_get_u32(in);
    info.tid = (int32_t)snapshot_get_u32(in);
    info.start_ns = snapshot_get_u64(in);
    uint32_t fd = snapshot_get_u32(in);
    info.uid = snapshot_get_u32(in);
    info.gid = snapshot_get_u32(in);
    info.open_flags = snapshot_get_u32(in);
    uint64_t position = snapshot_get_u64(in);
    info.size = snapshot_get_u32(in);
    if (info.pid <= 0 || info.tid <= 0 || fd >= GUEST_FD_LIMIT || position > INT64_MAX ||
        position > SIZE_MAX || info.size > sizeof(info.data) ||
        (info.open_flags & ~(KOPEN_PATH | KOPEN_NONBLOCK)))
        return -LINUX_EINVAL;
    info.fd = (int)fd;
    info.position = (size_t)position;
    snapshot_get_bytes(in, info.data, info.size);
    if (in->error) return in->error;
    ProcFdInfo *file = malloc(sizeof(*file));
    if (!file) return -LINUX_ENOMEM;
    *file = info;
    *out = (GuestFdResource){.metadata = file, .kind = GUEST_FILE_KERNEL, .ops = &fdinfo_ops};
    return 0;
}

const KernelSnapshotFileKind kernel_proc_fdinfo_snapshot_kind = {KERNEL_SNAPSHOT_FILE_PROC_FDINFO, 0, fdinfo_restore, NULL};

// Another process's fdinfo/N: whoever ptrace's READ_FSCREDS lets look (may_see_descriptors). Its
// text is made at open, which says whether the descriptor is open (ENOENT if not), and again
// whenever the file is read from its start.
static int open_fdinfo(KernelProcFs *fs, const Target *target, int fd, uint64_t flags, KernelOpened *out) {
    if (fd < 0 || (target->own && !guest_fd_get(proc_fds(fs), fd))) return -LINUX_ENOENT;
    if (!target->own) {
        int error = may_see_descriptors(target);
        if (error) return error;
    }
    if (flags & KOPEN_DIRECTORY) return -LINUX_ENOTDIR;
    if ((flags & KOPEN_ACCMODE) != KOPEN_RDONLY) return -LINUX_EACCES;
    ProcFdInfo *info = malloc(sizeof(*info));
    if (!info) return -LINUX_ENOMEM;
    const KernelPidRecord *task = &target->view.task;
    *info = (ProcFdInfo){.fs = fs, .pid = target->view.process.id, .tid = task->id, .start_ns = task->start_ns,
                         .fd = fd, .uid = task->cred.euid, .gid = task->cred.egid, .remote = !target->own,
                         .open_flags = (unsigned)(flags & (KOPEN_PATH | KOPEN_NONBLOCK)),
                         .thread_dir = target->thread_dir};
    if (info->remote) {
        int error = fill_fdinfo(info);
        if (error) {
            free(info);
            return error;
        }
    }
    *out = (KernelOpened){.resource = {.metadata = info, .kind = GUEST_FILE_KERNEL, .ops = &fdinfo_ops}};
    return 0;
}

// A retained fdinfo directory is bound to one process generation. Once that process exits,
// the directory remains a usable (empty) root even if its PID is allocated again.
static int fdinfo_open(KernelProcFs *fs, int32_t pid, uintptr_t tag, int live, const char *name, uint64_t flags,
                       uint32_t uid, uint32_t gid, KernelOpened *out) {
    uint64_t ino = process_ino(pid, DIR_FDINFO);
    if (*name) {
        Target target = {0};
        if (!live || view_of(fs, pid, &target.view)) return -LINUX_ENOENT;
        return open_fdinfo(fs, &target, descriptor_number(name), flags, out);
    }
    GuestFdTable *fds = proc_fds(fs);
    size_t available = 2;
    for (int fd = live ? guest_fd_next(fds, 0) : -1; fd >= 0; fd = guest_fd_next(fds, fd + 1)) ++available;
    KernelDirEntry *entries = calloc(available, sizeof(*entries));
    if (!entries) return -LINUX_ENOMEM;
    size_t count = 2;
    entries[0] = (KernelDirEntry){".", ino, KERNEL_DT_DIR};
    entries[1] = (KernelDirEntry){"..", live ? process_ino(pid, INO_DIRECTORY) : ino, KERNEL_DT_DIR};
    // Descriptors another thread opens after they were counted are left out (process_fd_entries).
    for (int fd = live ? guest_fd_next(fds, 0) : -1; fd >= 0 && count < available; fd = guest_fd_next(fds, fd + 1)) {
        KernelDirEntry *entry = &entries[count++];
        *entry = (KernelDirEntry){.ino = process_ino(pid, INO_FDINFO + (unsigned)fd), .type = KERNEL_DT_REG};
        snprintf(entry->name, sizeof(entry->name), "%d", fd);
    }
    char path[48];
    snprintf(path, sizeof(path), "%d/fdinfo", pid);
    int error = kernel_listing_open(&kernel_procfs_ops, fs, path, entries, count, ino, LINUX_PROC_SUPER_MAGIC, flags, out);
    if (!error) kernel_listing_tag(out, tag, uid, gid);
    return error;
}

static int fdinfo_live(KernelProcFs *fs, KernelFsNode node, int32_t *pid) {
    const char *rest;
    *pid = leading_id((const char *)node.handle, &rest);
    KernelPidView view;
    return *pid && *pid == pid_of(fs) && !view_of(fs, *pid, &view) && view.process.state != KERNEL_PID_ZOMBIE &&
           kernel_generated_node_tag(node) == (uintptr_t)(view.process.start_ns + 1);
}

static void directory_stat(KernelStat *out, uint64_t ino, uint32_t mode, uint32_t links);
static int64_t procfs_readlink(void *instance, KernelFsNode dir, const char *relative, char *out, size_t cap);

// A procfd path can name a socket inode or the proc symlink. It never owns a socket endpoint.
typedef struct {
    KernelStat status;
    unsigned flags;
    KernelProcFs *fs; // only for the proc symlink itself
    int32_t pid;
    int fd;
} ProcFdPath;

static int fd_path_flags(void *object) { return (int)((ProcFdPath *)object)->flags; }

static int fd_path_stat(void *object, KernelStat *out) {
    *out = ((ProcFdPath *)object)->status;
    return 0;
}

static int64_t fd_path_readlink(void *object, char *out, size_t cap) {
    const ProcFdPath *file = object;
    if (!file->fs) return -LINUX_ENOENT;
    char relative[48];
    snprintf(relative, sizeof(relative), "%d/fd/%d", file->pid, file->fd);
    return procfs_readlink(file->fs, (KernelFsNode){0}, relative, out, cap);
}

static int fd_path_describe(void *object, char *out, size_t cap) {
    const ProcFdPath *file = object;
    if (!file->fs) return kernel_file_inode_name(fd_path_stat, object, out, cap);
    int size = snprintf(out, cap, "/proc/%d/fd/%d", file->pid, file->fd);
    return size < 0 || (size_t)size >= cap ? -LINUX_ENAMETOOLONG : 0;
}

static int open_fd_path(void *object, uint64_t flags, GuestFdResource *out);

static const KernelFileOps fd_path_ops = {
    .scope = KSCOPE_PROCESS,
    .get_flags = fd_path_flags,
    .reopen = open_fd_path,
    .stat = fd_path_stat,
    .readlink = fd_path_readlink,
    .describe = fd_path_describe,
    .close = free,
};

static int open_fd_path(void *object, uint64_t flags, GuestFdResource *out) {
    const ProcFdPath *source = object;
    if (flags & KOPEN_DIRECTORY) return -LINUX_ENOTDIR;
    if (!(flags & KOPEN_PATH)) return source->fs ? -LINUX_ELOOP : -LINUX_ENXIO;
    ProcFdPath *file = malloc(sizeof(*file));
    if (!file) return -LINUX_ENOMEM;
    *file = *source;
    file->flags = (unsigned)(flags & (KOPEN_PATH | KOPEN_NOFOLLOW));
    *out = (GuestFdResource){.metadata = file, .kind = GUEST_FILE_KERNEL, .ops = &fd_path_ops};
    return 0;
}

// What opening a magic link that names open file `file` gives (it takes the reference): as Linux,
// a new description of the same file with these flags (KernelFileOps.reopen, at the same mount);
// a socket's O_PATH-like file; EROFS for writing one that lies where nothing is changed
// (kernel_files_read_only); and, where the file system cannot open its file again, the
// description itself, shared.
static int open_link_target(const KernelFiles *files, GuestFileDescription *file, uint64_t flags, KernelOpened *out) {
    const GuestFdResource *resource = guest_file_resource(file);
    KernelStat status;
    if (!(flags & KOPEN_PATH) && ((flags & KOPEN_ACCMODE) != KOPEN_RDONLY || (flags & KOPEN_TRUNC)) &&
        kernel_files_read_only(files, resource) && !kernel_file_stat(file, &status) &&
        (status.mode & 0170000u) == 0100000u) {
        guest_file_release(file);
        return -LINUX_EROFS;
    }
    int error = resource->ops && resource->ops->reopen ? resource->ops->reopen(resource->metadata, flags, &out->resource)
                                                       : -LINUX_ENOSYS;
    if (!error) { // a new description of the same file, at the same place (GuestFdResource.mount_id)
        out->resource.mount_id = resource->mount_id;
        out->resource.mount_root = resource->mount_root;
        out->resource.read_only = resource->read_only;
    }
    if (error == -LINUX_ENOSYS) {
        ProcFdPath path = {0};
        if (!kernel_file_stat(file, &path.status) && (path.status.mode & 0170000u) == 0140000u) {
            error = open_fd_path(&path, flags, &out->resource);
        } else {
            *out = (KernelOpened){.existing = file};
            return 0;
        }
    }
    guest_file_release(file);
    return error;
}

static int open_descriptor(KernelProcFs *fs, int32_t pid, int fd, uint64_t flags, KernelOpened *out) {
    GuestFileDescription *file = fd < 0 ? NULL : guest_fd_acquire(proc_fds(fs), fd);
    if (!file) return -LINUX_ENOENT;
    int error;
    if (!(flags & KOPEN_NOFOLLOW) && (guest_file_guard_flags(file) & GUEST_FD_GUARD_DUP)) {
        guest_file_release(file);
        return -LINUX_EPERM;
    }
    if (flags & KOPEN_NOFOLLOW) {
        ProcFdPath path = {.fs = fs, .pid = pid, .fd = fd};
        directory_stat(&path.status, process_ino(pid, INO_DESCRIPTORS + (unsigned)fd), 0120700u, 1);
        error = open_fd_path(&path, flags, &out->resource);
    } else {
        return open_link_target(proc_files(fs), file, flags, out);
    }
    guest_file_release(file);
    return error;
}

static int procfs_open(void *instance, KernelFsNode dir, const char *relative, uint64_t kflags, uint32_t mode,
                       const KernelNewOwner *owner, KernelOpened *out) {
    (void)owner; // a file system that keeps no owners of its own
    (void)mode;
    KernelProcFs *fs = kernel_procfs_process(instance);
    uint64_t options = kernel_procfs_options(instance);
    if (dir.aux) {
        int32_t pid;
        int live = fdinfo_live(fs, dir, &pid);
        int error = hidepid_of(fs, options, pid);
        if (!error) error = kernel_policy_errno(kernel_policy_process(pid, KERNEL_POLICY_PROCESS_INFO));
        if (error) return error;
        if (*relative) {
            error = kernel_policy_errno(kernel_policy_process(pid, KERNEL_POLICY_PROCESS_FILES));
            if (error) return error;
        }
        uint32_t uid = 0, gid = 0;
        kernel_generated_node_owner(dir, &uid, &gid);
        if (kflags & KOPEN_CREAT) return -LINUX_EACCES;
        return fdinfo_open(fs, pid, kernel_generated_node_tag(dir), live, relative, kflags, uid, gid, out);
    }
    char path[KERNEL_PATH_MAX];
    int error = kernel_generated_path(dir, relative, path, sizeof(path));
    if (error) return error;
    KernelDirEntry *entries = NULL;
    size_t count = 0;
    uint64_t ino = 1000;
    Target target;
    int in_process = process_target(fs, options, path, (kflags & KOPEN_PATH) != 0, &target);
    if (in_process < 0) return in_process;
    if (!in_process) {
        int setting = proc_sysctl_find(fs, path);
        if (resident_pressure(fs) && !strcmp(path, "pressure/memory")) return pressure_open(fs->instance, kflags, out);
        if (fs->instance && fs->instance->kmsg && !strcmp(path, "kmsg")) return proc_kmsg_open(fs->instance, kflags, out);
        if (!strncmp(path, QUOTA_DIR "/", sizeof(QUOTA_DIR)))
            return quota_open(fs, path + sizeof(QUOTA_DIR), kflags, out);
        if (!strcmp(path, QTAG_DIR "/ctrl")) return qtag_open(fs, kflags, out);
        if (setting >= 0) return proc_sysctl_open(fs, (unsigned)setting, kflags, out);
        if (user_namespace_limits(fs) && !strcmp(path, MAX_USER_NAMESPACES))
            return kernel_proc_userns_open(fs->files, (int32_t)tid_of(fs), MAX_USER_NAMESPACES_INO,
                                           KERNEL_USERNS_MAX_USER_NAMESPACES, (unsigned)kflags, out);
        if (kflags & KOPEN_CREAT) return -LINUX_EACCES;
        static const KernelDirEntry qtag[] = {
            {".", 1220, KERNEL_DT_DIR}, {"..", 1200, KERNEL_DT_DIR}, {"stats", QTAG_STATS, KERNEL_DT_REG},
            {"iface_stat_all", QTAG_ALL, KERNEL_DT_REG}, {"iface_stat_fmt", QTAG_FMT, KERNEL_DT_REG},
            {"ctrl", QTAG_CTRL, KERNEL_DT_REG},
        };
        static const KernelDirEntry net[] = {
            {".", 1200, KERNEL_DT_DIR},       {"..", 1000, KERNEL_DT_DIR},    {"dev", 1201, KERNEL_DT_REG},
            {"route", 1202, KERNEL_DT_REG},   {"if_inet6", 1203, KERNEL_DT_REG}, {"tcp", 1204, KERNEL_DT_REG},
            {"xt_quota", 1230, KERNEL_DT_DIR}, {"xt_qtaguid", 1220, KERNEL_DT_DIR},
            {"tcp6", 1205, KERNEL_DT_REG},    {"udp", 1206, KERNEL_DT_REG},   {"udp6", 1207, KERNEL_DT_REG},
        };
        static const KernelDirEntry sysvipc[] = {
            {".", 1400, KERNEL_DT_DIR}, {"..", 1000, KERNEL_DT_DIR}, {"msg", 1401, KERNEL_DT_REG},
            {"sem", 1402, KERNEL_DT_REG}, {"shm", 1403, KERNEL_DT_REG},
        };
        static const KernelDirEntry binder[] = {
            {".", 1500, KERNEL_DT_DIR}, {"..", 1000, KERNEL_DT_DIR},
            {"trace", 1501, KERNEL_DT_REG}, {"stats", 1502, KERNEL_DT_REG},
        };
        if (!*path) {
            error = root_entries(fs, options, &entries, &count);
        } else if (!strcmp(path, "sysvipc")) {
            ino = 1400;
            count = sizeof(sysvipc) / sizeof(sysvipc[0]);
            if ((entries = malloc(sizeof(sysvipc)))) memcpy(entries, sysvipc, sizeof(sysvipc));
            else error = -LINUX_ENOMEM;
        } else if (!strcmp(path, QUOTA_DIR)) {
            ino = 1230;
            error = quota_entries(fs->instance, &entries, &count);
        } else if (!strcmp(path, QTAG_DIR)) {
            ino = 1220;
            count = sizeof(qtag) / sizeof(qtag[0]);
            if ((entries = malloc(sizeof(qtag)))) memcpy(entries, qtag, sizeof(qtag));
            else error = -LINUX_ENOMEM;
        } else if (!strcmp(path, "net")) {
            ino = 1200;
            count = sizeof(net) / sizeof(net[0]);
            if ((entries = malloc(sizeof(net)))) memcpy(entries, net, sizeof(net));
            else error = -LINUX_ENOMEM;
        } else if (resident_pressure(fs) && !strcmp(path, "pressure")) {
            static const KernelDirEntry pressure[] = {
                {".", 1600, KERNEL_DT_DIR}, {"..", 1000, KERNEL_DT_DIR}, {"memory", 1601, KERNEL_DT_REG},
            };
            ino = 1600;
            count = sizeof(pressure) / sizeof(pressure[0]);
            if ((entries = malloc(sizeof(pressure)))) memcpy(entries, pressure, sizeof(pressure));
            else error = -LINUX_ENOMEM;
        } else if (!strcmp(path, "binder")) {
            ino = 1500;
            count = sizeof(binder) / sizeof(binder[0]);
            if ((entries = malloc(sizeof(binder)))) memcpy(entries, binder, sizeof(binder));
            else error = -LINUX_ENOMEM;
        } else if (sys_directory(fs, path)) {
            ino = sys_ino(path);
            error = sys_entries(fs, path, &entries, &count);
        } else {
            size_t length = 0;
            char *data = generate(fs, path, &length, &ino);
            if (!data) return ino ? -LINUX_ENOMEM : -LINUX_ENOENT;
            error = kernel_blob_open(&kernel_procfs_ops, fs, data, length, ino, LINUX_PROC_SUPER_MAGIC, kflags, out);
            if (!error) kernel_blob_name(out, path);
            return error;
        }
        if (error) return free(entries), error;
        return kernel_listing_open(&kernel_procfs_ops, fs, path, entries, count, ino, LINUX_PROC_SUPER_MAGIC, kflags, out);
    }

    int32_t id = target.view.task.id;
    const char *sub = target.sub;
    if (!*sub) {
        if (kflags & KOPEN_CREAT) return -LINUX_EACCES;
        ino = process_ino(id, INO_DIRECTORY);
        error = process_entries_of(&target, &entries, &count);
        if (!error) error = kernel_listing_open(&kernel_procfs_ops, fs, path, entries, count, ino, LINUX_PROC_SUPER_MAGIC,
                                                kflags, out);
        // /proc/ID names the allocation of the id it was opened on, as Linux's holds its struct pid
        // (kernel_procfs_process_directory).
        if (!error && !target.thread_dir) kernel_listing_subject(out, target.view.task.identity);
        return error;
    }
    const char *slash = strchr(sub, '/');
    char name[64];
    snprintf(name, sizeof(name), "%.*s", slash ? (int)(slash - sub) : (int)strlen(sub), sub);
    int entry = process_entry(&target, name);
    if (entry < 0) return -LINUX_ENOENT;
    if (forbidden(&target, entry)) return -LINUX_EACCES;
    ProcessEntry what = process_entries[entry].what;
    // A file of a process's directory is named by the process it is of, as Linux's
    // /proc/self/status is /proc/PID/status (kernel_blob_name and the like).
    char name_path[96];
    if (target.thread_dir)
        snprintf(name_path, sizeof(name_path), "%d/task/%d/%s", (int)target.view.process.id, (int)id, name);
    else
        snprintf(name_path, sizeof(name_path), "%d/%s", (int)id, name);
    if (!slash && what == FILE_OOM_SCORE_ADJ && process_table(fs))
        return oom_open(fs, process_table(fs), &target, name_path, kflags, out);
    if (!slash && userns_entry(what)) {
        if ((kflags & (KOPEN_CREAT | KOPEN_EXCL)) == (KOPEN_CREAT | KOPEN_EXCL)) return -LINUX_EEXIST;
        KernelUserNsFileKind kind = what == FILE_UID_MAP ? KERNEL_USERNS_UID :
                                    what == FILE_GID_MAP ? KERNEL_USERNS_GID : KERNEL_USERNS_SETGROUPS;
        error = kernel_proc_userns_open(fs->files, id, process_ino(id, what), kind, (unsigned)kflags, out);
        if (!error) kernel_proc_userns_name(out, fs, name_path);
        return error;
    }
    if (kflags & KOPEN_CREAT) return -LINUX_EACCES;
    if (what == DIR_FDINFO && slash) return open_fdinfo(fs, &target, descriptor_number(slash + 1), kflags, out);
    if (what == DIR_FDINFO && target.own)
        return fdinfo_open(fs, target.view.process.id, (uintptr_t)(target.view.process.start_ns + 1), target.own,
                           slash ? slash + 1 : "", kflags, target.view.process.cred.euid, target.view.process.cred.egid,
                           out);
    if (what == DIR_NAMESPACES && slash && !strcmp(slash + 1, "user"))
        return kernel_proc_userns_open(fs->files, id, 0, KERNEL_USERNS_HANDLE, (unsigned)kflags, out);
    if (what == DIR_NAMESPACES && slash && pidns_name(slash + 1))
        return kernel_proc_userns_open(fs->files, id, 0, KERNEL_PIDNS_HANDLE, (unsigned)kflags, out);
    if (what == DIR_NAMESPACES && slash && !strcmp(slash + 1, "mnt"))
        return kernel_proc_userns_open(fs->files, id, 0, KERNEL_MOUNTNS_HANDLE, (unsigned)kflags, out);
    if (what == DIR_NAMESPACES && slash && initial_namespace(slash + 1) >= 0) {
        int index = initial_namespace(slash + 1);
        return kernel_proc_initns_open(fs->files, id, initial_namespaces[index].nstype, initial_namespaces[index].ino,
                                       (unsigned)kflags, out);
    }
    if (what == DIR_FD && slash)
        return target.own ? open_descriptor(fs, id, descriptor_number(slash + 1), kflags, out) : -LINUX_EACCES;
    if (slash) return -LINUX_ENOENT;
    if (what == FILE_MEM)
        return kernel_proc_mem_open(fs, target.view.process.id, process_ino(id, what), target.view.task.cred.euid,
                                    target.view.task.cred.egid, kflags, out);
    if (what == DIR_NAMESPACES) {
        ino = process_ino(id, what);
        KernelDirEntry names[] = {{".", ino, KERNEL_DT_DIR}, {"..", process_ino(id, INO_DIRECTORY), KERNEL_DT_DIR},
                                  {"user", process_ino(id, LINK_USER_NAMESPACE), KERNEL_DT_LNK},
                                  {"pid", process_ino(id, LINK_USER_NAMESPACE + 1), KERNEL_DT_LNK},
                                  {"pid_for_children", process_ino(id, LINK_USER_NAMESPACE + 2), KERNEL_DT_LNK},
                                  {"mnt", process_ino(id, LINK_MOUNT_NAMESPACE), KERNEL_DT_LNK}};
        size_t named = sizeof(names) / sizeof(names[0]);
        entries = malloc((named + INITIAL_NAMESPACES) * sizeof(*entries));
        if (!entries) return -LINUX_ENOMEM;
        memcpy(entries, names, sizeof(names));
        for (int i = 0; i < INITIAL_NAMESPACES; ++i) {
            entries[named + (size_t)i] = (KernelDirEntry){.ino = process_ino(id, LINK_INITIAL_NAMESPACES + i),
                                                          .type = KERNEL_DT_LNK};
            snprintf(entries[named + (size_t)i].name, sizeof(entries[0].name), "%s", initial_namespaces[i].name);
        }
        return kernel_listing_open(&kernel_procfs_ops, fs, path, entries, named + INITIAL_NAMESPACES,
                                   ino, LINUX_PROC_SUPER_MAGIC, kflags, out);
    }
    if (what == DIR_FD || what == DIR_TASK || what == DIR_FDINFO) {
        ino = process_ino(what == DIR_TASK ? target.view.process.id : id, what);
        error = what == DIR_TASK ? task_entries(fs, &target, &entries, &count)
                                 : descriptor_entries(fs, &target, what, &entries, &count);
        if (error) return free(entries), error; // what was listed before the failure is the caller's
        return kernel_listing_open(&kernel_procfs_ops, fs, path, entries, count, ino, LINUX_PROC_SUPER_MAGIC, kflags, out);
    }
    if (what == LINK_EXE && target.own && made_for_caller(fs)) {
        // Another magic link: the executable itself, wherever its path now leads.
        if (!fs->exe_file) return -LINUX_ENOENT;
        if (kflags & KOPEN_NOFOLLOW) { // the link itself
            *out = (KernelOpened){.existing = guest_file_retain(fs->exe_file)};
            return 0;
        }
        return open_link_target(proc_files(fs), guest_file_retain(fs->exe_file), kflags, out);
    }
    // The other links are followed by path (procfs_readlink); nothing else is left to open.
    if (what == LINK_EXE || what == LINK_CWD || what == LINK_ROOT) return -LINUX_ELOOP;
    char *data;
    size_t length = 0;
    if ((error = process_file(fs, &target, what, &data, &length))) return error;
    error = kernel_blob_open(&kernel_procfs_ops, fs, data, length, process_ino(id, what), LINUX_PROC_SUPER_MAGIC,
                             kflags, out);
    if (!error) kernel_blob_name(out, name_path);
    return error;
}

static void directory_stat(KernelStat *out, uint64_t ino, uint32_t mode, uint32_t links) {
    out->ino = ino;
    out->mode = mode;
    out->nlink = links;
}

// The stat of a file of a process, but for its owner (dump_owner).
static int process_file_status(KernelProcFs *fs, const Target *target, const char *path, int nofollow, KernelStat *out) {
    int error;
    int32_t id = target->view.task.id;
    const char *sub = target->sub;
    *out = (KernelStat){.blksize = 4096};
    if (!*sub) {
        int link = nofollow && (!strcmp(path, "self") || !strcmp(path, "thread-self"));
        return directory_stat(out, link ? 1100 : process_ino(id, INO_DIRECTORY), link ? 0120777u : 0040555u,
                              link ? 1 : 2), 0;
    }
    const char *slash = strchr(sub, '/');
    char name[64];
    snprintf(name, sizeof(name), "%.*s", slash ? (int)(slash - sub) : (int)strlen(sub), sub);
    int entry = process_entry(target, name);
    if (entry < 0) return -LINUX_ENOENT;
    ProcessEntry what = process_entries[entry].what;
    if (what == DIR_NAMESPACES && slash && !strcmp(slash + 1, "user")) {
        if (!nofollow) {
            KernelUserNamespaceId ns;
            int result = userns_target_id(id, &ns);
            return result ? result : KERNEL_FS_STAT_OPENED;
        }
        return directory_stat(out, process_ino(id, LINK_USER_NAMESPACE), 0120777u, 1), 0;
    }
    if (what == DIR_NAMESPACES && slash && pidns_name(slash + 1)) {
        if (!nofollow) {
            uint32_t ns;
            int result = pidns_target_id(id, &ns);
            return result ? result : KERNEL_FS_STAT_OPENED;
        }
        ProcessEntry link = LINK_USER_NAMESPACE + (!strcmp(slash + 1, "pid") ? 1 : 2);
        return directory_stat(out, process_ino(id, link), 0120777u, 1), 0;
    }
    if (what == DIR_NAMESPACES && slash && !strcmp(slash + 1, "mnt")) {
        if (!nofollow) {
            KernelUserNamespaceId ns;
            int result = userns_target_id(id, &ns);
            return result ? result : KERNEL_FS_STAT_OPENED;
        }
        return directory_stat(out, process_ino(id, LINK_MOUNT_NAMESPACE), 0120777u, 1), 0;
    }
    if (what == DIR_NAMESPACES && slash && initial_namespace(slash + 1) >= 0) {
        KernelUserNamespaceId ns;
        int result = userns_target_id(id, &ns);
        if (result || !nofollow) return result ? result : KERNEL_FS_STAT_OPENED;
        return directory_stat(out, process_ino(id, LINK_INITIAL_NAMESPACES + initial_namespace(slash + 1)),
                              0120777u, 1), 0;
    }
    if (what == DIR_FD && slash) {
        if (!target->own) {
            error = may_see_descriptors(target);
            if (error) return error;
            int fd = descriptor_number(slash + 1);
            char link[KERNEL_PATH_MAX];
            if (fd < 0 || kernel_remote_fd_link(kernel_current, target->view.process.id, fd, link, sizeof(link)) < 0)
                return -LINUX_ENOENT;
            if (!nofollow) return -LINUX_EACCES;
            return directory_stat(out, process_ino(id, INO_DESCRIPTORS + (unsigned)fd), 0120700u, 1), 0;
        }
        int fd = descriptor_number(slash + 1);
        if (fd < 0 || !guest_fd_get(proc_fds(fs), fd)) return -LINUX_ENOENT;
        if (!nofollow) return KERNEL_FS_STAT_OPENED;
        return directory_stat(out, process_ino(id, INO_DESCRIPTORS + (unsigned)fd), 0120700u, 1), 0;
    }
    if (what == DIR_FDINFO && slash) {
        int fd = descriptor_number(slash + 1);
        if (fd < 0 || (target->own && !guest_fd_get(proc_fds(fs), fd))) return -LINUX_ENOENT;
        if (!target->own) { // whether it is open, its relay says
            KernelOpened probe;
            int error = open_fdinfo(fs, target, fd, KOPEN_RDONLY, &probe);
            if (error) return error;
            kernel_opened_release(&probe);
        }
        return directory_stat(out, process_ino(id, INO_FDINFO + (unsigned)fd), FDINFO_MODE, 1), 0;
    }
    if (slash) return -LINUX_ENOENT;
    switch (what) {
    case FILE_OOM_SCORE_ADJ:
        if (process_table(fs)) return oom_status(target, out), 0;
        break;
    case FILE_UID_MAP: case FILE_GID_MAP: case FILE_SETGROUPS:
        return directory_stat(out, process_ino(id, what), 0100644u, 1), 0;
    // fd is the owner's alone (Linux's S_IRUSR | S_IXUSR); fdinfo anyone may search, its files
    // answering to ptrace's check (S_IRUGO | S_IXUGO).
    case DIR_FD: return directory_stat(out, process_ino(id, what), 0040500u, 2), 0;
    case DIR_FDINFO: return directory_stat(out, process_ino(id, what), FDINFO_DIRECTORY_MODE, 2), 0;
    case DIR_TASK: return directory_stat(out, process_ino(target->view.process.id, what), 0040555u,
                                         (uint32_t)(2 + target->view.threads)), 0;
    case DIR_NAMESPACES: return directory_stat(out, process_ino(id, what), 0040511u, 2), 0;
    case LINK_EXE:
        if (!nofollow && target->own && made_for_caller(fs) && fs->exe_file) return KERNEL_FS_STAT_OPENED;
        return directory_stat(out, process_ino(id, what), 0120777u, 1), 0;
    case LINK_CWD: case LINK_ROOT: return directory_stat(out, process_ino(id, what), 0120777u, 1), 0;
    case FILE_MEM: return directory_stat(out, process_ino(id, what), 0100600u, 1), 0;
    default: break;
    }
    if (forbidden(target, entry)) {
        // Its name is there for all to see; what it holds is not.
        directory_stat(out, process_ino(id, what), 0100400u, 1);
        return 0;
    }
    char *data;
    size_t length = 0;
    if ((error = process_file(fs, target, what, &data, &length))) return error;
    free(data);
    directory_stat(out, process_ino(id, what), what == FILE_SYSCALL ? 0100400u : 0100444u, 1);
    out->size = (int64_t)length;
    return 0;
}

// A process's files are its effective user's, as Linux's task_dump_owner says: but for its 0555
// directories, those of a process that is not dumpable (a change of identity, PR_SET_DUMPABLE 0)
// are root's, root of the process's own user namespace, in which its ids are kept.
static void dump_owner(const Target *target, KernelStat *out) {
    out->uid = target->view.task.cred.euid;
    out->gid = target->view.task.cred.egid;
    if (out->mode != 0040555u && target->view.process.dumpable != 1) out->uid = out->gid = 0;
}

static int procfs_stat(void *instance, KernelFsNode dir, const char *relative, int nofollow, KernelStat *out) {
    KernelProcFs *fs = kernel_procfs_process(instance);
    uint64_t options = kernel_procfs_options(instance);
    if (dir.aux) {
        int32_t pid;
        int live = fdinfo_live(fs, dir, &pid);
        int error = hidepid_of(fs, options, pid);
        if (!error) error = kernel_policy_errno(kernel_policy_process(pid, KERNEL_POLICY_PROCESS_INFO));
        if (error) return error;
        if (*relative) {
            error = kernel_policy_errno(kernel_policy_process(pid, KERNEL_POLICY_PROCESS_FILES));
            if (error) return error;
        }
        *out = (KernelStat){.blksize = 4096};
        kernel_generated_node_owner(dir, &out->uid, &out->gid);
        if (!*relative) return directory_stat(out, process_ino(pid, DIR_FDINFO), FDINFO_DIRECTORY_MODE, 2), 0;
        int fd = descriptor_number(relative);
        if (!live || fd < 0 || !guest_fd_get(proc_fds(fs), fd)) return -LINUX_ENOENT;
        return directory_stat(out, process_ino(pid, INO_FDINFO + (unsigned)fd), FDINFO_MODE, 1), 0;
    }
    char path[KERNEL_PATH_MAX];
    int error = kernel_generated_path(dir, relative, path, sizeof(path));
    if (error) return error;
    memset(out, 0, sizeof(*out)); // root's, but a process's own files (below)
    out->blksize = 4096;
    if (!*path) return directory_stat(out, 1000, 0040555u, 2), 0;
    if (!strcmp(path, QUOTA_DIR)) return directory_stat(out, 1230, 0040555u, 2), 0;
    if (!strncmp(path, QUOTA_DIR "/", sizeof(QUOTA_DIR))) {
        QuotaFile file = {0};
        uint64_t value;
        error = kernel_xt_quota(fs->instance, path + sizeof(QUOTA_DIR), &file.generation, &value, 0);
        return error ? error : quota_stat(&file, out);
    }
    if (!strcmp(path, QTAG_DIR)) return directory_stat(out, 1220, 0040555u, 2), 0;
    if (!strcmp(path, QTAG_DIR "/ctrl")) return qtag_stat(NULL, out);
    if (!strcmp(path, QTAG_DIR "/stats")) out->gid = QTAG_STATS_GID;
    if (!strcmp(path, "net")) return directory_stat(out, 1200, 0040555u, 2), 0;
    if (!strcmp(path, "mounts")) {
        if (nofollow) return directory_stat(out, 1102, 0120777u, 1), 0;
        return procfs_stat(instance, (KernelFsNode){0}, "self/mounts", 0, out);
    }
    if (!strcmp(path, "sysvipc")) return directory_stat(out, 1400, 0040555u, 2), 0;
    if (resident_pressure(fs) && !strcmp(path, "pressure")) return directory_stat(out, 1600, 0040555u, 2), 0;
    if (resident_pressure(fs) && !strcmp(path, "pressure/memory")) return pressure_stat(&(MemoryPressure){.instance = fs->instance}, out);
    if (!strcmp(path, "binder")) return directory_stat(out, 1500, 0040555u, 2), 0;
    if (fs->instance && fs->instance->kmsg && !strcmp(path, "kmsg")) return proc_kmsg_status(out), 0;
    if (sys_directory(fs, path)) return directory_stat(out, sys_ino(path), 0040555u, 2), 0;
    int setting = proc_sysctl_find(fs, path);
    if (setting >= 0) return proc_sysctl_status((unsigned)setting, out), 0;
    if (user_namespace_limits(fs) && !strcmp(path, MAX_USER_NAMESPACES))
        return directory_stat(out, MAX_USER_NAMESPACES_INO, 0100644u, 1), 0;
    Target target;
    int in_process = process_target(fs, options, path, 1, &target);
    if (in_process < 0) return in_process;
    if (!in_process) {
        size_t length = 0;
        uint64_t ino;
        char *data = generate(fs, path, &length, &ino);
        if (!data) return ino ? -LINUX_ENOMEM : -LINUX_ENOENT;
        free(data);
        directory_stat(out, ino, 0100444u, 1);
        out->size = (int64_t)length;
        return 0;
    }
    int status = process_file_status(fs, &target, path, nofollow, out);
    if (!status) dump_owner(&target, out);
    return status;
}

static int64_t copy_link(const char *target, char *out, size_t cap) {
    size_t length = strlen(target);
    if (length > cap) length = cap;
    memcpy(out, target, length);
    return (int64_t)length;
}

static int64_t procfs_readlink(void *instance, KernelFsNode dir, const char *relative, char *out, size_t cap) {
    KernelProcFs *fs = kernel_procfs_process(instance);
    uint64_t options = kernel_procfs_options(instance);
    char path[KERNEL_PATH_MAX];
    int error = kernel_generated_path(dir, relative, path, sizeof(path));
    if (error) return error;
    char link[KERNEL_PATH_MAX];
    if (!strcmp(path, "mounts")) return copy_link("self/mounts", out, cap);
    if (!strcmp(path, "self")) {
        snprintf(link, sizeof(link), "%lld", (long long)pid_of(fs));
        return copy_link(link, out, cap);
    }
    if (!strcmp(path, "thread-self")) {
        snprintf(link, sizeof(link), "%lld/task/%lld", (long long)pid_of(fs), (long long)tid_of(fs));
        return copy_link(link, out, cap);
    }
    Target target;
    int in_process = process_target(fs, options, path, 1, &target);
    if (in_process < 0) return in_process;
    if (!in_process) {
        KernelStat status;
        error = procfs_stat(instance, dir, relative, 1, &status);
        return error ? error : -LINUX_EINVAL;
    }
    const char *sub = target.sub;
    const char *slash = strchr(sub, '/');
    char name[64];
    snprintf(name, sizeof(name), "%.*s", slash ? (int)(slash - sub) : (int)strlen(sub), sub);
    int entry = process_entry(&target, name);
    if (entry < 0) return *sub ? -LINUX_ENOENT : -LINUX_EINVAL;
    ProcessEntry what = process_entries[entry].what;
    if (forbidden(&target, entry)) return -LINUX_EACCES;
    if (what == DIR_NAMESPACES && slash && !strcmp(slash + 1, "user")) {
        KernelUserNamespaceId ns;
        error = userns_target_id(target.view.task.id, &ns);
        if (error) return error;
        snprintf(link, sizeof(link), "user:[%llu]", (unsigned long long)kernel_userns_ino(ns));
        return copy_link(link, out, cap);
    }
    if (what == DIR_NAMESPACES && slash && pidns_name(slash + 1)) {
        uint32_t ns;
        error = pidns_target_id(target.view.task.id, &ns);
        if (error) return error;
        snprintf(link, sizeof(link), "pid:[%llu]", (unsigned long long)kernel_pidns_ino(ns));
        return copy_link(link, out, cap);
    }
    if (what == DIR_NAMESPACES && slash && !strcmp(slash + 1, "mnt")) {
        KernelUserNamespaceId ns;
        error = userns_target_id(target.view.task.id, &ns);
        if (error) return error;
        snprintf(link, sizeof(link), "mnt:[%u]", target.view.task.mount_ns_inode ? target.view.task.mount_ns_inode : KERNEL_MOUNTNS_INODE);
        return copy_link(link, out, cap);
    }
    if (what == DIR_NAMESPACES && slash && initial_namespace(slash + 1) >= 0) {
        KernelUserNamespaceId ns;
        error = userns_target_id(target.view.task.id, &ns);
        if (error) return error;
        initial_namespace_link(initial_namespace(slash + 1), link, sizeof(link));
        return copy_link(link, out, cap);
    }
    if (what == LINK_EXE && !slash) {
        // Its own executable a process knows by its open file; another's by the path it published.
        // A zombie has none.
        if (target.own && made_for_caller(fs)) return copy_link(fs->exe_path, out, cap);
        if (target.view.process.state == KERNEL_PID_ZOMBIE || !target.view.program.exe[0]) return -LINUX_ENOENT;
        return copy_link(target.view.program.exe, out, cap);
    }
    const KernelFiles *files = proc_files(fs);
    if (!files) files = fs->mounts;
    // Its own root a process sees as "/", whatever chroot made it; another's, and any cwd, as the
    // mount namespace names them (a caller's own chroot does not shorten them).
    if (what == LINK_ROOT && !slash && target.own)
        return files && !files->fs->root_unavailable ? copy_link("/", out, cap) : -LINUX_ENOENT;
    if ((what == LINK_CWD || what == LINK_ROOT) && !slash) {
        char *data;
        size_t length;
        error = private_of(fs, &target, what == LINK_CWD ? KERNEL_PROC_PRIVATE_CWD : KERNEL_PROC_PRIVATE_ROOT,
                           &data, &length);
        if (error) return error;
        int64_t copied = length && !data[length - 1] ? copy_link(data, out, cap) : -LINUX_ENOENT;
        free(data);
        return copied;
    }
    if (what != DIR_FD || !slash) return -LINUX_EINVAL;
    int fd = descriptor_number(slash + 1);
    if (!target.own) {
        error = may_see_descriptors(&target);
        if (error) return error;
        if (fd < 0) return -LINUX_ENOENT;
        int64_t r = kernel_remote_fd_link(kernel_current, target.view.process.id, fd, link, sizeof(link));
        if (r < 0) return r == -LINUX_ESRCH ? -LINUX_ENOENT : (int)r;
        return copy_link(link, out, cap);
    }
    // With a reference: a close beside this readlink may let the file go (core/fd/fd_table.h).
    GuestFileDescription *file = fd < 0 ? NULL : guest_fd_acquire(proc_fds(fs), fd);
    if (!file) return -LINUX_ENOENT;
    const GuestFdResource *resource = guest_file_resource(file);
    // A file of a mounted file system has its path; any other object names itself. A mount the call
    // may not ask sends it back to run holding the tables alone (kernel_files_may_use).
    int described = describe_open_file(fs, files, resource, link, sizeof(link));
    if (described == KERNEL_RESTART_EXCLUSIVE) {
        guest_file_release(file);
        return described;
    }
    if (described)
        snprintf(link, sizeof(link), "anon_inode:[fd-%d]", fd);
    guest_file_release(file);
    return copy_link(link, out, cap);
}

static int procfs_statfs(void *instance, KernelFsNode dir, const char *path, KernelStatfs *out) {
    (void)instance; (void)dir; (void)path;
    memset(out, 0, sizeof(*out));
    out->f_type = LINUX_PROC_SUPER_MAGIC;
    out->f_bsize = 4096;
    out->f_frsize = 4096;
    out->f_namelen = 255;
    return 0;
}

// What it shows is the process's own: a restore finds it in the process it continues.
static int procfs_snapshot(void *instance, KernelFsSnapshot *out) {
    (void)instance;
    strcpy(out->kind, "procfs");
    return 0;
}

// Its files in another process (core/fs/kernfs.c, "Generated files").
// A proc mount(2) made opens its files as the process's own procfs: they are that one's.
static int procfs_owns(void *view, const GuestFdResource *file) {
    KernelProcFs *fs = kernel_procfs_process(view);
    return kernel_generated_owns(&kernel_procfs_ops, fs, file) ||
           (file->ops == &fdinfo_ops && ((const ProcFdInfo *)file->metadata)->fs == fs) ||
           kernel_proc_mem_of(file, fs);
}
// A generated file's description says its inode; /proc/PID/mem's has none of its own (its
// description says which process: core/fs/proc_mem.h).
static int procfs_node_of(void *view, const GuestFdResource *file, KernelFsNode *out) {
    return kernel_generated_node_of(kernel_procfs_process(view), file, out);
}

static int procfs_adopt(void *mount_fs, struct Instance *instance, KernelObjectId id, uint64_t ino, GuestFdResource *out) {
    KernelProcFs *fs = kernel_procfs_process(mount_fs);
    if (ino) return kernel_generated_adopt(&kernel_procfs_ops, fs, instance, id, ino, LINUX_PROC_SUPER_MAGIC, out);
    int32_t pid = kernel_proc_mem_adopt(fs, instance, id, out);
    if (pid < 0) return pid;
    KernelPidView view;
    int known = !view_of(fs, pid, &view);
    kernel_proc_mem_owner(out, process_ino(pid, FILE_MEM), known ? view.task.cred.euid : 0,
                          known ? view.task.cred.egid : 0);
    return 0;
}

// The path of a file or directory it made, for /proc/PID/fd (kernel_blob_name, kernel_listing_open,
// and the files of a process's directory that are not text made once: oom_score_adj, fdinfo/N,
// uid_map, gid_map and setgroups). `mount_fs` may be a mount(2)'s view: its files are the process's
// own procfs's (kernel_procfs_process).
static int procfs_describe_file(void *mount_fs, const GuestFdResource *file, char *out, size_t cap) {
    KernelProcFs *fs = kernel_procfs_process(mount_fs);
    int error = kernel_blob_describe(&kernel_procfs_ops, fs, file, out, cap);
    if (error == -LINUX_ENOENT) error = kernel_generated_describe_file(fs, file, out, cap);
    if (error == -LINUX_ENOENT) error = kernel_proc_userns_describe(fs, file, out, cap);
    if (error != -LINUX_ENOENT) return error;
    int length = -1;
    if (file->ops == &oom_ops && ((const OomFile *)file->metadata)->fs == fs) {
        length = snprintf(out, cap, "/%s", ((const OomFile *)file->metadata)->path);
    } else if (file->ops == &fdinfo_ops && ((const ProcFdInfo *)file->metadata)->fs == fs) {
        const ProcFdInfo *info = file->metadata;
        length = info->thread_dir ? snprintf(out, cap, "/%d/task/%d/fdinfo/%d", (int)info->pid, (int)info->tid, info->fd)
                                  : snprintf(out, cap, "/%d/fdinfo/%d", (int)info->pid, info->fd);
    } else {
        return -LINUX_ENOENT;
    }
    return length < 0 || (size_t)length >= cap ? -LINUX_ENAMETOOLONG : 0;
}

// Permission, Linux's proc_sys_permission: a user namespace's limits are writable by whoever has
// CAP_SYS_RESOURCE in the namespace it is in (kernel/ucount.c, set_permissions), whatever its uid,
// and readable by all; every other file is decided from its mode.
// A process's own fd directory (/proc/PID/fd, /proc/PID/task/TID/fd, PID its own) is open to it
// whatever its mode, as Linux's proc_fd_permission: one that changed uid and so is not dumpable
// still reads its descriptors' links there.
static int procfs_access(void *instance, KernelFsNode dir, const char *relative, int nofollow, unsigned mode) {
    (void)nofollow;
    KernelProcFs *fs = instance;
    char path[KERNEL_PATH_MAX];
    if (dir.aux || kernel_generated_path(dir, relative, path, sizeof(path))) return KERNEL_FS_ACCESS_BY_MODE;
    size_t length = strlen(path);
    if (length >= 3 && !strcmp(path + length - 3, "/fd")) {
        Target target;
        if (process_target(kernel_procfs_process(instance), kernel_procfs_options(instance), path, 1, &target) == 1 &&
            target.own &&
            !strcmp(target.sub, "fd"))
            return 0;
        return KERNEL_FS_ACCESS_BY_MODE;
    }
    mode &= ~(unsigned)KERNEL_ACCESS_LOOKUP;
    if (!user_namespace_limits(fs) || strcmp(path, MAX_USER_NAMESPACES)) return KERNEL_FS_ACCESS_BY_MODE;
    unsigned granted = KERNEL_ACCESS_READ;
    if (kernel_cred_effective_cap(kernel_cred_current(), KERNEL_CAP_SYS_RESOURCE)) granted |= KERNEL_ACCESS_WRITE;
    return mode & ~granted ? -LINUX_EACCES : 0;
}

const KernelFsOps kernel_procfs_ops = {
    .access = procfs_access,
    .concurrent = 1,
    .owns = procfs_owns,
    .adopt_description = procfs_adopt,
    .open = procfs_open, .chmod = pressure_chmod, .chown = pressure_chown,
    .stat = procfs_stat,
    .statfs = procfs_statfs,
    .readlink = procfs_readlink,
    .describe = kernel_generated_describe,
    .describe_file = procfs_describe_file,
    .node_of = procfs_node_of,
    .node_release = kernel_generated_node_release,
    .snapshot = procfs_snapshot,
};
