// Kernel object scopes (core/scope.h; refactor/07-instance.md, 7.1).
//
// Every KernelFileOps table in the shared runtime declares its scope. The tables are found in the sources,
// not linked, so that the Windows worker's tables are held to it on a Linux machine too, and a
// new table cannot be forgotten. A table of scope KSCOPE_PROCESS without an after_fork is a copy
// after fork where Linux may share it: each one is listed below with the reason that is right
// for now. One with a wait queue has an after_fork whatever its scope's reason: the child's copy
// of the queue loses the waiters of the parent's threads (kernel_wq_forked). Then kernel_files_after_fork is checked with a table of the test's own.

#include "check.h"
#include "core/audio/dsp.h"
#include "core/instance/instance.h"
#include "linux_errno.h"
#include "core/fd/files.h"
#include "core/fs/kernfs.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

// Directories of runtime/ whose tables are not held to it yet, with the reason.
static const char *const skipped_directories[][2] = {
    {"host/darwin", "the macOS worker's own objects join when that worker's files move onto the mount table"},
    {"legacy", "the desktop and checkpoint runtime uses separate file operation tables"},
};

// Tables of scope KSCOPE_PROCESS without after_fork, as "path:table", with the reason.
static const char *const exemptions[][2] = {
    {"core/fs/cgroup.c:cgroup_file_ops", "the cgroups belong to the instance; only the read position and text are copied"},
    {"core/fs/trace.c:trace_file_ops", "the ring belongs to the instance; only the read position and text are copied"},
    {"core/fs/procfs.c:proc_sysctl_ops", "the setting belongs to the instance; only the read position is copied"},
    {"core/fs/procfs.c:oom_ops", "the same task identity in the shared process table; only the read position is copied"},
    {"core/fs/procfs.c:qtag_ops", "writes resolve descriptors in the caller's table and update instance accounting"},
    {"core/fs/procfs.c:quota_ops", "the same quota name and generation in the instance; only the read position is copied"},
    {"core/net/xtables.c:xt_socket_ops", "the socket holds only family and flags; the rules belong to the instance"},
    {"core/fs/power.c:wake_ops", "wake sources belong to the instance; the read buffer and position are copied"},
    {"core/fs/procfs.c:fd_path_ops", "an O_PATH locator of a /proc/PID/fd link or of a socket inode, fixed at open: "
                                   "a copy names the same pid, descriptor and inode; the child's copy still names "
                                   "the parent's table"},
    {"host/nommu/guest_stdio.c:wasm_stream_ops", "Wasm and ESP32 fork guests within one host process; "
                                                "the description and its wrapped pipe stay shared"},
    {"core/fs/camera.c:camera_ops", "a copied handle still names the same device generation; its synthetic frame "
                                  "counter stays local to the reader"},
    {"core/gpu/virtgpu.c:gpu_file_ops", "a DRM file's handles are its description's, as Linux's drm_file: only an "
                                       "instance whose processes share one host process (M:1) has a GPU, where "
                                       "parent and child share the description (refactor/41-gpu.md)"},
    {"core/gpu/virtgpu.c:gpu_buffer_ops", "an exported buffer names its resource, of the same one GPU"},
    {"core/fs/indexfs.c:directory_ops", "an open directory of an immutable layer is the directory and a position: a "
                                        "copy lists the same entries; only the offset is not shared"},
    {"core/fs/indexfs.c:serial_directory_ops", "the same, of an index whose source does not allow threads at once"},
    {"core/fs/overlayfs.c:directory_ops", "an open directory of an overlay is its path and a listing taken at the "
                                          "first read: a copy lists the same tree; only the offset is not shared"},
    {"core/task/darwin_mdns.c:darwin_mdns_ops", "a built-in mDNSResponder client socket holds only its per-connection "
                                                "request/response ring buffer; it is opened CLOEXEC and not shared"},
    {"core/task/darwin_necp.c:darwin_necp_ops", "a Darwin NECP client fd is opened guarded/CLOEXEC and holds only "
                                                "process-local client UUID sequence state"},
};

enum { EXEMPTIONS = sizeof(exemptions) / sizeof(exemptions[0]) };
static int exemption_matches[EXEMPTIONS];
static unsigned tables_found;

