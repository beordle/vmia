// FUSE inside the guest (runtime/refactor/12-fuse.md): a daemon that speaks the raw protocol on
// /dev/fuse, and clients in other processes that use its mount. Run by tests/linux/run.sh under
// the worker (and by tools/wine_smoke.sh under the Windows worker):
//
//   fuse all [PARENT]
//              mounts in a new directory of PARENT (/tmp by default); reads, writes, lists,
//              renames and stats through the daemon; checks the device's own rules (read buffer,
//              CLONE, BACKING_OPEN); where the instance offers FUSE_PASSTHROUGH, reads, writes and
//              maps a file backed by a host file in PARENT without a READ or WRITE reaching the
//              daemon; kills the daemon and sees ENOTCONN, also in a client that
//              was waiting on it; unmounts; then mounts again and unmounts while the daemon runs,
//              which ends it with ENODEV.
//   fuse orphan DIRECTORY
//              mounts at DIRECTORY, kills the daemon, prints "orphan mounted" and waits 20
//              seconds: a snapshot taken meanwhile is refused.
//   fuse bind PARENT
//              recursively binds a tmpfs directory containing a FUSE mount, then checks that
//              the copied mount remains usable after the source mounts are removed.
//
// The daemon writes "daemon ..." lines and the client "client ..." lines; the program prints
// PASSED when every check held.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fuse.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

static int failures;

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            printf("FAIL %s:%d: %s (errno %d)\n", __FILE__, __LINE__, #condition, errno);          \
            fflush(stdout);                                                                        \
            failures++;                                                                            \
        }                                                                                          \
    } while (0)

// ---- The daemon ---------------------------------------------------------------------------------

enum { NODES = 64, DATA_MAX = 512 * 1024, MAX_WRITE = 64 * 1024 };

typedef struct {
    int used;
    uint64_t parent;
    char name[256];
    uint32_t mode;
    char *data;
    size_t size;
    char target[256];
} Node;

static Node nodes[NODES]; // nodeid = index; 1 is the root
static int device = -1;
// The daemon tells the client what it got here: "r" once mounted, "s" for the slow read.
static int events = -1;
static unsigned getxattr_requests, lookups, forgets, slow_reads;
static int passthrough_offered;
// The READ and WRITE requests the daemon got, which the size of node `requests` tells (never
// cached); node `through` opens with FOPEN_PASSTHROUGH on `backing_id`, the host file at
// `backing_path`, once check_attached registered it.
static unsigned data_requests;
static uint64_t requests_node, through_node;
static int backing_id;
static char backing_path[96];

static void attr_of(uint64_t id, struct fuse_attr *attr) {
    memset(attr, 0, sizeof(*attr));
    attr->ino = id;
    attr->mode = nodes[id].mode;
    attr->nlink = S_ISDIR(nodes[id].mode) ? 2 : 1;
    attr->size = S_ISLNK(nodes[id].mode) ? strlen(nodes[id].target)
                 : id == requests_node      ? data_requests
                                            : nodes[id].size;
    attr->blocks = (attr->size + 511) / 512;
    attr->blksize = 4096;
    attr->uid = getuid();
    attr->gid = getgid();
}

static uint64_t child(uint64_t parent, const char *name) {
    for (uint64_t i = 2; i < NODES; ++i)
        if (nodes[i].used && nodes[i].parent == parent && !strcmp(nodes[i].name, name)) return i;
    return 0;
}

static uint64_t make(uint64_t parent, const char *name, uint32_t mode) {
    for (uint64_t i = 2; i < NODES; ++i)
        if (!nodes[i].used) {
            nodes[i] = (Node){.used = 1, .parent = parent, .mode = mode};
            snprintf(nodes[i].name, sizeof(nodes[i].name), "%s", name);
            return i;
        }
    return 0;
}

static void reply(uint64_t unique, int error, const void *body, size_t length) {
    struct fuse_out_header header = {.len = (uint32_t)(sizeof(header) + (error ? 0 : length)), .error = error,
                                     .unique = unique};
    struct iovec parts[] = {{&header, sizeof(header)}, {(void *)body, error ? 0 : length}};
    if (writev(device, parts, 2) != (ssize_t)header.len)
    {
        printf("daemon reply to %llu failed: errno %d\n", (unsigned long long)unique, errno);
        failures++;
    }
}

static void reply_entry(uint64_t unique, uint64_t id) {
    struct fuse_entry_out out = {.nodeid = id, .generation = 1, .entry_valid = 1, .attr_valid = id != requests_node};
    attr_of(id, &out.attr);
    reply(unique, 0, &out, sizeof(out));
}

static void reply_attr(uint64_t unique, uint64_t id) {
    struct fuse_attr_out out = {.attr_valid = id != requests_node};
    attr_of(id, &out.attr);
    reply(unique, 0, &out, sizeof(out));
}

