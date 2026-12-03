// procfs (core/kernfs.h): /proc as the process sees it, generated at open.

#include "kernfs.h"
#include "../abi_wire.h"
#include "../errno_map.h"
#include "../instance.h"
#include "../net/identity.h"
#include "../net/loopback.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <unistd.h>
#endif

void kernel_procfs_init(KernelProcFs *fs, GuestMachine machine, const GuestMemory *memory, GuestFdTable *files,
                        int64_t (*get_pid)(void), int64_t (*get_ppid)(void)) {
    memset(fs, 0, sizeof(*fs));
    fs->machine = machine;
    fs->memory = memory;
    fs->files = files;
    fs->get_pid = get_pid;
    fs->get_ppid = get_ppid;
    strcpy(fs->exe_path, "/bin/elfrun");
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

static int64_t pid_of(const KernelProcFs *fs) { return fs->get_pid ? fs->get_pid() : 1; }
static int64_t ppid_of(const KernelProcFs *fs) { return fs->get_ppid ? fs->get_ppid() : 0; }

static int online_cpus(void) {
#if defined(_WIN32)
    return 4;
#else
    long count = sysconf(_SC_NPROCESSORS_ONLN);
    if (count < 1) count = 4;
    if (count > 64) count = 64;
    return (int)count;
#endif
}

// ---- File contents ----------------------------------------------------------------------------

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

static char *maps(const KernelProcFs *fs, size_t *length) {
    Text text;
    if (!text_start(&text)) return NULL;
    int failed = 0;
    const GuestMemory *memory = fs->memory;
    for (size_t i = 0; memory && i < memory->region_count && !failed; ++i) {
        GuestRegion region = memory->regions[i];
        failed = text_append(&text, "%012llx-%012llx %c%c%cp 00000000 00:00 0\n",
                             (unsigned long long)region.start.value,
                             (unsigned long long)(region.start.value + region.size),
                             (region.permissions & GUEST_READ) ? 'r' : '-',
                             (region.permissions & GUEST_WRITE) ? 'w' : '-',
                             (region.permissions & GUEST_EXEC) ? 'x' : '-');
    }
    if (memory && memory->stack.size && !failed)
        failed = text_append(&text, "%012llx-%012llx rw-p 00000000 00:00 0 [stack]\n",
                             (unsigned long long)memory->stack.start.value,
                             (unsigned long long)(memory->stack.start.value + memory->stack.size));
    return text_finish(&text, failed, length);
}

static char *status(const KernelProcFs *fs, size_t *length) {
    const char *slash = strrchr(fs->exe_path, '/');
    const char *name = slash ? slash + 1 : (fs->exe_path[0] ? fs->exe_path : "elfrun");
    uint32_t uid = guest_effective_uid(), gid = guest_effective_gid();
    Text text;
    if (!text_start(&text)) return NULL;
    int failed = text_append(&text,
                             "Name:\t%.15s\nState:\tR (running)\nTgid:\t%lld\nPid:\t%lld\nPPid:\t%lld\n"
                             "Uid:\t%u\t%u\t%u\t%u\nGid:\t%u\t%u\t%u\t%u\nFDSize:\t%d\n"
                             "VmSize:\t65536 kB\nVmRSS:\t16384 kB\nThreads:\t1\n",
                             name, (long long)pid_of(fs), (long long)pid_of(fs), (long long)ppid_of(fs),
                             uid, uid, uid, uid, gid, gid, gid, gid, GUEST_FD_LIMIT);
    return text_finish(&text, failed, length);
}

static char *cpuinfo(const KernelProcFs *fs, size_t *length) {
    Text text;
    if (!text_start(&text)) return NULL;
    int failed = 0;
    int aarch64 = fs->machine == GUEST_AARCH64;
    const char *features = fs->cpu_features ? fs->cpu_features
                           : aarch64        ? "fp asimd aes pmull sha1 sha2 crc32"
                                            : "fpu sse sse2 ssse3 sse4_1 sse4_2 popcnt avx";
    for (int cpu = 0; cpu < online_cpus() && !failed; ++cpu)
        failed = aarch64
            ? text_append(&text, "processor\t: %d\nBogoMIPS\t: 48.00\nFeatures\t: %s\n"
                                 "CPU implementer\t: 0x41\nCPU architecture: 8\n\n", cpu, features)
            : text_append(&text, "processor\t: %d\nvendor_id\t: GenuineIntel\nmodel name\t: VMIA Virtual x86_64 CPU\n"
                                 "cpu MHz\t\t: 3000.000\nflags\t\t: %s\n\n", cpu, features);
    return text_finish(&text, failed, length);
}

static char *uptime(size_t *length) {
    double seconds = (double)kernel_clock_monotonic_ns() / 1e9;
    char line[64];
    snprintf(line, sizeof(line), "%.2f %.2f\n", seconds, seconds * 4.0);
    return copy_text(line, length);
}

static const struct {
    const char *name;
    uint64_t ino;
    const char *text;
} fixed_files[] = {
    {"meminfo", 1002,
     "MemTotal:        8388608 kB\nMemFree:         6291456 kB\nMemAvailable:    6291456 kB\n"
     "Buffers:          262144 kB\nCached:          1048576 kB\nSwapTotal:             0 kB\n"
     "SwapFree:              0 kB\n"},
    {"version", 1004, "Linux version 6.6.0-vmia (gcc 14.2.0) #1 SMP\n"},
    {"loadavg", 1005, "0.05 0.05 0.05 1/16 1\n"},
    {"stat", 1006, "cpu  100 0 100 10000 0 0 0 0 0 0\ncpu0 25 0 25 2500 0 0 0 0 0 0\nbtime 1700000000\n"},
    {"sys/fs/inotify/max_user_watches", 1007, "524288\n"},
    {"sys/fs/inotify/max_user_instances", 1008, "1024\n"},
};

static const struct {
    const char *name;
    uint64_t ino;
    const char *text;
} fixed_process_files[] = {
    {"environ", 1104, ""},
    {"statm", 1109, "16384 4096 1024 512 0 3072 0\n"},
    {"oom_score_adj", 1110, "0\n"},
};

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

// The process's own directory: "self", "thread-self" or its pid. Sets *sub to the path below it.
static int process_directory(const KernelProcFs *fs, const char *path, const char **sub) {
    char pid[32];
    snprintf(pid, sizeof(pid), "%lld", (long long)pid_of(fs));
    const char *names[] = {"self", "thread-self", pid};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        size_t length = strlen(names[i]);
        if (strncmp(path, names[i], length)) continue;
        if (!path[length]) *sub = "";
        else if (path[length] == '/') *sub = path + length + 1;
        else continue;
        return 1;
    }
    return 0;
}