static const char *exemption(const char *key) {
    for (size_t index = 0; index < EXEMPTIONS; ++index)
        if (!strcmp(exemptions[index][0], key)) {
            ++exemption_matches[index];
            return exemptions[index][1];
        }
    return NULL;
}

// Tables of scope KSCOPE_PROCESS with a wait queue and no after_fork, whose queue something else
// gives the child new, as "path:table", with what.
static const char *const queues_forgotten[][2] = {
    {"core/fs/camera.c:camera_ops", "its queue is its KernelWakeWatch's, which kernel_wake_forked makes new"},
    {"host/nommu/guest_stdio.c:wasm_stream_ops", "its wrapped pipe queue stays in the same host process"},
};

enum { QUEUES_FORGOTTEN = sizeof(queues_forgotten) / sizeof(queues_forgotten[0]) };
static int queue_forgotten_used[QUEUES_FORGOTTEN];

static const char *queue_forgotten(const char *key) {
    for (size_t index = 0; index < QUEUES_FORGOTTEN; ++index)
        if (!strcmp(queues_forgotten[index][0], key)) {
            queue_forgotten_used[index] = 1;
            return queues_forgotten[index][1];
        }
    return NULL;
}

static char *read_file(const char *path) {
    FILE *file = fopen(path, "rb");
    if (!file) return NULL;
    long size = fseek(file, 0, SEEK_END) ? -1 : ftell(file);
    if (size >= 0 && fseek(file, 0, SEEK_SET)) size = -1;
    char *text = size >= 0 ? malloc((size_t)size + 1) : NULL;
    if (text && fread(text, 1, (size_t)size, file) != (size_t)size) {
        free(text);
        text = NULL;
    }
    if (text) text[size] = 0;
    (void)fclose(file);
    return text;
}