static void serve(const struct fuse_in_header *in, const void *body) {
    uint64_t id = in->nodeid;
    const char *name = body;
    // FORGET of a node that is gone (unlinked) is no request: it has no reply.
    int no_reply = in->opcode == FUSE_FORGET || in->opcode == FUSE_BATCH_FORGET || in->opcode == FUSE_INTERRUPT;
    if ((id >= NODES || !nodes[id].used) && in->opcode != FUSE_INIT && in->opcode != FUSE_DESTROY && !no_reply)
        return reply(in->unique, -ENOENT, NULL, 0);
    switch (in->opcode) {
    case FUSE_INIT: {
        const struct fuse_init_in *init = body;
        uint64_t flags = init->flags;
        if (flags & FUSE_INIT_EXT) flags |= (uint64_t)init->flags2 << 32;
        passthrough_offered = (flags & FUSE_PASSTHROUGH) != 0;
        printf("daemon init %u.%u\n", init->major, init->minor);
        // Passthrough is taken when offered, so that BACKING_OPEN registers (check_attached).
        uint64_t agreed = flags & (FUSE_BIG_WRITES | FUSE_PASSTHROUGH);
        if (agreed >> 32) agreed |= FUSE_INIT_EXT;
        struct fuse_init_out out = {.major = FUSE_KERNEL_VERSION, .minor = FUSE_KERNEL_MINOR_VERSION,
                                    .max_readahead = init->max_readahead, .flags = (uint32_t)agreed,
                                    .flags2 = (uint32_t)(agreed >> 32), .max_write = MAX_WRITE, .time_gran = 1,
                                    .max_stack_depth = agreed & FUSE_PASSTHROUGH ? 1 : 0};
        return reply(in->unique, 0, &out, sizeof(out));
    }
    case FUSE_DESTROY:
        printf("daemon destroy\n");
        return reply(in->unique, 0, NULL, 0);
    case FUSE_LOOKUP: {
        ++lookups;
        uint64_t found = child(id, name);
        return found ? reply_entry(in->unique, found) : reply(in->unique, -ENOENT, NULL, 0);
    }
    case FUSE_FORGET: ++forgets; return;
    case FUSE_BATCH_FORGET: ++forgets; return;
    case FUSE_INTERRUPT: return;
    case FUSE_GETATTR: return reply_attr(in->unique, id);
    case FUSE_SETATTR: {
        const struct fuse_setattr_in *set = body;
        if (set->valid & FATTR_MODE) nodes[id].mode = (nodes[id].mode & S_IFMT) | (set->mode & 07777);
        if (set->valid & FATTR_SIZE) {
            if (set->size > DATA_MAX) return reply(in->unique, -EFBIG, NULL, 0);
            nodes[id].data = realloc(nodes[id].data, set->size ? set->size : 1);
            if (set->size > nodes[id].size) memset(nodes[id].data + nodes[id].size, 0, set->size - nodes[id].size);
            nodes[id].size = set->size;
        }
        return reply_attr(in->unique, id);
    }
    case FUSE_OPEN:
    case FUSE_OPENDIR: {
        struct fuse_open_out out = {.fh = id + 1000};
        if (id == through_node) {
            if (!backing_id) return reply(in->unique, -EIO, NULL, 0);
            out.open_flags = FOPEN_PASSTHROUGH;
            out.backing_id = backing_id;
        }
        return reply(in->unique, 0, &out, sizeof(out));
    }
    case FUSE_READ: {
        const struct fuse_read_in *read = body;
        ++data_requests;
        if (!strcmp(nodes[id].name, "slow")) {
            // Never answered: the test kills the daemon while a client waits for this.
            ++slow_reads;
            printf("daemon slow read\n");
            fflush(stdout);
            if (write(events, "s", 1) != 1) CHECK(0);
            return;
        }
        size_t size = nodes[id].size;
        size_t from = read->offset < size ? read->offset : size;
        size_t length = size - from < read->size ? size - from : read->size;
        return reply(in->unique, 0, nodes[id].data + from, length);
    }
    case FUSE_WRITE: {
        const struct fuse_write_in *write = body;
        ++data_requests;
        if (write->offset + write->size > DATA_MAX) return reply(in->unique, -EFBIG, NULL, 0);
        if (write->size > MAX_WRITE) printf("daemon write larger than max_write: %u\n", write->size);
        size_t end = write->offset + write->size;
        if (end > nodes[id].size) {
            nodes[id].data = realloc(nodes[id].data, end);
            memset(nodes[id].data + nodes[id].size, 0, end - nodes[id].size);
            nodes[id].size = end;
        }
        memcpy(nodes[id].data + write->offset, (const char *)body + sizeof(*write), write->size);
        struct fuse_write_out out = {.size = write->size};
        return reply(in->unique, 0, &out, sizeof(out));
    }
    case FUSE_READDIR: {
        const struct fuse_read_in *read = body;
        char *buffer = calloc(1, read->size);
        size_t used = 0;
        uint64_t index = 0;
        for (uint64_t i = 0; i < NODES + 2; ++i) {
            const char *entry;
            uint64_t ino;
            if (i == 0) entry = ".", ino = id;
            else if (i == 1) entry = "..", ino = nodes[id].parent ? nodes[id].parent : 1;
            else if (i - 2 >= 2 && nodes[i - 2].used && nodes[i - 2].parent == id) entry = nodes[i - 2].name, ino = i - 2;
            else continue;
            ++index;
            if (index <= read->offset) continue;
            size_t length = FUSE_DIRENT_SIZE(&(struct fuse_dirent){.namelen = (uint32_t)strlen(entry)});
            if (used + length > read->size) break;
            struct fuse_dirent *dirent = (void *)(buffer + used);
            dirent->ino = ino;
            dirent->off = index;
            dirent->namelen = (uint32_t)strlen(entry);
            dirent->type = (nodes[ino].mode & S_IFMT) >> 12;
            memcpy(dirent->name, entry, dirent->namelen);
            used += length;
        }
        reply(in->unique, 0, buffer, used);
        free(buffer);
        return;
    }
    case FUSE_CREATE: {
        const struct fuse_create_in *create = body;
        const char *new_name = (const char *)body + sizeof(*create);
        if (child(id, new_name)) return reply(in->unique, -EEXIST, NULL, 0);
        uint64_t made = make(id, new_name, S_IFREG | (create->mode & 07777));
        if (!made) return reply(in->unique, -ENOSPC, NULL, 0);
        struct {
            struct fuse_entry_out entry;
            struct fuse_open_out open;
        } out = {.entry = {.nodeid = made, .generation = 1, .entry_valid = 1, .attr_valid = 1},
                 .open = {.fh = made + 1000}};
        attr_of(made, &out.entry.attr);
        return reply(in->unique, 0, &out, sizeof(out));
    }
    case FUSE_MKDIR: {
        const struct fuse_mkdir_in *mkdir = body;
        const char *new_name = (const char *)body + sizeof(*mkdir);
        if (child(id, new_name)) return reply(in->unique, -EEXIST, NULL, 0);
        uint64_t made = make(id, new_name, S_IFDIR | (mkdir->mode & 07777));
        return made ? reply_entry(in->unique, made) : reply(in->unique, -ENOSPC, NULL, 0);
    }
    case FUSE_SYMLINK: {
        const char *target = name + strlen(name) + 1;
        if (child(id, name)) return reply(in->unique, -EEXIST, NULL, 0);
        uint64_t made = make(id, name, S_IFLNK | 0777);
        if (!made) return reply(in->unique, -ENOSPC, NULL, 0);
        snprintf(nodes[made].target, sizeof(nodes[made].target), "%s", target);
        return reply_entry(in->unique, made);
    }
    case FUSE_READLINK:
        return reply(in->unique, 0, nodes[id].target, strlen(nodes[id].target));
    case FUSE_UNLINK:
    case FUSE_RMDIR: {
        uint64_t found = child(id, name);
        if (!found) return reply(in->unique, -ENOENT, NULL, 0);
        if (in->opcode == FUSE_RMDIR) {
            if (!S_ISDIR(nodes[found].mode)) return reply(in->unique, -ENOTDIR, NULL, 0);
            for (uint64_t i = 2; i < NODES; ++i)
                if (nodes[i].used && nodes[i].parent == found) return reply(in->unique, -ENOTEMPTY, NULL, 0);
        } else if (S_ISDIR(nodes[found].mode)) {
            return reply(in->unique, -EISDIR, NULL, 0);
        }
        free(nodes[found].data);
        nodes[found] = (Node){0};
        return reply(in->unique, 0, NULL, 0);
    }
    case FUSE_RENAME: {
        const struct fuse_rename_in *rename = body;
        const char *from = (const char *)body + sizeof(*rename);
        const char *to = from + strlen(from) + 1;
        uint64_t found = child(id, from);
        if (!found) return reply(in->unique, -ENOENT, NULL, 0);
        uint64_t existing = child(rename->newdir, to);
        if (existing) {
            free(nodes[existing].data);
            nodes[existing] = (Node){0};
        }
        nodes[found].parent = rename->newdir;
        snprintf(nodes[found].name, sizeof(nodes[found].name), "%s", to);
        return reply(in->unique, 0, NULL, 0);
    }
    case FUSE_STATFS: {
        struct fuse_statfs_out out = {.st = {.blocks = 1000, .bfree = 500, .bavail = 500, .files = NODES,
                                             .ffree = 10, .bsize = 4096, .namelen = 255, .frsize = 4096}};
        return reply(in->unique, 0, &out, sizeof(out));
    }
    case FUSE_FLUSH:
    case FUSE_RELEASE:
    case FUSE_RELEASEDIR:
    case FUSE_FSYNC:
        return reply(in->unique, 0, NULL, 0);
    case FUSE_GETXATTR:
        ++getxattr_requests;
        return reply(in->unique, -ENOSYS, NULL, 0);
    default:
        return reply(in->unique, -ENOSYS, NULL, 0);
    }
}