// The contents of the regular file at `path`, or NULL with *ino 0 when there is none.
static char *generate(const KernelProcFs *fs, const char *path, size_t *length, uint64_t *ino) {
    *ino = 0;
    for (size_t i = 0; i < sizeof(fixed_files) / sizeof(fixed_files[0]); ++i)
        if (!strcmp(path, fixed_files[i].name)) {
            *ino = fixed_files[i].ino;
            return copy_text(fixed_files[i].text, length);
        }
    for (size_t i = 0; i < sizeof(identity_files) / sizeof(identity_files[0]); ++i)
        if (!strcmp(path, identity_files[i].name)) {
            *ino = identity_files[i].ino;
            return kernel_net_render(identity_files[i].file, length);
        }
    for (size_t i = 0; i < sizeof(socket_files) / sizeof(socket_files[0]); ++i)
        if (!strcmp(path, socket_files[i].name)) {
            *ino = socket_files[i].ino;
            return kernel_loopback_render_proc(socket_files[i].protocol, socket_files[i].ipv6,
                                               fs->instance ? next_socket : NULL, fs->instance, length);
        }
    if (!strcmp(path, "cpuinfo")) return *ino = 1001, cpuinfo(fs, length);
    if (!strcmp(path, "uptime")) return *ino = 1003, uptime(length);

    const char *sub;
    if (!process_directory(fs, path, &sub)) return NULL;
    for (size_t i = 0; i < sizeof(fixed_process_files) / sizeof(fixed_process_files[0]); ++i)
        if (!strcmp(sub, fixed_process_files[i].name)) {
            *ino = fixed_process_files[i].ino;
            return copy_text(fixed_process_files[i].text, length);
        }
    if (!strcmp(sub, "maps")) return *ino = 1101, maps(fs, length);
    if (!strcmp(sub, "status")) return *ino = 1102, status(fs, length);
    if (!strcmp(sub, "cmdline")) {
        *ino = 1103;
        *length = fs->cmdline_len ? fs->cmdline_len : 7;
        char *copy = malloc(*length + 1);
        if (copy) {
            memcpy(copy, fs->cmdline_len ? fs->cmdline : "elfrun\0", *length);
            copy[*length] = 0;
        }
        return copy;
    }
    char line[256];
    if (!strcmp(sub, "stat")) {
        *ino = 1105;
        long long pid = (long long)pid_of(fs);
        snprintf(line, sizeof(line),
                 "%lld (elfrun) R %lld %lld %lld 0 -1 0 0 0 0 0 0 0 0 0 20 0 1 0 1 67108864 4096 "
                 "18446744073709551615 0 0 0 0 0 0 0 0 0 0 0 0 17 0 0 0 0 0 0\n",
                 pid, (long long)ppid_of(fs), pid, pid);
        return copy_text(line, length);
    }
    if (!strcmp(sub, "limits")) {
        *ino = 1106;
        snprintf(line, sizeof(line),
                 "Limit                     Soft Limit           Hard Limit           Units\n"
                 "Max open files            %d                 %d                 files\n",
                 GUEST_FD_LIMIT, GUEST_FD_LIMIT);
        return copy_text(line, length);
    }
    if (!strcmp(sub, "auxv")) {
        *ino = 1111;
        // AT_PAGESZ with the guest's page size (GuestAbi.page_size) where there is guest memory,
        // then AT_NULL.
        uint64_t auxv[4] = {0}, *end = auxv;
        if (fs->memory) *end++ = 6, *end++ = fs->memory->page_size;
        *length = (size_t)(end + 2 - auxv) * sizeof(*auxv);
        char *copy = malloc(*length);
        if (copy) memcpy(copy, auxv, *length);
        return copy;
    }
    return NULL;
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

// ---- Directories ------------------------------------------------------------------------------

static int open_directory(KernelProcFs *fs, const char *path, const char *sub, uint64_t kflags, KernelOpened *out) {
    static const KernelDirEntry root[] = {
        {".", 1000, KERNEL_DT_DIR}, {"..", 1, KERNEL_DT_DIR}, {"self", 1100, KERNEL_DT_LNK},
        {"cpuinfo", 1001, KERNEL_DT_REG}, {"meminfo", 1002, KERNEL_DT_REG}, {"uptime", 1003, KERNEL_DT_REG},
        {"version", 1004, KERNEL_DT_REG}, {"loadavg", 1005, KERNEL_DT_REG}, {"stat", 1006, KERNEL_DT_REG},
        {"net", 1200, KERNEL_DT_DIR},
    };
    static const KernelDirEntry net[] = {
        {".", 1200, KERNEL_DT_DIR},       {"..", 1000, KERNEL_DT_DIR},    {"dev", 1201, KERNEL_DT_REG},
        {"route", 1202, KERNEL_DT_REG},   {"if_inet6", 1203, KERNEL_DT_REG}, {"tcp", 1204, KERNEL_DT_REG},
        {"tcp6", 1205, KERNEL_DT_REG},    {"udp", 1206, KERNEL_DT_REG},   {"udp6", 1207, KERNEL_DT_REG},
    };
    static const KernelDirEntry process[] = {
        {".", 1100, KERNEL_DT_DIR}, {"..", 1000, KERNEL_DT_DIR}, {"exe", 1107, KERNEL_DT_LNK},
        {"fd", 1108, KERNEL_DT_DIR}, {"maps", 1101, KERNEL_DT_REG}, {"status", 1102, KERNEL_DT_REG},
        {"cmdline", 1103, KERNEL_DT_REG}, {"environ", 1104, KERNEL_DT_REG}, {"stat", 1105, KERNEL_DT_REG},
        {"limits", 1106, KERNEL_DT_REG},
    };
    static const KernelDirEntry descriptors[] = {{".", 1108, KERNEL_DT_DIR}, {"..", 1100, KERNEL_DT_DIR}};
    static const KernelDirEntry task[] = {{".", 1112, KERNEL_DT_DIR}, {"..", 1100, KERNEL_DT_DIR}};

    const KernelDirEntry *fixed;
    size_t count, extra = 0;
    uint64_t ino;
    if (!sub && !strcmp(path, "net")) fixed = net, count = sizeof(net) / sizeof(net[0]), ino = 1200;
    else if (!sub) fixed = root, count = sizeof(root) / sizeof(root[0]), ino = 1000;
    else if (!*sub) fixed = process, count = sizeof(process) / sizeof(process[0]), ino = 1100;
    else if (!strcmp(sub, "fd")) fixed = descriptors, count = 2, extra = GUEST_FD_LIMIT, ino = 1108;
    else if (!strcmp(sub, "task")) fixed = task, count = 2, extra = 1, ino = 1112;
    else return -LINUX_ENOENT;

    KernelDirEntry *entries = calloc(count + extra, sizeof(*entries));
    if (!entries) return -LINUX_ENOMEM;
    memcpy(entries, fixed, count * sizeof(*fixed));
    if (sub && !strcmp(sub, "fd")) {
        for (int fd = 0; fd < GUEST_FD_LIMIT; ++fd) {
            if (!guest_fd_get(fs->files, fd)) continue;
            KernelDirEntry *entry = &entries[count++];
            *entry = (KernelDirEntry){.ino = 2000u + (uint64_t)fd, .type = KERNEL_DT_LNK};
            snprintf(entry->name, sizeof(entry->name), "%d", fd);
        }
    } else if (sub && !strcmp(sub, "task")) {
        KernelDirEntry *entry = &entries[count++];
        *entry = (KernelDirEntry){.ino = 1113, .type = KERNEL_DT_DIR};
        snprintf(entry->name, sizeof(entry->name), "%lld", (long long)pid_of(fs));
    }
    return kernel_listing_open(fs, path, entries, count, ino, LINUX_PROC_SUPER_MAGIC, kflags, out);
}

// ---- KernelFsOps ------------------------------------------------------------------------------

static int procfs_open(void *instance, KernelFsNode dir, const char *relative, uint64_t kflags, uint32_t mode,
                       KernelOpened *out) {
    (void)mode;
    KernelProcFs *fs = instance;
    char path[KERNEL_PATH_MAX];
    int error = kernel_generated_path(dir, relative, path, sizeof(path));
    if (error) return error;
    if (kflags & KOPEN_CREAT) return -LINUX_EACCES;
    const char *sub = NULL;
    int in_process = process_directory(fs, path, &sub);
    if (!*path || !strcmp(path, "net") || (in_process && (!*sub || !strcmp(sub, "fd") || !strcmp(sub, "task"))))
        return open_directory(fs, path, in_process ? sub : NULL, kflags, out);
    if (in_process && !strncmp(sub, "fd/", 3)) {
        // A magic link: opening it yields the open file it names.
        int fd = descriptor_number(sub + 3);
        GuestFileDescription *file = fd < 0 ? NULL : guest_fd_acquire(fs->files, fd);
        if (!file) return -LINUX_ENOENT;
        *out = (KernelOpened){.existing = file};
        return 0;
    }
    if (in_process && !strcmp(sub, "exe")) {
        // Another: the executable itself, wherever its path now leads.
        if (!fs->exe_file) return -LINUX_ENOENT;
        *out = (KernelOpened){.existing = guest_file_retain(fs->exe_file)};
        return 0;
    }
    size_t length = 0;
    uint64_t ino;
    char *data = generate(fs, path, &length, &ino);
    if (!data) return ino ? -LINUX_ENOMEM : -LINUX_ENOENT;
    return kernel_blob_open(data, length, ino, LINUX_PROC_SUPER_MAGIC, kflags, out);
}

static void directory_stat(KernelStat *out, uint64_t ino, uint32_t mode, uint32_t links) {
    out->ino = ino;
    out->mode = mode;
    out->nlink = links;
}

static int procfs_stat(void *instance, KernelFsNode dir, const char *relative, int nofollow, KernelStat *out) {
    KernelProcFs *fs = instance;
    char path[KERNEL_PATH_MAX];
    int error = kernel_generated_path(dir, relative, path, sizeof(path));
    if (error) return error;
    memset(out, 0, sizeof(*out));
    out->uid = guest_effective_uid();
    out->gid = guest_effective_gid();
    out->blksize = 4096;
    if (!*path) return directory_stat(out, 1000, 0040555u, 2), 0;
    if (!strcmp(path, "net")) return directory_stat(out, 1200, 0040555u, 2), 0;
    const char *sub;
    if (process_directory(fs, path, &sub)) {
        if (!*sub) {
            int link = nofollow && (!strcmp(path, "self") || !strcmp(path, "thread-self"));
            return directory_stat(out, 1100, link ? 0120777u : 0040555u, link ? 1 : 2), 0;
        }
        if (!strcmp(sub, "fd")) return directory_stat(out, 1108, 0040500u, 2), 0;
        if (!strcmp(sub, "task")) return directory_stat(out, 1112, 0040555u, 3), 0;
        if (!strcmp(sub, "exe")) {
            if (!nofollow && fs->exe_file) return KERNEL_FS_STAT_OPENED;
            return directory_stat(out, 1107, 0120777u, 1), 0;
        }
        if (!strncmp(sub, "fd/", 3)) {
            int fd = descriptor_number(sub + 3);
            if (fd < 0 || !guest_fd_get(fs->files, fd)) return -LINUX_ENOENT;
            if (!nofollow) return KERNEL_FS_STAT_OPENED;
            return directory_stat(out, 2000u + (uint64_t)fd, 0120700u, 1), 0;
        }
    }
    size_t length = 0;
    uint64_t ino;
    char *data = generate(fs, path, &length, &ino);
    if (!data) return ino ? -LINUX_ENOMEM : -LINUX_ENOENT;
    free(data);
    directory_stat(out, ino, 0100444u, 1);
    out->size = (int64_t)length;
    return 0;
}

static int64_t copy_link(const char *target, char *out, size_t cap) {
    size_t length = strlen(target);
    if (length > cap) length = cap;
    memcpy(out, target, length);
    return (int64_t)length;
}

static int64_t procfs_readlink(void *instance, KernelFsNode dir, const char *relative, char *out, size_t cap) {
    KernelProcFs *fs = instance;
    char path[KERNEL_PATH_MAX];
    int error = kernel_generated_path(dir, relative, path, sizeof(path));
    if (error) return error;
    char target[KERNEL_PATH_MAX];
    if (!strcmp(path, "self") || !strcmp(path, "thread-self")) {
        snprintf(target, sizeof(target), "%lld", (long long)pid_of(fs));
        return copy_link(target, out, cap);
    }
    const char *sub;
    if (!process_directory(fs, path, &sub)) return -LINUX_ENOENT;
    if (!strcmp(sub, "exe")) return copy_link(fs->exe_path, out, cap);
    if (strncmp(sub, "fd/", 3)) return *sub ? -LINUX_ENOENT : -LINUX_EINVAL;
    int fd = descriptor_number(sub + 3);
    const GuestFdResource *resource = fd < 0 ? NULL : guest_fd_get(fs->files, fd);
    if (!resource) return -LINUX_ENOENT;
    // A file of a mounted file system has its path; any other object names itself.
    if ((!fs->mounts || kernel_files_describe_file(fs->mounts, resource, target, sizeof(target))) &&
        (!resource->ops || !resource->ops->describe ||
         resource->ops->describe(resource->metadata, target, sizeof(target))) &&
        (!fs->describe_host_fd || fs->describe_host_fd(*resource, target, sizeof(target))))
        snprintf(target, sizeof(target), "anon_inode:[fd-%d]", fd);
    return copy_link(target, out, cap);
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

const KernelFsOps kernel_procfs_ops = {
    .open = procfs_open,
    .stat = procfs_stat,
    .statfs = procfs_statfs,
    .readlink = procfs_readlink,
    .describe = kernel_generated_describe,
    .node_of = kernel_generated_node_of,
    .node_release = kernel_generated_node_release,
    .snapshot = procfs_snapshot,
};