// Checks every "KernelFileOps NAME = {" initializer of one source file.
static void check_source(const char *path, const char *relative) {
    char *text = read_file(path);
    CHECK(text != NULL);
    if (!text) return;
    for (const char *at = text; (at = strstr(at, "KernelFileOps ")); ++at) {
        const char *name = at + strlen("KernelFileOps ");
        size_t length = strspn(name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_");
        if (!length || strncmp(name + length, " = {", 4)) continue;
        // Function-local tables have an indented closing brace. Stop before the next table.
        const char *end = strstr(name, "};");
        CHECK(end != NULL);
        if (!end) break;
        char key[256], body[8192];
        if (snprintf(key, sizeof(key), "%s:%.*s", relative, (int)length, name) >= (int)sizeof(key)) continue;
        size_t size = (size_t)(end - name) < sizeof(body) - 1 ? (size_t)(end - name) : sizeof(body) - 1;
        memcpy(body, name, size);
        body[size] = 0;
        ++tables_found;
        const char *scope = strstr(body, ".scope = KSCOPE_");
        if (!scope || !strncmp(scope + strlen(".scope = KSCOPE_"), "NONE", 4)) {
            fprintf(stderr, "%s declares no scope\n", key);
            CHECK(!"every KernelFileOps table declares its scope");
            continue;
        }
        int process = !strncmp(scope + strlen(".scope = KSCOPE_"), "PROCESS,", 8);
        int forks = strstr(body, ".after_fork =") != NULL;
        if (process && !forks && !exemption(key)) {
            fprintf(stderr, "%s: scope KSCOPE_PROCESS, no after_fork and no exemption\n", key);
            CHECK(!"a process-scope table without after_fork is on the exemption list");
        }
        if (process && !forks && strstr(body, ".wait_queue =") && !queue_forgotten(key)) {
            // A thread of the parent that waited on the object as it forked is not in the child,
            // but its waiter, on that thread's stack, would stay on the child's copy of the queue.
            fprintf(stderr, "%s: scope KSCOPE_PROCESS and a wait queue, no after_fork\n", key);
            CHECK(!"a process-scope table with a wait queue forgets the parent's waiters in after_fork");
        }
    }
    free(text);
}

static int skipped(const char *relative) {
    for (size_t index = 0; index < sizeof(skipped_directories) / sizeof(skipped_directories[0]); ++index)
        if (!strcmp(relative, skipped_directories[index][0])) return 1;
    return 0;
}

static void check_directory(const char *root, const char *relative) {
    char path[4096];
    if (snprintf(path, sizeof(path), "%s%s%s", root, *relative ? "/" : "", relative) >= (int)sizeof(path)) return;
    DIR *directory = opendir(path);
    CHECK(directory != NULL);
    if (!directory) return;
    for (struct dirent *entry; (entry = readdir(directory));) {
        if (entry->d_name[0] == '.') continue;
        char child[4096], child_path[4096];
        if (snprintf(child, sizeof(child), "%s%s%s", relative, *relative ? "/" : "", entry->d_name) >=
                (int)sizeof(child) ||
            snprintf(child_path, sizeof(child_path), "%s/%s", root, child) >= (int)sizeof(child_path))
            continue;
        struct stat status;
        if (stat(child_path, &status)) continue;
        if (S_ISDIR(status.st_mode)) {
            if (!skipped(child)) check_directory(root, child);
        } else {
            size_t length = strlen(child);
            if (length > 2 && !strcmp(child + length - 2, ".c")) check_source(child_path, child);
        }
    }
    closedir(directory);
}

static void check_tables(void) {
    // This file is tests/core/test_scope.c; the sources are in runtime/ beside tests/.
    char root[4096];
    snprintf(root, sizeof(root), "%s", __FILE__);
    char *tail = strstr(root, "tests/core/test_scope.c");
    CHECK(tail != NULL);
    if (!tail) return;
    strcpy(tail, "runtime");
    check_directory(root, "");
    CHECK(tables_found >= 15);
    for (size_t index = 0; index < EXEMPTIONS; ++index)
        if (exemption_matches[index] != 1) {
            fprintf(stderr, "exemption %s matched %d process-scope tables without after_fork\n",
                    exemptions[index][0], exemption_matches[index]);
            CHECK(!"each exemption must name exactly one table");
        }
    for (size_t index = 0; index < QUEUES_FORGOTTEN; ++index)
        if (!queue_forgotten_used[index]) {
            fprintf(stderr, "%s names no process-scope table with a wait queue and no after_fork\n",
                    queues_forgotten[index][0]);
            CHECK(!"every table whose queue something else forgets is still one");
        }
}

// ---- kernel_files_after_fork --------------------------------------------------------------------

typedef struct {
    int calls, in_child, fail, closed;
} Probe;

static int probe_after_fork(void *object, int in_child) {
    Probe *probe = object;
    ++probe->calls;
    probe->in_child = in_child;
    return probe->fail ? -LINUX_ENOMEM : 0;
}

static void probe_close(void *object) { ++((Probe *)object)->closed; }

static const KernelFileOps probe_ops = {
    .scope = KSCOPE_PROCESS,
    .after_fork = probe_after_fork,
    .close = probe_close,
};

static GuestFdResource probe_resource(Probe *probe) {
    return (GuestFdResource){.metadata = probe, .kind = GUEST_FILE_KERNEL, .ops = &probe_ops};
}

static void check_after_fork(void) {
    GuestFdTable table;
    guest_fd_table_init(&table);
    KernelFiles files;
    CHECK_EQ(kernel_files_init(&files, &table, GUEST_X86_64, NULL), 0);
    Probe shared = {0}, failing = {.fail = 1};
    int first = guest_fd_add(&table, probe_resource(&shared), 0);
    int second = guest_fd_dup(&table, first, 10, 0); // the same description twice
    int third = guest_fd_add(&table, probe_resource(&failing), 0);
    int fourth = guest_fd_dup(&table, third, 20, 0);
    CHECK(first >= 0 && second == 10 && third >= 0 && fourth == 20);

    // The parent's side: each description once, and a failure changes nothing.
    kernel_files_after_fork(&files, 0);
    CHECK_EQ(shared.calls, 1);
    CHECK_EQ(shared.in_child, 0);
    CHECK_EQ(failing.calls, 1);
    CHECK(guest_fd_get(&table, third) && guest_fd_get(&table, fourth));

    // The child's side: a description that fails loses all its descriptors.
    kernel_files_after_fork(&files, 1);
    CHECK_EQ(shared.calls, 2);
    CHECK_EQ(shared.in_child, 1);
    CHECK(guest_fd_get(&table, first) && guest_fd_get(&table, second));
    CHECK(!guest_fd_get(&table, third) && !guest_fd_get(&table, fourth));
    CHECK_EQ(failing.closed, 1);
    guest_fd_table_close_all(&table);
    CHECK_EQ(shared.closed, 1);
    kernel_files_release(&files);
}

// A resident guest exposes /proc/pressure/memory. Opening it needs no page translation.
static uintptr_t no_subpage(const void *context, uint64_t guest) {
    (void)context;
    (void)guest;
    return 0;
}

static void check_pressure_after_fork(void) {
    GuestWindow window = {.subpages = no_subpage};
    GuestMemory memory = {.window = &window};
    KernelProcFs fs = {.memory = &memory};
    KernelOpened opened = {0};
    int error = kernel_procfs_ops.open(&fs, (KernelFsNode){0}, "pressure/memory", KOPEN_RDWR, 0, NULL, &opened);
    CHECK_EQ(error, 0);
    if (error) return;
    GuestFdResource file = opened.resource;
    KernelWaiterQueue *queue = file.ops->wait_queue ? file.ops->wait_queue(file.metadata, 0) : NULL;
    CHECK(queue && file.ops->after_fork);
    if (!queue || !file.ops->after_fork) {
        file.ops->close(file.metadata);
        return;
    }
    KernelWaiter waiter = {0};
    kernel_wq_add(queue, &waiter);

    pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        check_failures = 0;
        CHECK_EQ(file.ops->after_fork(file.metadata, 1), 0);
        CHECK(!queue->head && !queue->tail);
        file.ops->close(file.metadata);
        _exit(check_result());
    }
    CHECK_EQ(file.ops->after_fork(file.metadata, 0), 0);
    CHECK(queue->head == &waiter && queue->tail == &waiter);
    kernel_wq_remove(queue, &waiter);
    file.ops->close(file.metadata);
    if (child > 0) {
        int status;
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
}

static int64_t audio_open(void *opaque, uint32_t rate, uint32_t channels, uint32_t bits) {
    (void)opaque; (void)rate; (void)channels; (void)bits;
    return 1;
}

static int64_t audio_write(void *opaque, uint32_t id, const void *data, size_t size) {
    (void)opaque; (void)id; (void)data;
    return (int64_t)size;
}

static void audio_close(void *opaque, uint32_t id) {
    (void)id;
    ++*(int *)opaque;
}

static void check_audio_after_fork(void) {
    int closed = 0;
    const HostAudio backend = {.ctx = &closed, .open = audio_open, .write = audio_write, .close = audio_close};
    Instance instance = {.audio = kernel_audio_new(&backend)};
    CHECK(instance.audio != NULL);
    if (!instance.audio) return;

    GuestFdResource resource;
    int error = kernel_audio_open(&instance, KOPEN_WRONLY, &resource);
    CHECK_EQ(error, 0);
    if (!error) {
        char sample = 0;
        CHECK_EQ(resource.ops->write(resource.metadata, &sample, sizeof(sample), 0), sizeof(sample));
        pid_t child = fork();
        CHECK(child >= 0);
        if (child == 0) {
            check_failures = 0;
            CHECK_EQ(resource.ops->after_fork(resource.metadata, 1), 0);
            CHECK_EQ(resource.ops->write(resource.metadata, &sample, sizeof(sample), 0), -LINUX_ENODEV);
            CHECK_EQ(kernel_audio_ioctl(&resource, NULL, 0x5001, 0), -LINUX_ENODEV); // SNDCTL_DSP_SYNC
            resource.ops->close(resource.metadata);
            CHECK_EQ(closed, 0);
            kernel_audio_free(instance.audio);
            _exit(check_result());
        }
        if (child > 0) {
            int status;
            CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
        }
        CHECK_EQ(resource.ops->after_fork(resource.metadata, 0), 0);
        CHECK_EQ(resource.ops->write(resource.metadata, &sample, sizeof(sample), 0), sizeof(sample));
        resource.ops->close(resource.metadata);
        CHECK_EQ(closed, 1);
    }
    kernel_audio_free(instance.audio);
}

int main(void) {
    check_tables();
    check_after_fork();
    check_pressure_after_fork();
    check_audio_after_fork();
    return check_result();
}