// The device's own rules, before mounting with it.
static void check_device(int fd) {
    char small[1024];
    // An open that no mount or CLONE attached reads EPERM, as Linux.
    CHECK(read(fd, small, sizeof(small)) == -1 && errno == EPERM);
    int clone = open("/dev/fuse", O_RDWR);
    CHECK(clone >= 0);
    uint32_t other = (uint32_t)fd;
    // Neither is attached to a connection yet: CLONE has nothing to join.
    CHECK(ioctl(clone, FUSE_DEV_IOC_CLONE, &other) == -1 && errno == EINVAL);
    close(clone);
    struct stat status;
    CHECK(fstat(fd, &status) == 0 && S_ISCHR(status.st_mode) && major(status.st_rdev) == 10 &&
          minor(status.st_rdev) == 229);
}

// Once mounted: CLONE joins the connection, a small read buffer is EINVAL, and BACKING_OPEN
// registers a backing file when the instance offers passthrough (its broker imports host handles
// between processes), else answers EOPNOTSUPP.
static void check_attached(int fd) {
    int clone = open("/dev/fuse", O_RDWR);
    uint32_t other = (uint32_t)fd;
    CHECK(clone >= 0 && ioctl(clone, FUSE_DEV_IOC_CLONE, &other) == 0);
    CHECK(ioctl(clone, FUSE_DEV_IOC_CLONE, &other) == -1 && errno == EINVAL);
    char small[1024];
    CHECK(read(clone, small, sizeof(small)) == -1 && errno == EINVAL);
    close(clone);
    int backing = open("/proc/self/exe", O_RDONLY);
    if (backing < 0) backing = open("/dev/null", O_RDONLY);
    struct fuse_backing_map map = {.fd = backing};
    int id = ioctl(fd, FUSE_DEV_IOC_BACKING_OPEN, &map);
    if (passthrough_offered) {
        // The instance offers passthrough (its broker imports handles): a backing file registers.
        CHECK(id > 0);
        uint32_t close_id = (uint32_t)id;
        CHECK(ioctl(fd, FUSE_DEV_IOC_BACKING_CLOSE, &close_id) == 0);
        printf("daemon passthrough checked\n");
    } else {
        CHECK(id == -1 && errno == EOPNOTSUPP);
        printf("daemon passthrough skipped: not offered\n");
    }
    close(backing);
    if (!passthrough_offered) return;
    // The backing file of node `through`, a host file next to the mount point. The daemon closes
    // its descriptor once it is registered, as Linux allows: the instance holds the file
    // (BACKING_OPEN takes a reference), and the clients' opens fetch it from there.
    backing = open(backing_path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    CHECK(backing >= 0 && write(backing, "backing data", 12) == 12);
    map.fd = backing;
    backing_id = ioctl(fd, FUSE_DEV_IOC_BACKING_OPEN, &map);
    CHECK(backing_id > 0);
    close(backing);
}

// Mounts at `point` and serves until the device says the mount is gone (ENODEV) or the daemon is
// killed. Tells `to_client` once mounted, and of the slow read.
static void daemon_main(const char *point, int to_client) {
    failures = 0; // the daemon's own checks, not those of the client it was forked from
    events = to_client;
    nodes[1] = (Node){.used = 1, .mode = S_IFDIR | 0755};
    uint64_t slow = make(1, "slow", S_IFREG | 0644);
    nodes[slow].size = 10;
    nodes[slow].data = calloc(1, 10);
    requests_node = make(1, "requests", S_IFREG | 0444);
    through_node = make(1, "through", S_IFREG | 0644);
    device = open("/dev/fuse", O_RDWR | O_CLOEXEC);
    CHECK(device >= 0);
    check_device(device);
    char options[128];
    snprintf(options, sizeof(options), "fd=%d,rootmode=40000,user_id=%u,group_id=%u,default_permissions", device,
             getuid(), getgid());
    CHECK(mount("fusetest", point, "fuse.fusetest", MS_NOSUID | MS_NODEV, options) == 0);
    // A second mount of one connection is EINVAL, as Linux.
    CHECK(mount("fusetest", "/", "fuse", 0, options) == -1 && errno == EINVAL);
    size_t size = MAX_WRITE + 64 * 1024;
    char *buffer = malloc(size);
    int checked = 0;
    for (;;) {
        ssize_t length = read(device, buffer, size);
        if (length < 0) {
            if (errno == EINTR) continue;
            printf("daemon read ends: %s\n", errno == ENODEV ? "ENODEV" : strerror(errno));
            break;
        }
        const struct fuse_in_header *in = (const void *)buffer;
        CHECK((size_t)length >= sizeof(*in) && in->len == (uint32_t)length);
        if (getenv("FUSE_TEST_TRACE"))
            printf("daemon op %u node %llu unique %llu pid %u\n", in->opcode, (unsigned long long)in->nodeid,
                   (unsigned long long)in->unique, in->pid);
        serve(in, buffer + sizeof(*in));
        if (in->opcode == FUSE_INIT && !checked) {
            checked = 1;
            check_attached(device);
            if (write(events, "r", 1) != 1) CHECK(0);
        }
    }
    printf("daemon getxattr requests %u\n", getxattr_requests);
    printf("daemon %s\n", failures ? "FAILED" : "done");
    fflush(stdout);
    _exit(failures ? 1 : 0);
}

// ---- The clients --------------------------------------------------------------------------------

static char point[64];

static char *at(const char *name) {
    static char paths[4][192];
    static int next;
    char *path = paths[next++ % 4];
    snprintf(path, sizeof(paths[0]), "%s/%s", point, name);
    return path;
}

// Starts a daemon and returns once it has mounted; its later news arrives on `events`.
static pid_t start_daemon(void) {
    int pipes[2];
    CHECK(pipe(pipes) == 0);
    pid_t pid = fork();
    if (!pid) {
        close(pipes[0]);
        daemon_main(point, pipes[1]);
    }
    close(pipes[1]);
    if (events >= 0) close(events);
    events = pipes[0];
    char byte;
    CHECK(read(events, &byte, 1) == 1 && byte == 'r');
    return pid;
}

// The ways a path comes to the mount (core/fd/files.c finds a mount by its path's length first): through
// "..", through a symlink to the mount point, and from a working directory above it; a sibling
// whose path is as long as the mount point's is not in the mount.
static void check_mount_paths(void) {
    struct stat status;
    const char *slash = strrchr(point, '/');
    char parent[64], path[192];
    snprintf(parent, sizeof(parent), "%.*s", (int)(slash - point), point);
    snprintf(path, sizeof(path), "%s/../%s/hello", point, slash + 1);
    CHECK(stat(path, &status) == 0 && status.st_size == 10);

    char link[96];
    snprintf(link, sizeof(link), "%s.link", point);
    struct statfs fs;
    if (symlink(point, link) == 0) {
        snprintf(path, sizeof(path), "%s/hello", link);
        CHECK(stat(path, &status) == 0 && status.st_size == 10);
        CHECK(statfs(link, &fs) == 0 && fs.f_type == 0x65735546);
        CHECK(unlink(link) == 0);
    } else {
        CHECK(errno == EPERM); // a host directory that holds no symlinks (Windows, unprivileged)
    }

    char sibling[64];
    snprintf(sibling, sizeof(sibling), "%s/fuse-test-XXXXXX", parent);
    CHECK(mkdtemp(sibling) != NULL && strlen(sibling) == strlen(point));
    snprintf(path, sizeof(path), "%s/hello", sibling);
    CHECK(stat(path, &status) == -1 && errno == ENOENT);
    CHECK(statfs(sibling, &fs) == 0 && fs.f_type != 0x65735546);
    CHECK(rmdir(sibling) == 0);

    char cwd[256];
    CHECK(getcwd(cwd, sizeof(cwd)) != NULL && chdir(parent) == 0);
    CHECK(stat(slash + 1, &status) == 0 && S_ISDIR(status.st_mode));
    snprintf(path, sizeof(path), "./%s//hello", slash + 1);
    CHECK(stat(path, &status) == 0 && status.st_size == 10);
    CHECK(chdir(cwd) == 0);
}

static void check_files(void) {
    struct stat status;
    CHECK(stat(point, &status) == 0 && S_ISDIR(status.st_mode));
    struct statfs fs;
    CHECK(statfs(point, &fs) == 0 && fs.f_type == 0x65735546 && fs.f_bsize == 4096 && fs.f_blocks == 1000);

    // Write, read back, seek.
    int fd = open(at("hello"), O_CREAT | O_EXCL | O_WRONLY, 0644);
    CHECK(fd >= 0);
    CHECK(write(fd, "hello fuse", 10) == 10);
    CHECK(close(fd) == 0);
    CHECK(open(at("hello"), O_CREAT | O_EXCL | O_WRONLY, 0644) == -1 && errno == EEXIST);
    char text[64] = {0};
    fd = open(at("hello"), O_RDONLY);
    CHECK(fd >= 0 && read(fd, text, sizeof(text)) == 10 && !strcmp(text, "hello fuse"));
    CHECK(lseek(fd, 6, SEEK_SET) == 6 && read(fd, text, 4) == 4 && !memcmp(text, "fuse", 4));
    CHECK(pread(fd, text, 5, 0) == 5 && !memcmp(text, "hello", 5));
    CHECK(lseek(fd, 0, SEEK_END) == 10);
    CHECK(fstat(fd, &status) == 0 && status.st_size == 10 && S_ISREG(status.st_mode) && (status.st_mode & 0777) == 0644);
    close(fd);
    CHECK(stat(at("hello"), &status) == 0 && status.st_size == 10);
    CHECK(stat(at("missing"), &status) == -1 && errno == ENOENT);
    check_mount_paths();

    // Appending, truncating.
    fd = open(at("hello"), O_WRONLY | O_APPEND);
    CHECK(fd >= 0 && write(fd, "!", 1) == 1);
    close(fd);
    CHECK(stat(at("hello"), &status) == 0 && status.st_size == 11);
    CHECK(truncate(at("hello"), 5) == 0 && stat(at("hello"), &status) == 0 && status.st_size == 5);
    fd = open(at("hello"), O_WRONLY | O_TRUNC);
    CHECK(fd >= 0);
    close(fd);
    CHECK(stat(at("hello"), &status) == 0 && status.st_size == 0);

    // A write larger than the daemon's max_write goes as several requests; read back whole.
    enum { BIG = 200 * 1024 };
    char *big = malloc(BIG), *back = malloc(BIG);
    for (int i = 0; i < BIG; ++i) big[i] = (char)(i * 7);
    fd = open(at("big"), O_CREAT | O_RDWR, 0600);
    CHECK(fd >= 0);
    ssize_t written = 0;
    while (written < BIG) {
        ssize_t n = write(fd, big + written, BIG - written);
        if (n <= 0) break;
        written += n;
    }
    CHECK(written == BIG);
    ssize_t got = 0;
    while (got < BIG) {
        ssize_t n = pread(fd, back + got, BIG - got, got);
        if (n <= 0) break;
        got += n;
    }
    CHECK(got == BIG && !memcmp(big, back, BIG));
    close(fd);
    free(big);
    free(back);

    // Directories, listing, rename, links.
    CHECK(mkdir(at("dir"), 0755) == 0);
    CHECK(mkdir(at("dir"), 0755) == -1 && errno == EEXIST);
    fd = open(at("dir/inner"), O_CREAT | O_WRONLY, 0600);
    CHECK(fd >= 0);
    close(fd);
    CHECK(rmdir(at("dir")) == -1 && errno == ENOTEMPTY);
    CHECK(rename(at("dir/inner"), at("moved")) == 0);
    CHECK(stat(at("dir/inner"), &status) == -1 && errno == ENOENT);
    CHECK(stat(at("moved"), &status) == 0 && S_ISREG(status.st_mode));
    CHECK(symlink("hello", at("link")) == 0);
    char target[64] = {0};
    CHECK(readlink(at("link"), target, sizeof(target)) == 5 && !strcmp(target, "hello"));
    CHECK(lstat(at("link"), &status) == 0 && S_ISLNK(status.st_mode));
    CHECK(stat(at("link"), &status) == 0 && S_ISREG(status.st_mode));
    DIR *directory = opendir(point);
    CHECK(directory != NULL);
    unsigned seen = 0;
    for (struct dirent *entry; directory && (entry = readdir(directory));) {
        if (!strcmp(entry->d_name, "hello")) seen |= 1;
        if (!strcmp(entry->d_name, "dir") && entry->d_type == DT_DIR) seen |= 2;
        if (!strcmp(entry->d_name, "moved")) seen |= 4;
        if (!strcmp(entry->d_name, "link") && entry->d_type == DT_LNK) seen |= 8;
        if (!strcmp(entry->d_name, ".")) seen |= 16;
    }
    if (directory) closedir(directory);
    CHECK(seen == 31);
    // A working directory inside the mount, and paths relative to it.
    char cwd[256];
    CHECK(getcwd(cwd, sizeof(cwd)) != NULL);
    CHECK(chdir(at("dir")) == 0);
    CHECK(mkdir("sub", 0700) == 0 && stat("../hello", &status) == 0);
    CHECK(rmdir("sub") == 0);
    CHECK(chdir(cwd) == 0);
    CHECK(unlink(at("moved")) == 0 && unlink(at("link")) == 0 && rmdir(at("dir")) == 0);

    // Another process of the instance sees the same files.
    pid_t reader = fork();
    if (!reader) {
        int other = open(at("hello"), O_WRONLY);
        _exit(other >= 0 && write(other, "child", 5) == 5 ? 0 : 1);
    }
    int child_status;
    CHECK(waitpid(reader, &child_status, 0) == reader && WIFEXITED(child_status) && !WEXITSTATUS(child_status));
    CHECK(stat(at("hello"), &status) == 0 && status.st_size == 5);

    printf("client files checked\n");
}

// The daemon's READ and WRITE requests so far.
static unsigned daemon_requests(void) {
    struct stat status;
    CHECK(stat(at("requests"), &status) == 0);
    return (unsigned)status.st_size;
}

// FOPEN_PASSTHROUGH: reads, writes and a mapping of `through` go to its backing host file, in
// this process and in another, and no READ or WRITE reaches the daemon.
static void check_passthrough(void) {
    struct stat status;
    if (stat(backing_path, &status) != 0) { // the daemon made it once passthrough was agreed
        printf("client passthrough skipped: not offered\n");
        return;
    }
    // The counter counts: a read of a file the daemon serves is one request.
    unsigned before = daemon_requests();
    char text[64] = {0};
    int fd = open(at("hello"), O_RDONLY);
    CHECK(fd >= 0 && read(fd, text, sizeof(text)) >= 0);
    close(fd);
    unsigned counted = daemon_requests();
    CHECK(counted > before);

    fd = open(at("through"), O_RDWR);
    CHECK(fd >= 0);
    memset(text, 0, sizeof(text));
    CHECK(read(fd, text, 7) == 7 && !memcmp(text, "backing", 7));
    CHECK(write(fd, "-", 1) == 1); // at the open file's offset: 7
    CHECK(pwrite(fd, "PASS", 4, 0) == 4);
    CHECK(lseek(fd, 0, SEEK_END) == 12 && write(fd, "!", 1) == 1);
    CHECK(fstat(fd, &status) == 0 && status.st_size == 13);
    CHECK(pread(fd, text, sizeof(text), 0) == 13 && !memcmp(text, "PASSing-data!", 13));
    // A private mapping: the contents as they are at mmap.
    char *map = mmap(NULL, 13, PROT_READ, MAP_PRIVATE, fd, 0);
    CHECK(map != MAP_FAILED && !memcmp(map, "PASSing-data!", 13));
    if (map != MAP_FAILED) munmap(map, 13);
    // A shared mapping is the backing file's pages: a later write through the fd shows in it, and
    // a store into it is what the fd reads.
    map = mmap(NULL, 13, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) printf("FAIL client passthrough MAP_SHARED: errno %d\n", errno);
    CHECK(map != MAP_FAILED && !memcmp(map, "PASSing-data!", 13));
    if (map != MAP_FAILED) {
        CHECK(pwrite(fd, "Pass", 4, 0) == 4 && !memcmp(map, "Passing-data!", 13));
        memcpy(map, "PASS", 4);
        CHECK(pread(fd, text, 13, 0) == 13 && !memcmp(text, "PASSing-data!", 13));
        CHECK(munmap(map, 13) == 0);
    }
    // Another process imports a copy of its own.
    pid_t other = fork();
    if (!other) {
        int mine = open(at("through"), O_RDWR);
        char read_back[16] = {0};
        _exit(mine >= 0 && pread(mine, read_back, 4, 0) == 4 && !memcmp(read_back, "PASS", 4) &&
                      pwrite(mine, "pass", 4, 0) == 4 && close(mine) == 0
                  ? 0
                  : 1);
    }
    int child_status;
    CHECK(waitpid(other, &child_status, 0) == other && WIFEXITED(child_status) && !WEXITSTATUS(child_status));
    CHECK(close(fd) == 0);
    CHECK(daemon_requests() == counted);
    // What the clients wrote is in the host file.
    int host = open(backing_path, O_RDONLY);
    memset(text, 0, sizeof(text));
    CHECK(host >= 0 && read(host, text, sizeof(text)) == 13 && !memcmp(text, "passing-data!", 13));
    close(host);
    printf("client passthrough checked\n");
}

// The daemon dies while a client waits on it: that client, and every later request, see ENOTCONN.
static void check_daemon_death(pid_t daemon) {
    // Only the waiter holds the write end of `gone`: it reads end of file once the waiter ended.
    int gone[2];
    CHECK(pipe(gone) == 0);
    pid_t waiter = fork();
    if (!waiter) {
        close(gone[0]);
        int fd = open(at("slow"), O_RDONLY);
        if (fd < 0) {
            printf("FAIL waiter: open: errno %d\n", errno);
            _exit(1);
        }
        char byte;
        ssize_t n = read(fd, &byte, 1);
        if (n == -1 && errno == ENOTCONN) _exit(0);
        printf("FAIL waiter: read %zd, errno %d\n", n, errno);
        _exit(1);
    }
    close(gone[1]);
    // The daemon is killed once it holds the waiter's read, however long the waiter takes to get
    // there; a waiter that fails before that ends, and the check below says so.
    struct pollfd watch[] = {{.fd = events, .events = POLLIN}, {.fd = gone[0], .events = POLLIN}};
    while (poll(watch, 2, -1) < 0) CHECK(errno == EINTR);
    char byte;
    CHECK((watch[0].revents & POLLIN) && read(events, &byte, 1) == 1 && byte == 's');
    close(gone[0]);
    CHECK(kill(daemon, SIGKILL) == 0);
    int status;
    CHECK(waitpid(daemon, &status, 0) == daemon && WIFSIGNALED(status));
    CHECK(waitpid(waiter, &status, 0) == waiter && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    struct stat info;
    CHECK(stat(at("hello"), &info) == -1 && errno == ENOTCONN);
    CHECK(open(at("hello"), O_RDONLY) == -1 && errno == ENOTCONN);
    // The mount stays until it is unmounted; then the directory under it is back.
    CHECK(umount2(point, 0) == 0);
    CHECK(stat(point, &info) == 0 && S_ISDIR(info.st_mode));
    CHECK(stat(at("hello"), &info) == -1 && errno == ENOENT);
    CHECK(umount2(point, 0) == -1 && errno == EINVAL);
    printf("client daemon death checked\n");
}

// umount while the daemon runs: DESTROY, then its read ends with ENODEV and it exits cleanly.
static void check_umount(void) {
    pid_t daemon = start_daemon();
    int fd = open(at("note"), O_CREAT | O_WRONLY, 0600);
    CHECK(fd >= 0 && write(fd, "x", 1) == 1);
    close(fd);
    // The daemon answers GETXATTR with ENOSYS once: the connection remembers it.
    char value[16];
    CHECK(getxattr(at("note"), "user.x", value, sizeof(value)) == -1 && errno == EOPNOTSUPP);
    CHECK(getxattr(at("note"), "user.x", value, sizeof(value)) == -1 && errno == EOPNOTSUPP);
    CHECK(umount2(point, 0) == 0);
    int status;
    CHECK(waitpid(daemon, &status, 0) == daemon && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    struct stat info;
    CHECK(stat(at("note"), &info) == -1 && errno == ENOENT);
    printf("client umount checked\n");
}

// A mount whose daemon is gone, in a process that is then the instance's only one: a snapshot
// refuses it (the mount and its connection are not saved), and the guest goes on.
static int orphan(const char *directory) {
    if (strlen(directory) >= sizeof(point)) return 2; // mount points are held to 63 bytes
    snprintf(point, sizeof(point), "%s", directory);
    snprintf(backing_path, sizeof(backing_path), "%s.backing", point);
    pid_t daemon = start_daemon();
    CHECK(kill(daemon, SIGKILL) == 0);
    int status;
    CHECK(waitpid(daemon, &status, 0) == daemon);
    printf("orphan mounted\n");
    for (int second = 0; second < 20; ++second) sleep(1);
    CHECK(umount2(point, 0) == 0);
    unlink(backing_path);
    return failures ? 1 : 0;
}

static int recursive_bind(const char *parent) {
    snprintf(point, sizeof(point), "%s/fuse-test-XXXXXX", parent);
    CHECK(mkdtemp(point) != NULL);
    snprintf(backing_path, sizeof(backing_path), "%s.backing", point);
    pid_t daemon = start_daemon();
    char source[64], target[64], child[96], copy[96], file[112];
    snprintf(source, sizeof(source), "%s/fuse-source-XXXXXX", parent);
    snprintf(target, sizeof(target), "%s/fuse-target-XXXXXX", parent);
    CHECK(mkdtemp(source) != NULL && mkdtemp(target) != NULL);
    snprintf(child, sizeof(child), "%s/emulated", source);
    snprintf(copy, sizeof(copy), "%s/emulated", target);
    CHECK(mount("tmpfs", source, "tmpfs", 0, "mode=755") == 0);
    CHECK(mkdir(child, 0755) == 0 && mkdir(copy, 0755) == 0);
    CHECK(mount(point, child, NULL, MS_BIND, NULL) == 0);
    CHECK(mount(source, target, NULL, MS_BIND | MS_REC, NULL) == 0);
    struct statfs original, copied;
    CHECK(statfs(point, &original) == 0 && statfs(copy, &copied) == 0 &&
          original.f_type == 0x65735546 && copied.f_type == original.f_type);
    snprintf(file, sizeof(file), "%s/note", copy);
    int fd = open(file, O_CREAT | O_RDWR, 0600);
    CHECK(fd >= 0 && write(fd, "bind", 4) == 4);
    CHECK(umount2(child, 0) == 0 && umount2(point, 0) == 0);
    char text[8] = {0};
    CHECK(pread(fd, text, 4, 0) == 4 && !strcmp(text, "bind"));
    CHECK(close(fd) == 0);
    CHECK(statfs(copy, &copied) == 0 && copied.f_type == original.f_type);
    CHECK(umount2(target, MNT_DETACH) == 0);
    CHECK(rmdir(child) == 0);
    CHECK(umount2(source, 0) == 0);
    int status;
    CHECK(waitpid(daemon, &status, 0) == daemon && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(rmdir(copy) == 0 && rmdir(source) == 0 &&
          rmdir(target) == 0 && rmdir(point) == 0);
    unlink(backing_path);
    printf("%s\n", failures ? "FAILED" : "PASSED");
    return failures ? 1 : 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc == 3 && !strcmp(argv[1], "orphan")) return orphan(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "bind")) return recursive_bind(argv[2]);
    if (argc < 2 || argc > 3 || strcmp(argv[1], "all")) {
        fprintf(stderr, "usage: fuse all [PARENT] | fuse orphan DIRECTORY\n");
        return 2;
    }
    // The mount point's parent must be a directory every process of the instance sees (the
    // Windows worker's /tmp is a tmpfs of each process).
    snprintf(point, sizeof(point), "%s/fuse-test-XXXXXX", argc == 3 ? argv[2] : "/tmp");
    CHECK(mkdtemp(point) != NULL);
    snprintf(backing_path, sizeof(backing_path), "%s.backing", point);
    pid_t daemon = start_daemon();
    check_files();
    check_passthrough();
    check_daemon_death(daemon);
    check_umount();
    rmdir(point);
    unlink(backing_path);
    printf("%s\n", failures ? "FAILED" : "PASSED");
    return failures ? 1 : 0;
}
