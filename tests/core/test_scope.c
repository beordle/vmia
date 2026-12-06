// Kernel object scopes (core/scope.h; refactor/07-instance.md, 7.1).
//
// Every KernelFileOps table in the shared runtime declares its scope. The tables are found in the sources,
// not linked, so that the Windows worker's tables are held to it on a Linux machine too, and a
// new table cannot be forgotten. A table of scope KSCOPE_PROCESS without an after_fork is a copy
// after fork where Linux may share it: each one is listed below with the reason that is right
// for now. Then kernel_files_after_fork is checked with a table of the test's own.

#include "check.h"
#include "errno_map.h"
#include "core/fd/files.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

// Directories of runtime/ whose tables are not held to it yet, with the reason.
static const char *const skipped_directories[][2] = {
    {"host/darwin", "the macOS worker's own objects join when that worker's files move onto the mount table"},
    {"legacy", "the desktop and checkpoint runtime uses separate file operation tables"},
};

// Tables of scope KSCOPE_PROCESS without after_fork, as "path:table", with the reason.
static const char *const exemptions[][2] = {
    {"core/task/signalfd.c:signalfd_ops", "it takes the signals of the process that reads it; the child's copy is on "
                                     "the child's KernelProcess, which is what Linux does"},
    {"core/fs/kernfs.c:blob_ops", "contents generated at open and never changed: a copy reads the same bytes; "
                                  "only the offset is no longer shared"},
    {"core/fs/kernfs.c:listing_ops", "a directory listing taken at open: as blob_ops"},
    {"core/fs/procfs.c:fdinfo_ops", "the worker can inspect only its own table; an inherited locator stays bound to "
                                  "the parent and cannot read the child's table"},
    {"core/fs/procfs.c:fd_path_ops", "an O_PATH locator of a /proc/PID/fd entry: what it names, its status and its "
                                    "flags are fixed at open and it has no offset, so a copy is the same file; a "
                                    "readlink through it reads the parent's table, as fdinfo_ops"},
    {"core/fs/devfs.c:device_ops", "null, zero, full and random have no state of their own to share"},
    {"core/fs/camera.c:camera_ops", "a copied handle still names the same device generation; its synthetic frame "
                                  "counter stays local to the reader"},
    {"core/fs/imagefs.c:file_ops", "a read-only image file: only the offset is copied instead of shared"},
    {"core/fs/indexfs.c:directory_ops", "an open directory of an immutable layer is the directory and a position: a "
                                        "copy lists the same entries; only the offset is not shared"},
    {"core/fs/overlayfs.c:directory_ops", "an open directory of an overlay is its path and a listing taken at the "
                                          "first read: a copy lists the same tree; only the offset is not shared"},
    {"core/net/netlink.c:netlink_ops", "route replies and the hotplug subscription's read cursor stay local; the "
                                     "instance owns the hotplug events"},
    {"core/event/pipe.c:pipe_ops", "the in-memory pipe (tmpfs FIFOs, socketpair-less hosts); guest pipes of forking "
                             "workers are host pipes (decision D2, 7.3)"},
};

enum { EXEMPTIONS = sizeof(exemptions) / sizeof(exemptions[0]) };
static int exemption_used[EXEMPTIONS];
static unsigned tables_found;

static const char *exemption(const char *key) {
    for (size_t index = 0; index < EXEMPTIONS; ++index)
        if (!strcmp(exemptions[index][0], key)) {
            exemption_used[index] = 1;
            return exemptions[index][1];
        }
    return NULL;
}

static char *read_file(const char *path) {
    FILE *file = fopen(path, "rb");
    if (!file) return NULL;
    fseek(file, 0, SEEK_END);
    long size = ftell(file);
    fseek(file, 0, SEEK_SET);
    char *text = size >= 0 ? malloc((size_t)size + 1) : NULL;
    if (text && fread(text, 1, (size_t)size, file) != (size_t)size) {
        free(text);
        text = NULL;
    }
    if (text) text[size] = 0;
    fclose(file);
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
        const char *end = strstr(name, "\n};");
        if (!end) continue;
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
        if (process && !strstr(body, ".after_fork =") && !exemption(key)) {
            fprintf(stderr, "%s: scope KSCOPE_PROCESS, no after_fork and no exemption\n", key);
            CHECK(!"a process-scope table without after_fork is on the exemption list");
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
        if (!exemption_used[index]) {
            fprintf(stderr, "exemption %s names no process-scope table without after_fork\n", exemptions[index][0]);
            CHECK(!"every exemption is still needed");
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
}

int main(void) {
    check_tables();
    check_after_fork();
    return check_result();
}
