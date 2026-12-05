#include "session_internal.h"
#include "darwin_guest.h"
#include "fd_events.h"
#include "process.h"
#include "rootfs.h"
#include "../core/mm.h"
#include "../core/job_control.h"
#include "../core/errno_map.h"
#include "../core/futex.h"
#include "../core/socket.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    int fd[2];
    uint64_t dev[2], ino[2];
} Target;

// Linux reserves the two high bits of a futex word for flags.
enum { SESSION_THREAD_ID_BASE = 0x20000000 };

DarwinSession *darwin_session;
_Thread_local unsigned darwin_session_thread_slot;
static unsigned worker;
static int image = -1;
static int desktop_broker = -1;
static int restore_broker = -1;
static int memory_fds[DARWIN_SESSION_OBJECTS];
static Target target[DARWIN_SESSION_OBJECTS];
static const char session_magic[8] = {'V','M','I','A','D','S','E','S'};

int darwin_session_in_desktop(void) { return desktop_broker >= 0; }

static int file_io_counted(int fd, void *buffer, size_t size, uint64_t offset, int writing, size_t *done) {
    unsigned char *p = buffer;
    if (done) *done = 0;
    while (size) {
        ssize_t n = writing ? pwrite(fd, p, size, offset) : pread(fd, p, size, offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return n ? errno : EINVAL;
        p += n;
        size -= (size_t)n;
        offset += (size_t)n;
        if (done) *done += n;
    }
    return 0;
}

static int file_io(int fd, void *buffer, size_t size, uint64_t offset, int writing) {
    return file_io_counted(fd, buffer, size, offset, writing, NULL);
}

static int append(void *bytes, size_t size, uint64_t *offset) {
    *offset = darwin_session->cursor;
    int error = file_io(image, bytes, size, *offset, 1);
    if (!error) darwin_session->cursor += size;
    return error;
}

static uint64_t page_align(uint64_t address) {
    return (address + SESSION_PAGE - 1) & ~(uint64_t)(SESSION_PAGE - 1);
}

static void notify(DarwinSession *s) {
    pthread_cond_broadcast(&s->changed);
}

static int intersects(uint64_t first, uint64_t length, uint64_t other, uint64_t end) {
    return first < end && other < first + length;
}

static int validate_snapshot(const DarwinCheckpointIdentity *elf, uint64_t hwcap) {
    DarwinSession *s = darwin_session;
    SessionHeader *h = &s->header;
    struct stat st;
    if (fstat(image, &st)) return errno;
    int error = file_io(image, h, sizeof(*h), 0, 0);
    if (error) return error;
    if (!S_ISREG(st.st_mode) || memcmp(h->magic, session_magic, sizeof(h->magic)) ||
        (h->version < SESSION_VERSION_BASE || h->version > SESSION_VERSION) ||
        h->page != SESSION_PAGE || memcmp(&h->elf, elf, sizeof(*elf)) ||
        h->machine != GUEST_AARCH64 || h->reserved ||
        h->size != (uint64_t)st.st_size || !h->workers || h->workers > DARWIN_SESSION_WORKERS ||
        h->objects > DARWIN_SESSION_OBJECTS || h->process[0].parent != 1) return EINVAL;
    if (h->hwcap & ~hwcap) return ENOTSUP;
    unsigned threads = 0;
    uint32_t tids[DARWIN_SESSION_WORKERS * DARWIN_SESSION_THREADS];
    GuestJobs jobs = {0};
    for (unsigned i = 0; !error && i < h->workers; ++i) {
        const DarwinSessionProcess *p = &h->process[i];
        if (!p->threads || p->threads > DARWIN_SESSION_THREADS || p->pid <= 1 || p->pid > INT32_MAX ||
            p->reserved || p->first < sizeof(*h) || p->first >= p->end || p->end > h->size) {
            error = EINVAL;
            break;
        }
        for (unsigned j = 0; j < i; ++j)
            if (intersects(p->first, p->end - p->first, h->process[j].first, h->process[j].end)) error = EINVAL;
        if (!error) {
            int job = guest_jobs_start(&jobs, p->pid, i ? p->parent : 0);
            if (job) error = abs(job);
        }
        if (p->end - p->first < sizeof(SessionProcess) + p->threads * sizeof(DarwinSessionThread)) {
            error = EINVAL;
            break;
        }
        for (unsigned j = 0; !error && j < p->threads; ++j) {
            DarwinSessionThread t;
            uint64_t offset = p->first + sizeof(SessionProcess) + j * sizeof(t);
            error = file_io(image, &t, sizeof(t), offset, 0);
            if (error) break;
            if (t.tid <= 1 || t.tid > INT32_MAX || (!j && t.tid != p->pid)) error = EINVAL;
            if (t.wait.kind == DARWIN_WAIT_TIMED_POLL &&
                (h->version < SESSION_VERSION || t.registers.x[8] != 73 || !t.registers.x[2])) error = EINVAL;
            for (unsigned n = 0; !error && n < threads; ++n) if (tids[n] == t.tid) error = EINVAL;
            tids[threads++] = t.tid;
        }
    }
    guest_jobs_destroy(&jobs);
    for (unsigned i = 0; !error && i < h->objects; ++i) {
        const SessionObject *o = &h->object[i];
        unsigned max_kind = h->version == SESSION_VERSION_BASE ? OBJECT_MEMORY : OBJECT_EVENT_COUNTER;
        if (o->reserved || o->kind > max_kind || o->used > 3 ||
            (o->kind == OBJECT_DESKTOP_STREAM && (!o->stream_description || o->length || o->offset || o->flags || o->used)) ||
            (o->kind == OBJECT_EVENT_COUNTER && (!o->counter_owner || !o->counter_description ||
             o->counter_value == UINT64_MAX || o->length || o->offset || o->used ||
             o->flags & ~(GUEST_EVENT_NONBLOCK | GUEST_EVENT_SEMAPHORE))) ||
            (o->kind == OBJECT_FILE && (!memchr(o->path, 0, sizeof(o->path)) || o->path[0] != '/' ||
             o->file_offset > INT64_MAX || o->flags & ~O_NONBLOCK)) ||
            (o->kind == OBJECT_PIPE && o->length > MAX_PIPE) ||
            (o->kind == OBJECT_MEMORY && (!o->length || o->length > MAX_MEMORY)) ||
            (o->length && (o->offset < sizeof(*h) || o->offset > h->size || o->length > h->size - o->offset))) error = EINVAL;
    }
    if (!error) session_checkpoint_begin_restore(&s->core, h->workers, threads);
    return error;
}

int darwin_session_attach(int control, int snapshot, int saving, const DarwinCheckpointIdentity *elf, uint64_t hwcap) {
    DarwinSession *s = mmap(NULL, sizeof(*s), PROT_READ | PROT_WRITE, MAP_SHARED, control, 0);
    if (s == MAP_FAILED) return errno;
    darwin_session = s;
    image = snapshot;
    for (unsigned i = 0; i < DARWIN_SESSION_OBJECTS; ++i) {
        target[i].fd[0] = target[i].fd[1] = -1;
        memory_fds[i] = -1;
    }
    pthread_mutex_lock(&s->lock);
    s->saving = saving;
    s->hosts[0] = getpid();
    int error;
    if (saving) {
        s->header = (SessionHeader){.version = SESSION_VERSION_BASE, .page = SESSION_PAGE, .elf = *elf,
                                     .machine = GUEST_AARCH64, .hwcap = hwcap,
                                     .arena = darwin_checkpoint_arena_base()};
        memcpy(s->header.magic, session_magic, sizeof(session_magic));
        s->cursor = sizeof(s->header);
        s->next_tid = SESSION_THREAD_ID_BASE;
        s->next_description = 4;
        s->header.process[0] = (DarwinSessionProcess){.pid = getpid(), .parent = 1};
        s->slots[0][0].tid = getpid();
        s->live[0] = 1;
        error = -session_checkpoint_add_worker(&s->core, DARWIN_SESSION_WORKERS);
    } else {
        error = validate_snapshot(elf, hwcap);
        s->next_description = UINT64_C(1) << 63;
        s->next_tid = SESSION_THREAD_ID_BASE;
    }
    if (error) session_checkpoint_abort(&s->core, -error);
    pthread_mutex_unlock(&s->lock);
    return error;
}

void darwin_session_fail(int error) {
    DarwinSession *s = darwin_session;
    if (!s) return;
    pthread_mutex_lock(&s->lock);
    session_checkpoint_abort(&s->core, -abs(error));
    atomic_store(&s->freeze, 0);
    notify(s);
    pthread_mutex_unlock(&s->lock);
}

void darwin_session_desktop_broker(int descriptor) { desktop_broker = descriptor; }

int darwin_session_saving(void) { return darwin_session && darwin_session->saving; }
int darwin_session_freezing(void) {
    return darwin_session_saving() && atomic_load_explicit(&darwin_session->freeze, memory_order_acquire);
}
unsigned darwin_session_pid(void) { return darwin_session ? darwin_session->header.process[worker].pid : (unsigned)getpid(); }
unsigned darwin_session_parent(void) { return darwin_session->header.process[worker].parent; }

int darwin_session_fork_begin(void) {
    DarwinSession *s = darwin_session;
    pthread_mutex_lock(&s->lock);
    int slot = session_checkpoint_add_worker(&s->core, DARWIN_SESSION_WORKERS);
    if (slot < 0) pthread_mutex_unlock(&s->lock);
    return slot;
}

void darwin_session_fork_end(int slot, pid_t host, unsigned parent) {
    DarwinSession *s = darwin_session;
    if (!host) {
        worker = (unsigned)slot;
        darwin_session_thread_slot = 0;
        // The parent owns the lock until the child identity is published.
        pthread_mutex_lock(&s->lock);
        pthread_mutex_unlock(&s->lock);
        return;
    }
    if (host < 0) {
        --s->core.workers;
        --s->core.threads;
    } else {
        s->header.process[slot] = (DarwinSessionProcess){.pid = host, .parent = parent};
        s->hosts[slot] = host;
        s->slots[slot][0].tid = host;
        s->live[slot] = 1;
    }
    pthread_mutex_unlock(&s->lock);
}

pid_t darwin_session_wait_host(int guest) {
    if (guest <= 0) return (pid_t)guest;
    DarwinSession *s = darwin_session;
    for (unsigned i = 0; i < s->core.workers; ++i)
        if (s->header.process[i].pid == (unsigned)guest && s->header.process[i].parent == darwin_session_pid())
            return s->hosts[i];
    return 0;
}

int darwin_session_wait_guest(pid_t host) {
    DarwinSession *s = darwin_session;
    pthread_mutex_lock(&s->lock);
    int result = host;
    for (unsigned i = 0; i < s->core.workers; ++i) {
        if (s->hosts[i] != host) continue;
        result = (int)s->header.process[i].pid;
        s->hosts[i] = 0;
        break;
    }
    pthread_mutex_unlock(&s->lock);
    return result;
}

int darwin_session_add_thread(unsigned *slot, unsigned *tid) {
    DarwinSession *s = darwin_session;
    pthread_mutex_lock(&s->lock);
    unsigned i = 1;
    while (i < DARWIN_SESSION_THREADS && s->slots[worker][i].tid) ++i;
    int error = 0;
    if (i == DARWIN_SESSION_THREADS || s->next_tid >= KERNEL_FUTEX_TID_MASK) error = -EAGAIN;
    else if (s->saving) error = session_checkpoint_add_thread(&s->core);
    if (!error) {
        *slot = i;
        *tid = s->slots[worker][i].tid = ++s->next_tid;
        ++s->live[worker];
    }
    pthread_mutex_unlock(&s->lock);
    return error;
}

void darwin_session_exit_thread(unsigned slot) {
    DarwinSession *s = darwin_session;
    pthread_mutex_lock(&s->lock);
    s->slots[worker][slot] = (ThreadSlot){0};
    --s->live[worker];
    session_checkpoint_exit(&s->core, 1);
    if (s->core.phase == SESSION_ABORTED) atomic_store(&s->freeze, 0);
    notify(s);
    pthread_mutex_unlock(&s->lock);
}

uint64_t darwin_session_file_id(void) {
    DarwinSession *s = darwin_session;
    pthread_mutex_lock(&s->lock);
    uint64_t id = s->next_description++;
    pthread_mutex_unlock(&s->lock);
    return id;
}

static int describe_fd(int fd, uint64_t *dev, uint64_t *ino) {
    struct stat st;
    if (fstat(fd, &st)) return errno;
    *dev = (uint64_t)st.st_dev;
    *ino = (uint64_t)st.st_ino;
    return 0;
}

static int source_index(unsigned kind, uint64_t dev, uint64_t ino, uint64_t description, int *end) {
    DarwinSession *s = darwin_session;
    for (unsigned i = 0; i < s->sources; ++i) {
        const Source *o = &s->source[i];
        if (o->kind != kind) continue;
        if (kind == OBJECT_FILE || kind == OBJECT_DESKTOP_STREAM || kind == OBJECT_EVENT_COUNTER) {
            if (o->description == description) return (int)i;
        } else {
            for (int j = 0; j < (kind == OBJECT_PIPE ? 2 : 1); ++j)
                if (o->dev[j] == dev && o->ino[j] == ino) {
                    if (end) *end = j;
                    return (int)i;
                }
        }
    }
    return -1;
}

static int add_source(Source source) {
    DarwinSession *s = darwin_session;
    if (s->sources == DARWIN_SESSION_OBJECTS) return -ENOSPC;
    s->source[s->sources] = source;
    return (int)s->sources++;
}

int darwin_session_make_pipe(int fd[2], int nonblock) {
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fd)) return errno;
    if (shutdown(fd[0], SHUT_WR) || fcntl(fd[1], F_SETNOSIGPIPE, 1) ||
        fcntl(fd[0], F_SETFD, FD_CLOEXEC) || fcntl(fd[1], F_SETFD, FD_CLOEXEC) ||
        (nonblock && (fcntl(fd[0], F_SETFL, O_NONBLOCK) || fcntl(fd[1], F_SETFL, O_NONBLOCK)))) {
        int error = errno;
        close(fd[0]);
        close(fd[1]);
        return error;
    }
    return 0;
}

int darwin_session_track_pipe(const int fd[2]) {
    Source o = {.kind = OBJECT_PIPE};
    for (int i = 0; i < 2; ++i) {
        int error = describe_fd(fd[i], &o.dev[i], &o.ino[i]);
        if (error) return error;
    }
    DarwinSession *s = darwin_session;
    pthread_mutex_lock(&s->lock);
    int index = add_source(o);
    pthread_mutex_unlock(&s->lock);
    return index < 0 ? -index : 0;
}

int darwin_session_track_memory(int fd) {
    if (!darwin_session_saving()) return 0;
    Source o = {.kind = OBJECT_MEMORY};
    int error = describe_fd(fd, &o.dev[0], &o.ino[0]);
    if (error) return error;
    DarwinSession *s = darwin_session;
    pthread_mutex_lock(&s->lock);
    int index = source_index(OBJECT_MEMORY, o.dev[0], o.ino[0], 0, NULL);
    if (index < 0) index = add_source(o);
    if (index >= 0 && memory_fds[index] < 0) {
        int copy = fcntl(fd, F_DUPFD_CLOEXEC, 32);
        if (copy < 0) error = errno;
        else memory_fds[index] = copy;
    } else if (index < 0) error = -index;
    pthread_mutex_unlock(&s->lock);
    return error;
}

static int copy_range(int from, uint64_t from_offset, int to, uint64_t to_offset, uint64_t size) {
    unsigned char bytes[32768];
    while (size) {
        size_t amount = size < sizeof(bytes) ? (size_t)size : sizeof(bytes);
        int error = file_io(from, bytes, amount, from_offset, 0);
        if (!error) error = file_io(to, bytes, amount, to_offset, 1);
        if (error) return error;
        size -= amount;
        from_offset += amount;
        to_offset += amount;
    }
    return 0;
}

static int capture_memory(int index, int fd) {
    DarwinSession *s = darwin_session;
    SessionObject *o = &s->header.object[index];
    if (o->kind) return 0;
    struct stat st;
    if (fstat(fd, &st)) return errno;
    if (st.st_size <= 0 || (uint64_t)st.st_size > MAX_MEMORY) return ENOTSUP;
    uint64_t offset = s->cursor;
    int error = copy_range(fd, 0, image, offset, st.st_size);
    if (error) return error;
    s->cursor += st.st_size;
    *o = (SessionObject){.kind = OBJECT_MEMORY, .offset = offset, .length = (uint64_t)st.st_size};
    return 0;
}

static int capture_pipe(SessionObject *o, int fd, int end) {
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0) return errno;
    o->kind = OBJECT_PIPE;
    o->used |= 1u << end;
    o->flags |= (flags & O_NONBLOCK ? 1u : 0u) << end;
    if (end || o->length) return 0;
    int available;
    if (ioctl(fd, FIONREAD, &available)) return errno;
    if (available < 0 || available > MAX_PIPE) return ENOTSUP;
    if (!available) return 0;
    void *bytes = malloc((size_t)available);
    if (!bytes) return ENOMEM;
    ssize_t n = recv(fd, bytes, (size_t)available, MSG_PEEK | MSG_DONTWAIT);
    int error = n != available ? (n < 0 ? errno : EIO) : append(bytes, (size_t)n, &o->offset);
    if (!error) o->length = (uint64_t)n;
    free(bytes);
    return error;
}

static int save_fd(const GuestFileDescription *file, int slot, unsigned flags, DarwinSessionFd *out) {
    const GuestFdResource *r = guest_file_resource(file);
    DarwinSession *s = darwin_session;
    int fd = (int)r->handle;
    uint64_t id = guest_file_id(file);
    if (r->ops || !id) return ENOTSUP;
    *out = (DarwinSessionFd){.id = id, .slot = (unsigned)slot, .flags = flags};
    if (darwin_event_resource(*r)) {
        int index = source_index(OBJECT_EVENT_COUNTER, 0, 0, id, NULL);
        if (index < 0) {
            SessionObject entry = {.kind = OBJECT_EVENT_COUNTER, .counter_owner = darwin_session_pid(),
                                   .counter_description = id};
            int error = darwin_event_counter_save(*r, &entry.counter_value, &entry.flags);
            if (error) return error;
            index = add_source((Source){.kind = OBJECT_EVENT_COUNTER, .description = id});
            if (index < 0) return -index;
            if (s->header.version < SESSION_VERSION_OBJECTS) s->header.version = SESSION_VERSION_OBJECTS;
            s->header.object[index] = entry;
        }
        if (s->header.object[index].counter_owner != darwin_session_pid()) return ENOTSUP;
        out->object = (unsigned)index;
        return 0;
    }
    if (guest_socket_resource(*r)) {
        if (desktop_broker < 0 || !guest_socket_is_local(*r) || guest_socket_passcred(*r)) return ENOTSUP;
        int index = source_index(OBJECT_DESKTOP_STREAM, 0, 0, id, NULL);
        if (index < 0) {
            int unused;
            if (rootfs_checkpoint_desktop_stream(desktop_broker, image, id, (int)guest_socket_handle(*r), &unused)) return errno;
            index = add_source((Source){.kind = OBJECT_DESKTOP_STREAM, .description = id});
            if (index < 0) return -index;
            if (s->header.version < SESSION_VERSION_OBJECTS) s->header.version = SESSION_VERSION_OBJECTS;
            s->header.object[index] = (SessionObject){.kind = OBJECT_DESKTOP_STREAM, .stream_description = id};
        }
        int status = guest_socket_fcntl(*r, 3, 0); // Linux F_GETFL
        if (status < 0) return EINVAL;
        out->object = (unsigned)index;
        out->status = (unsigned)status & GUEST_EVENT_NONBLOCK;
        return 0;
    }
    if (id <= 3 && fd == (int)id - 1 && r->kind == GUEST_FILE_STREAM) {
        int status = fcntl(fd, F_GETFL);
        if (status < 0) return errno;
        out->object = UINT32_MAX;
        out->end = (unsigned)fd;
        out->status = (unsigned)status & O_NONBLOCK;
        return 0;
    }
    uint64_t dev, ino;
    int error = describe_fd(fd, &dev, &ino), end = 0;
    if (error) return error;
    int index = source_index(OBJECT_PIPE, dev, ino, 0, &end);
    if (index < 0) index = source_index(OBJECT_MEMORY, dev, ino, 0, NULL);
    if (index < 0) index = source_index(OBJECT_FILE, dev, ino, id, NULL);
    if (index < 0) {
        struct stat st;
        int status = fcntl(fd, F_GETFL);
        if (status < 0 || fstat(fd, &st)) return errno;
        if (!S_ISREG(st.st_mode) || (status & O_ACCMODE) != O_RDONLY) return ENOTSUP;
        off_t offset = lseek(fd, 0, SEEK_CUR);
        if (offset < 0) return errno;
        SessionObject entry = {.kind = OBJECT_FILE, .device = dev, .inode = ino, .file_offset = (uint64_t)offset,
                               .timestamp = (uint64_t)st.st_mtimespec.tv_sec * 1000000000 + st.st_mtimespec.tv_nsec,
                               .flags = (unsigned)status & O_NONBLOCK};
        error = darwin_guest_session_file_path(r, entry.path, sizeof(entry.path));
        if (error) return error;
        index = add_source((Source){.kind = OBJECT_FILE, .description = id});
        if (index < 0) return -index;
        s->header.object[index] = entry;
    }
    out->object = (unsigned)index;
    out->end = (unsigned)end;
    SessionObject *o = &s->header.object[index];
    switch (s->source[index].kind) {
    case OBJECT_PIPE: return capture_pipe(o, fd, end);
    case OBJECT_MEMORY: return capture_memory(index, fd);
    case OBJECT_FILE: return 0;
    }
    return ENOTSUP;
}

static int save_region(int fd, const GuestMemory *memory, GuestRegion r, DarwinSessionRegion *out) {
    *out = (DarwinSessionRegion){.start = r.start.value, .size = r.size, .permissions = r.permissions,
                                 .flags = r.flags, .object = UINT32_MAX};
    if (r.flags & GUEST_MAP_SHARED) {
        int index = source_index(OBJECT_MEMORY, r.backing.device, r.backing.inode, 0, NULL);
        if (index < 0 || memory_fds[index] < 0) return ENOTSUP;
        int error = capture_memory(index, memory_fds[index]);
        if (!error) {
            out->object = (unsigned)index;
            out->offset = r.offset;
        }
        return error;
    }
    if (r.flags & ~(GUEST_MAP_ANONYMOUS | GUEST_MAP_FILE)) return ENOTSUP;
    void *address = guest_memory_data(memory, r.start.value);
    int prot = (r.permissions & (GUEST_READ | GUEST_EXEC) ? PROT_READ : 0) |
               (r.permissions & GUEST_WRITE ? PROT_WRITE : 0);
    if (!(prot & PROT_READ) && mprotect(address, r.size, prot | PROT_READ)) return errno;
    darwin_session->cursor = page_align(darwin_session->cursor);
    out->offset = darwin_session->cursor;
    size_t copied;
    int error = file_io_counted(fd, address, r.size, out->offset, 1, &copied);
    if (error == EFAULT && r.flags == GUEST_MAP_FILE && copied < r.size && !(copied & (SESSION_PAGE - 1))) {
        // The ELF loader may reserve more pages than the private file backs.
        // Keep the faulting suffix only when every page in it is unreadable.
        size_t page = copied;
        for (; page < r.size; page += SESSION_PAGE) {
            int unreadable = file_io(fd, (char *)address + page, SESSION_PAGE, out->offset + page, 1);
            if (!unreadable && page == copied) copied += SESSION_PAGE;
            else if (unreadable != EFAULT) break;
        }
        if (page == r.size) {
            if (copied < r.size) {
                out->file_prefix_pages_plus_one = (uint32_t)(copied / SESSION_PAGE + 1);
                if (darwin_session->header.version < SESSION_VERSION_OBJECTS)
                    darwin_session->header.version = SESSION_VERSION_OBJECTS;
            }
            error = 0;
        }
    }
    if (!(prot & PROT_READ) && mprotect(address, r.size, prot) && !error) error = errno;
    if (!error) darwin_session->cursor += copied;
    return error;
}

static int restore_objects(int broker) {
    const SessionHeader *h = &darwin_session->header;
    for (unsigned i = 0; i < h->objects; ++i) {
        const SessionObject *o = &h->object[i];
        Target *t = &target[i];
        if (!o->kind || o->kind == OBJECT_EVENT_COUNTER) continue;
        int error = 0;
        if (o->kind == OBJECT_PIPE) {
            error = darwin_session_make_pipe(t->fd, 0);
            if (!error && o->length) {
                void *bytes = malloc((size_t)o->length);
                if (!bytes) return ENOMEM;
                error = file_io(image, bytes, (size_t)o->length, o->offset, 0);
                if (!error && send(t->fd[1], bytes, (size_t)o->length, MSG_DONTWAIT | MSG_NOSIGNAL) != (ssize_t)o->length)
                    error = EIO;
                free(bytes);
            }
            for (int end = 0; !error && end < 2; ++end) {
                if (!(o->used & (1u << end))) {
                    close(t->fd[end]);
                    t->fd[end] = -1;
                } else if ((o->flags & (1u << end)) && fcntl(t->fd[end], F_SETFL, O_NONBLOCK)) error = errno;
            }
        } else if (o->kind == OBJECT_MEMORY) {
            t->fd[0] = rootfs_request_memfd(broker);
            if (t->fd[0] < 0 || ftruncate(t->fd[0], (off_t)o->length)) error = errno;
            if (!error) error = copy_range(image, o->offset, t->fd[0], 0, o->length);
        } else if (o->kind == OBJECT_DESKTOP_STREAM) {
            if (desktop_broker < 0) return ESTALE;
            if (rootfs_checkpoint_desktop_stream(desktop_broker, image, o->stream_description, -1, &t->fd[0])) error = errno;
        } else {
            t->fd[0] = rootfs_request_open(broker, o->path);
            struct stat st;
            if (t->fd[0] < 0 || fstat(t->fd[0], &st)) error = errno;
            else if (!S_ISREG(st.st_mode) || (uint64_t)st.st_dev != o->device || st.st_ino != o->inode ||
                     (uint64_t)st.st_mtimespec.tv_sec * 1000000000 + st.st_mtimespec.tv_nsec != o->timestamp) error = ESTALE;
            else if (lseek(t->fd[0], (off_t)o->file_offset, SEEK_SET) < 0 || fcntl(t->fd[0], F_SETFL, o->flags)) error = errno;
        }
        for (int end = 0; !error && end < 2; ++end)
            if (t->fd[end] >= 0) error = describe_fd(t->fd[end], &t->dev[end], &t->ino[end]);
        if (error) return error;
    }
    return 0;
}

int darwin_session_is_pipe(GuestFdResource resource, int *end) {
    if (!darwin_session || resource.kind != GUEST_FILE_STREAM || resource.ops) return 0;
    uint64_t dev, ino;
    if (describe_fd((int)resource.handle, &dev, &ino)) return 0;
    DarwinSession *s = darwin_session;
    if (s->saving) {
        pthread_mutex_lock(&s->lock);
        int index = source_index(OBJECT_PIPE, dev, ino, 0, end);
        pthread_mutex_unlock(&s->lock);
        return index >= 0;
    }
    for (unsigned i = 0; i < s->header.objects; ++i) {
        if (s->header.object[i].kind != OBJECT_PIPE) continue;
        for (int j = 0; j < 2; ++j) if (target[i].dev[j] == dev && target[i].ino[j] == ino) {
            *end = j;
            return 1;
        }
    }
    return 0;
}

static ThreadSlot *current_slot(void) {
    return &darwin_session->slots[worker][darwin_session_thread_slot];
}

static int futex_key(const GuestMemory *memory, uint64_t address, int private_key, uint64_t *key, uint64_t *position) {
    if (!private_key) {
        for (size_t i = 0; i < memory->region_count; ++i) {
            GuestRegion r = memory->regions[i];
            if (address < r.start.value || address - r.start.value >= r.size || !(r.flags & GUEST_MAP_SHARED)) continue;
            DarwinSession *s = darwin_session;
            int object = -1;
            if (s->saving) object = source_index(OBJECT_MEMORY, r.backing.device, r.backing.inode, 0, NULL);
            else for (unsigned j = 0; j < s->header.objects; ++j) {
                if (s->header.object[j].kind == OBJECT_MEMORY &&
                    r.backing.device == target[j].dev[0] && r.backing.inode == target[j].ino[0]) {
                    object = (int)j;
                    break;
                }
            }
            if (object < 0) return ENOTSUP;
            *key = (uint64_t)object + 1;
            *position = r.offset + address - r.start.value;
            return 0;
        }
    }
    *key = UINT64_C(1) << 63 | worker;
    *position = address;
    return 0;
}

static int track_wait(const DarwinSessionWait *wait, const GuestMemory *memory) {
    ThreadSlot *slot = current_slot();
    if (wait->kind == DARWIN_WAIT_FUTEX) {
        int error = futex_key(memory, wait->address, wait->flags & DARWIN_WAIT_PRIVATE, &slot->key, &slot->position);
        if (error) return error;
    }
    slot->thread.wait = *wait;
    return 0;
}

DarwinSessionWait darwin_session_wait_record(void) { return current_slot()->thread.wait; }

static int64_t clock_ns(int real) {
    struct timespec ts;
    if (clock_gettime(real ? CLOCK_REALTIME : CLOCK_UPTIME_RAW, &ts)) return -1;
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static int wait_on_futex(const KernelBlockHooks *hooks) {
    DarwinSession *s = darwin_session;
    DarwinSessionWait *w = &current_slot()->thread.wait;
    int result = 0;
    while (!w->complete) {
        if (darwin_session_freezing()) { result = DARWIN_SESSION_FROZEN; break; }
        int64_t delay = 20000000;
        if (w->flags & DARWIN_WAIT_TIMED) {
            int64_t now = clock_ns(w->flags & DARWIN_WAIT_REALTIME);
            if (now < 0) { result = -EIO; break; }
            if ((uint64_t)now >= w->deadline) { result = -LINUX_ETIMEDOUT; break; }
            if (w->deadline - (uint64_t)now < (uint64_t)delay) delay = (int64_t)(w->deadline - (uint64_t)now);
        }
        struct timespec step = {.tv_nsec = (long)delay};
        hooks->unlock_before_sleep(hooks->ctx);
        int error = pthread_cond_timedwait_relative_np(&s->changed, &s->lock, &step);
        pthread_mutex_unlock(&s->lock);
        hooks->lock_after_sleep(hooks->ctx);
        pthread_mutex_lock(&s->lock);
        if (error && error != ETIMEDOUT) { result = -darwin_linux_errno(error); break; }
    }
    if (result != DARWIN_SESSION_FROZEN) *w = (DarwinSessionWait){0};
    return result;
}

static int wake_futex(uint64_t key, uint64_t position, int count, uint32_t mask) {
    DarwinSession *s = darwin_session;
    int woken = 0;
    for (unsigned i = 0; i < s->core.workers && woken < count; ++i) {
        for (unsigned j = 0; j < DARWIN_SESSION_THREADS && woken < count; ++j) {
            ThreadSlot *slot = &s->slots[i][j];
            DarwinSessionWait *w = &slot->thread.wait;
            if (w->kind != DARWIN_WAIT_FUTEX || w->complete || !(w->mask & mask) ||
                slot->key != key || slot->position != position) continue;
            w->complete = 1;
            ++woken;
        }
    }
    return woken;
}

static int requeue_futex(uint64_t key, uint64_t position, uint64_t destination, int count) {
    DarwinSession *s = darwin_session;
    int moved = 0;
    if (position == destination) return 0;
    for (unsigned i = 0; i < DARWIN_SESSION_THREADS && moved < count; ++i) {
        ThreadSlot *slot = &s->slots[worker][i];
        DarwinSessionWait *wait = &slot->thread.wait;
        if (wait->kind != DARWIN_WAIT_FUTEX || wait->complete || slot->key != key || slot->position != position) continue;
        wait->address = slot->position = destination;
        ++moved;
    }
    return moved;
}

int64_t darwin_session_futex_io(const GuestMemory *memory, const uint64_t args[6], const KernelBlockHooks *hooks) {
    unsigned op = (unsigned)args[1], cmd = op & 127;
    int requeue = cmd == KERNEL_FUTEX_REQUEUE || cmd == KERNEL_FUTEX_CMP_REQUEUE;
    int wakes = cmd == FUTEX_WAKE || cmd == FUTEX_WAKE_BITSET || cmd == KERNEL_FUTEX_WAKE_OP || requeue;
    if (!wakes && cmd != FUTEX_WAIT && cmd != FUTEX_WAIT_BITSET) return -LINUX_ENOSYS;
    if (op & ~511u || ((op & 256u) && cmd != FUTEX_WAIT_BITSET)) return -LINUX_ENOSYS;
    unsigned mask = cmd == FUTEX_WAIT_BITSET || cmd == FUTEX_WAKE_BITSET ? (unsigned)args[5] : UINT32_MAX;
    if (!mask || args[0] & 3u) return -EINVAL;
    if (guest_memory_access_prefix(memory, (GuestAddress){args[0]}, sizeof(uint32_t), GUEST_READ) != sizeof(uint32_t))
        return -EFAULT;
    int count = (int)(uint32_t)args[2], second_count = 0;
    if (wakes && count < 0) return -LINUX_EINVAL;
    if (cmd == KERNEL_FUTEX_WAKE_OP || requeue) {
        second_count = (int)(uint32_t)args[3];
        if ((args[4] & 3u) || second_count < 0) return -LINUX_EINVAL;
        unsigned access = GUEST_READ | (requeue ? 0 : GUEST_WRITE);
        if (guest_memory_access_prefix(memory, (GuestAddress){args[4]}, sizeof(uint32_t), access) != sizeof(uint32_t))
            return -LINUX_EFAULT;
    }
    DarwinSession *s = darwin_session;
    DarwinSessionWait wait = {.kind = DARWIN_WAIT_FUTEX, .address = args[0], .mask = mask,
        .flags = (op & 128 ? DARWIN_WAIT_PRIVATE : 0) | (op & 256 ? DARWIN_WAIT_REALTIME : 0)};
    if ((cmd == FUTEX_WAIT || cmd == FUTEX_WAIT_BITSET) && args[3]) {
        if (guest_memory_access_prefix(memory, (GuestAddress){args[3]}, sizeof(int64_t[2]), GUEST_READ) != sizeof(int64_t[2]))
            return -EFAULT;
        int64_t time[2];
        memcpy(time, guest_memory_data(memory, args[3]), sizeof(time));
        if (time[0] < 0 || time[0] > INT64_MAX / 1000000000 - 1 || time[1] < 0 || time[1] >= 1000000000)
            return -EINVAL;
        uint64_t end = (uint64_t)time[0] * 1000000000 + (uint64_t)time[1];
        int64_t now = cmd == FUTEX_WAIT ? clock_ns(0) : 0;
        if (now < 0) return -EIO;
        wait.deadline = end + (uint64_t)now;
        wait.flags |= DARWIN_WAIT_TIMED;
    }
    pthread_mutex_lock(&s->lock);
    int result;
    if (wakes) {
        uint64_t key, position;
        result = -futex_key(memory, wait.address, wait.flags & DARWIN_WAIT_PRIVATE, &key, &position);
        uint64_t second_key, second_position;
        int comparison = 0;
        if (!result && (cmd == KERNEL_FUTEX_WAKE_OP || requeue)) {
            result = -futex_key(memory, args[4], wait.flags & DARWIN_WAIT_PRIVATE, &second_key, &second_position);
            if (!result && cmd == KERNEL_FUTEX_WAKE_OP)
                result = kernel_futex_apply_wake_op(guest_memory_data(memory, args[4]), (uint32_t)args[5], &comparison);
            if (!result && requeue && (!(key >> 63) || key != second_key)) result = -LINUX_ENOTSUP;
            if (!result && cmd == KERNEL_FUTEX_CMP_REQUEUE &&
                __atomic_load_n((uint32_t *)guest_memory_data(memory, args[0]), __ATOMIC_SEQ_CST) != (uint32_t)args[5])
                result = -LINUX_EAGAIN;
        }
        if (!result) {
            result = wake_futex(key, position, count, mask);
            if (comparison) result += wake_futex(second_key, second_position, second_count, mask);
            if (result) notify(s);
            if (requeue) result += requeue_futex(key, position, second_position, second_count);
        }
    } else if (__atomic_load_n((uint32_t *)guest_memory_data(memory, args[0]), __ATOMIC_ACQUIRE) != (uint32_t)args[2]) {
        result = -LINUX_EAGAIN;
    } else {
        result = -darwin_linux_errno(track_wait(&wait, memory));
        if (!result) result = wait_on_futex(hooks);
    }
    pthread_mutex_unlock(&s->lock);
    return result;
}

int64_t darwin_session_pipe_io(int fd, void *buffer, size_t size, int writing, uint64_t address, uint64_t description,
                              const KernelBlockHooks *hooks) {
    if (!size) return 0;
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0) return -darwin_linux_errno(errno);
    DarwinSession *s = darwin_session;
    for (;;) {
        if (!writing && darwin_session_freezing()) {
            pthread_mutex_lock(&s->lock);
            current_slot()->thread.wait = (DarwinSessionWait){
                .address = address, .length = size, .description = description, .kind = DARWIN_WAIT_PIPE};
            pthread_mutex_unlock(&s->lock);
            return DARWIN_SESSION_FROZEN;
        }
        ssize_t n = writing ? send(fd, buffer, size, MSG_DONTWAIT | MSG_NOSIGNAL) :
                              recv(fd, buffer, size, MSG_DONTWAIT);
        if (n >= 0) return n;
        if (errno == EINTR) continue;
        if (errno != EAGAIN || flags & O_NONBLOCK) return -darwin_linux_errno(errno);
        struct pollfd p = {.fd = fd, .events = writing ? POLLOUT : POLLIN};
        hooks->unlock_before_sleep(hooks->ctx);
        (void)poll(&p, 1, 20);
        hooks->lock_after_sleep(hooks->ctx);
    }
}

int64_t darwin_session_resume_wait(const GuestMemory *memory, const DarwinSessionWait *w, const KernelBlockHooks *hooks) {
    if (w->kind == DARWIN_WAIT_FUTEX) {
        DarwinSession *s = darwin_session;
        pthread_mutex_lock(&s->lock);
        int result = wait_on_futex(hooks);
        pthread_mutex_unlock(&s->lock);
        return result;
    }
    const GuestFileDescription *file = darwin_guest_session_description(w->description);
    if (!file || guest_memory_access_prefix(memory, (GuestAddress){w->address}, w->length, GUEST_WRITE) != w->length)
        return -EFAULT;
    const GuestFdResource *r = guest_file_resource(file);
    return darwin_session_pipe_io((int)r->handle, guest_memory_data(memory, w->address), w->length,
                                  0, w->address, w->description, hooks);
}

static int save_worker(const GuestMemory *memory, const DarwinCheckpointState *state, const GuestFdTable *files) {
    DarwinSession *s = darwin_session;
    DarwinSessionProcess *p = &s->header.process[worker];
    DarwinSessionThread thread[DARWIN_SESSION_THREADS];
    unsigned threads = 0, fds = 0;
    if (!memory->region_count || memory->region_count > 65536) return ENOTSUP;
    for (unsigned i = 0; i < DARWIN_SESSION_THREADS; ++i)
        if (s->slots[worker][i].tid) thread[threads++] = s->slots[worker][i].thread;
    for (int i = 0; i < GUEST_FD_LIMIT; ++i) if (guest_fd_file(files, i)) ++fds;
    SessionProcess process = {.state = *state, .regions = (unsigned)memory->region_count, .fds = fds,
                              .fd_limit = (unsigned)files->soft_limit};
    uint64_t first = s->cursor;
    uint64_t regions_at = first + sizeof(process) + threads * sizeof(thread[0]);
    uint64_t fds_at = regions_at + memory->region_count * sizeof(DarwinSessionRegion);
    s->cursor = fds_at + fds * sizeof(DarwinSessionFd);
    int error = save_region(image, memory, memory->stack, &process.stack);
    for (size_t i = 0; !error && i < memory->region_count; ++i) {
        DarwinSessionRegion region;
        error = save_region(image, memory, memory->regions[i], &region);
        if (error) dprintf(STDERR_FILENO, "elfrun: capture guest mapping %#llx+%#llx: %s\n",
                           (unsigned long long)region.start, (unsigned long long)region.size, strerror(error));
        if (!error) error = file_io(image, &region, sizeof(region), regions_at + i * sizeof(region), 1);
    }
    for (int i = 0; !error && i < GUEST_FD_LIMIT; ++i) {
        GuestFileDescription *file = guest_fd_file(files, i);
        if (!file) continue;
        DarwinSessionFd fd;
        error = save_fd(file, i, (unsigned)guest_fd_get_flags(files, i), &fd);
        if (error) {
            const GuestFdResource *resource = guest_file_resource(file);
            dprintf(STDERR_FILENO, "elfrun: capture guest FD %d (kind %u): %s\n", i, resource->kind, strerror(error));
        }
        if (!error) error = file_io(image, &fd, sizeof(fd), fds_at, 1);
        fds_at += sizeof(fd);
    }
    if (!error) error = file_io(image, &process, sizeof(process), first, 1);
    if (!error) error = file_io(image, thread, threads * sizeof(thread[0]), first + sizeof(process), 1);
    if (!error) {
        p->first = first;
        p->end = s->cursor;
        p->threads = threads;
        s->header.objects = s->sources;
    }
    return error;
}

int darwin_session_park(const DarwinSessionThread *record, const GuestMemory *memory, const DarwinCheckpointState *state,
                        const GuestFdTable *files, const KernelBlockHooks *hooks) {
    DarwinSession *s = darwin_session;
    pthread_mutex_lock(&s->lock);
    if (s->core.phase != SESSION_FREEZING) {
        pthread_mutex_unlock(&s->lock);
        return 0;
    }
    current_slot()->thread = *record;
    if (record->wait.kind == DARWIN_WAIT_TIMED_POLL) s->header.version = SESSION_VERSION;
    (void)session_checkpoint_park(&s->core);
    notify(s);
    hooks->unlock_before_sleep(hooks->ctx);
    while (s->core.phase == SESSION_FREEZING) pthread_cond_wait(&s->changed, &s->lock);
    if (!darwin_session_thread_slot && s->core.phase == SESSION_CAPTURING) {
        int error = save_worker(memory, state, files);
        if (error) dprintf(STDERR_FILENO, "elfrun: capture guest %u: %s\n", darwin_session_pid(), strerror(error));
        session_checkpoint_report(&s->core, -error);
        notify(s);
    }
    while (s->core.phase == SESSION_CAPTURING) pthread_cond_wait(&s->changed, &s->lock);
    int saved = s->core.phase == SESSION_COMMITTED;
    if (!saved && record->wait.kind == DARWIN_WAIT_TIMED_POLL) current_slot()->thread.wait = (DarwinSessionWait){0};
    pthread_mutex_unlock(&s->lock);
    if (saved) {
        if (!darwin_session_thread_slot) {
            while (waitpid(-1, NULL, 0) > 0 || errno == EINTR) {}
            _exit(0);
        }
        pthread_exit(NULL);
    }
    hooks->lock_after_sleep(hooks->ctx);
    return 0;
}

int darwin_session_restore_group(int broker) {
    restore_broker = broker;
    DarwinSession *s = darwin_session;
    int error = restore_objects(broker);
    if (error) return error;
    for (unsigned i = 1; i < s->header.workers; ++i) {
        if (s->header.process[i].parent != darwin_session_pid()) continue;
        pid_t host = fork();
        if (host < 0) return errno;
        if (!host) {
            worker = i;
            // Continue the same loop to spawn this process's descendants.
        } else {
            pthread_mutex_lock(&s->lock);
            s->hosts[i] = host;
            pthread_mutex_unlock(&s->lock);
        }
    }
    return 0;
}

static int open_fd(const DarwinSessionFd *fd, GuestFdResource *result) {
    const SessionHeader *h = &darwin_session->header;
    int native;
    unsigned kind;
    if (fd->object == UINT32_MAX) {
        if (fd->end > 2 || fd->id != fd->end + 1 || fd->status & ~O_NONBLOCK) return EINVAL;
        native = (int)fd->end;
        kind = OBJECT_PIPE;
        if (fcntl(native, F_SETFL, fd->status)) return errno;
    } else {
        if (fd->object >= h->objects || fd->end > 1 || fd->status) return EINVAL;
        kind = h->object[fd->object].kind;
        if (!kind || (kind != OBJECT_PIPE && fd->end)) return EINVAL;
        if (kind == OBJECT_EVENT_COUNTER) {
            const SessionObject *o = &h->object[fd->object];
            if (o->counter_owner != darwin_session_pid() || o->counter_description != fd->id) return EINVAL;
            int result_code = darwin_event_counter_restore(o->counter_value, o->flags, result);
            // Host allocation can fail before this process is allowed to run.
            return result_code == -LINUX_ENOMEM ? ENOMEM : result_code ? EIO : 0;
        }
        native = target[fd->object].fd[fd->end];
    }
    if (native < 0) return EINVAL;
    int copy = fcntl(native, F_DUPFD_CLOEXEC, 32);
    if (copy < 0) return errno;
    *result = kind == OBJECT_PIPE ? darwin_stream_file(copy) : darwin_native_file(copy);
    return 0;
}

static int restore_fds(GuestFdTable *table, uint64_t offset, unsigned count, unsigned limit) {
    if (limit > GUEST_FD_LIMIT) return EINVAL;
    // Std streams are represented by the worker's inherited host descriptors.
    for (int i = 0; i < GUEST_FD_LIMIT; ++i) {
        if (!guest_fd_file(table, i)) continue;
        if (i <= 2 && guest_file_resource(guest_fd_file(table, i))->handle == (uintptr_t)i) {
            // Keep the inherited stream alive while installing the saved table.
            int copy = fcntl(i, F_DUPFD_CLOEXEC, 32);
            if (copy < 0) return errno;
            guest_fd_close(table, i);
            if (dup2(copy, i) < 0) { int error = errno; close(copy); return error; }
            close(copy);
        } else guest_fd_close(table, i);
    }
    DarwinSessionFd saved[GUEST_FD_LIMIT];
    int error = file_io(image, saved, count * sizeof(saved[0]), offset, 0);
    unsigned stdio = 0;
    for (unsigned i = 0; !error && i < count; ++i) {
        DarwinSessionFd fd = saved[i];
        if (fd.slot >= GUEST_FD_LIMIT || fd.flags & ~GUEST_FD_CLOEXEC || fd.reserved || !fd.id || guest_fd_file(table, fd.slot))
            return EINVAL;
        if (fd.object == UINT32_MAX && fd.end <= 2) stdio |= 1u << fd.end;
        GuestFileDescription *alias = NULL;
        for (unsigned j = 0; j < i; ++j) if (saved[j].id == fd.id) {
            if (saved[j].object != fd.object || saved[j].end != fd.end || saved[j].status != fd.status) return EINVAL;
            alias = guest_fd_file(table, saved[j].slot);
            break;
        }
        if (alias) {
            int r = guest_fd_install_description(table, fd.slot, alias, fd.flags);
            if (r < 0) error = -r;
        } else if (fd.object < darwin_session->header.objects &&
                   darwin_session->header.object[fd.object].kind == OBJECT_DESKTOP_STREAM) {
            if (fd.end || fd.status & ~GUEST_EVENT_NONBLOCK ||
                darwin_session->header.object[fd.object].stream_description != fd.id) return EINVAL;
            int copy = fcntl(target[fd.object].fd[0], F_DUPFD_CLOEXEC, 32);
            if (copy < 0) return errno;
            int result = darwin_guest_session_import_socket(copy, (int)fd.slot, fd.flags, fd.status);
            if (result < 0) error = -result;
            else guest_file_set_id(guest_fd_file(table, fd.slot), fd.id);
        } else {
            GuestFdResource resource;
            error = open_fd(&fd, &resource);
            if (!error) {
                int r = guest_fd_install(table, fd.slot, resource, fd.flags);
                if (r < 0) error = -r;
                else guest_file_set_id(guest_fd_file(table, fd.slot), fd.id);
            }
        }
    }
    // Production diagnostics use the original host stderr descriptor.
    for (int i = 0; !error && i < 2; ++i) if (!(stdio & (1u << i))) close(i);
    if (!error) guest_fd_set_limit(table, (int)limit);
    return error;
}

static int restore_region(GuestMemory *memory, DarwinSessionRegion r, uint64_t first, uint64_t end, int eager, GuestRegion *out) {
    if (!r.size || r.size > MAX_MEMORY || (r.start | r.size) & (SESSION_PAGE - 1) ||
        r.permissions & ~(GUEST_READ | GUEST_WRITE | GUEST_EXEC) ||
        r.flags & ~(GUEST_MAP_ANONYMOUS | GUEST_MAP_SHARED | GUEST_MAP_FILE) ||
        !mm_range_free(memory, r.start, r.size)) return EINVAL;
    const GuestMemoryView *view = memory->host_view;
    int low = view && r.start >= view->start && r.start < view->end && r.size <= view->end - r.start;
    if (!low && !darwin_checkpoint_contains(r.start, r.size)) return EINVAL;
    *out = (GuestRegion){.start = {r.start}, .size = r.size, .permissions = r.permissions, .flags = r.flags};
    int prot = (r.permissions & (GUEST_READ | GUEST_EXEC) ? PROT_READ : 0) |
               (r.permissions & GUEST_WRITE ? PROT_WRITE : 0);
    if (r.object == UINT32_MAX) {
        uint64_t valid = r.size;
        if (r.file_prefix_pages_plus_one) {
            valid = (uint64_t)(r.file_prefix_pages_plus_one - 1) * SESSION_PAGE;
            if (darwin_session->header.version < SESSION_VERSION_OBJECTS || low ||
                r.flags != GUEST_MAP_FILE || valid >= r.size) return EINVAL;
        }
        if (r.flags & GUEST_MAP_SHARED || r.offset < first || r.offset > end ||
            valid > end - r.offset || r.offset & (SESSION_PAGE - 1)) return EINVAL;
        GuestRegion prefix = *out;
        prefix.size = valid;
        int error = valid ? darwin_checkpoint_map_session(image, guest_memory_data(memory, r.start), prefix,
                                                         r.offset, !low, eager) : 0;
        if (error || valid == r.size) return error;
        int empty = rootfs_request_memfd(restore_broker);
        if (empty < 0) return errno;
        void *tail = guest_memory_data(memory, r.start + valid);
        if (mmap(tail, r.size - valid, prot, MAP_FIXED | MAP_PRIVATE, empty, 0) == MAP_FAILED) error = errno;
        close(empty);
        if (!error) darwin_checkpoint_extend(r.start + r.size);
        return error;
    }
    if (low || r.file_prefix_pages_plus_one || r.flags != (GUEST_MAP_FILE | GUEST_MAP_SHARED) ||
        r.object >= darwin_session->header.objects ||
        r.offset & (SESSION_PAGE - 1)) return EINVAL;
    const SessionObject *o = &darwin_session->header.object[r.object];
    const Target *t = &target[r.object];
    if (o->kind != OBJECT_MEMORY || r.offset >= o->length || r.size - SESSION_PAGE >= o->length - r.offset)
        return EINVAL;
    if (mmap((void *)(uintptr_t)r.start, r.size, prot, MAP_FIXED | MAP_SHARED, t->fd[0], (off_t)r.offset) == MAP_FAILED)
        return errno;
    out->backing = (GuestBacking){t->dev[0], t->ino[0]};
    out->offset = r.offset;
    darwin_checkpoint_extend(r.start + r.size);
    return 0;
}

int darwin_session_restore_worker(GuestMemory *memory, DarwinCheckpointState *state, GuestFdTable *files,
                                  DarwinSessionThread *thread, unsigned *count) {
    const SessionHeader *h = &darwin_session->header;
    const DarwinSessionProcess *p = &h->process[worker];
    uint64_t cursor = p->first;
    if (p->end - cursor < sizeof(SessionProcess) + p->threads * sizeof(*thread)) return EINVAL;
    SessionProcess disk;
    int error = file_io(image, &disk, sizeof(disk), cursor, 0);
    if (error) return error;
    cursor += sizeof(disk);
    if (!disk.regions || disk.regions > 65536 || disk.fds > GUEST_FD_LIMIT || disk.reserved ||
        disk.state.cmdline_len > sizeof(disk.state.cmdline) ||
        !memchr(disk.state.exe_path, 0, sizeof(disk.state.exe_path)) || disk.state.umask > 0777) return EINVAL;
    const GuestMemoryView *view = memory->host_view;
    if (!disk.state.image_size || disk.state.image_size > UINT64_MAX - disk.state.image_base ||
        disk.state.brk != disk.state.image_base + disk.state.image_size) return EINVAL;
    if (view) {
        if (disk.state.image_base != view->start || disk.state.brk != view->end) return EINVAL;
    } else if (!darwin_checkpoint_contains(disk.state.image_base, disk.state.image_size)) return EINVAL;
    error = file_io(image, thread, p->threads * sizeof(*thread), cursor, 0);
    if (error) return error;
    cursor += p->threads * sizeof(*thread);
    uint64_t fds_at = cursor + (uint64_t)disk.regions * sizeof(DarwinSessionRegion);
    uint64_t data = fds_at + (uint64_t)disk.fds * sizeof(DarwinSessionFd);
    if (data > p->end) return EINVAL;
    mm_clear_regions(memory);
    memory->stack = (GuestRegion){0};
    int eager = getenv(WORKER_SESSION_EAGER_ENV) != NULL;
    error = -mm_reserve_regions(memory, disk.regions);
    if (!error && !eager) error = darwin_checkpoint_begin_session_pager(memory);
    if (!error) error = restore_region(memory, disk.stack, data, p->end, eager, &memory->stack);
    for (unsigned i = 0; !error && i < disk.regions; ++i) {
        DarwinSessionRegion r;
        GuestRegion region;
        error = file_io(image, &r, sizeof(r), cursor, 0);
        if (!error) error = restore_region(memory, r, data, p->end, eager, &region);
        if (!error) mm_add_region(memory, region);
        cursor += sizeof(r);
    }
    if (!error) error = restore_fds(files, fds_at, disk.fds, disk.fd_limit);
    for (unsigned i = 0; i < h->objects; ++i)
        for (int end = 0; end < 2; ++end) if (target[i].fd[end] >= 0) {
            close(target[i].fd[end]);
            target[i].fd[end] = -1;
        }
    if (error) return error;
    if (disk.state.vdso && guest_memory_prefix(memory, (GuestAddress){disk.state.vdso}, memory->page_size,
                                                GUEST_READ | GUEST_EXEC) != memory->page_size) return EINVAL;
    if (thread[0].tid != p->pid) return EINVAL;
    for (unsigned i = 0; i < p->threads; ++i) {
        const DarwinSessionThread *t = &thread[i];
        uint64_t sp = t->registers.sp, pc = t->registers.pc;
        if (t->tid <= 1 || t->tid > INT32_MAX || t->reserved || !sp || (sp & 15) || (pc & 3) ||
            t->registers.pstate & ~UINT64_C(0xf0000000) ||
            guest_memory_prefix(memory, (GuestAddress){sp - 1}, 1, GUEST_WRITE) != 1 ||
            guest_memory_prefix(memory, (GuestAddress){pc}, 4, GUEST_EXEC) != 4 ||
            (t->clear_tid && ((t->clear_tid & 3) ||
             guest_memory_prefix(memory, (GuestAddress){t->clear_tid}, 4, GUEST_WRITE) != 4)))
            return EINVAL;
        if (t->wait.kind == DARWIN_WAIT_TIMED_POLL) {
            const AArch64GuestRegisters *registers = &t->registers;
            uint32_t fds = (uint32_t)registers->x[1];
            size_t bytes = fds * sizeof(GuestPollFd);
            if (fds > GUEST_FD_LIMIT ||
                guest_memory_prefix(memory, (GuestAddress){registers->x[2]}, sizeof(int64_t[2]), GUEST_READ) !=
                    sizeof(int64_t[2]) ||
                (bytes && guest_memory_prefix(memory, (GuestAddress){registers->x[0]}, bytes, GUEST_READ) != bytes) ||
                (registers->x[3] && (registers->x[4] != sizeof(uint64_t) ||
                 guest_memory_prefix(memory, (GuestAddress){registers->x[3]}, sizeof(uint64_t), GUEST_READ) !=
                     sizeof(uint64_t)))) return EINVAL;
        }
        for (unsigned n = 0; n < i; ++n) if (thread[n].tid == t->tid) return EINVAL;
    }
    pthread_mutex_lock(&darwin_session->lock);
    darwin_session->live[worker] = p->threads;
    darwin_session->hosts[worker] = getpid();
    for (unsigned i = 0; i < p->threads; ++i) {
        darwin_session->slots[worker][i].tid = thread[i].tid;
        if (thread[i].tid <= KERNEL_FUTEX_TID_MASK && darwin_session->next_tid < thread[i].tid)
            darwin_session->next_tid = thread[i].tid;
    }
    pthread_mutex_unlock(&darwin_session->lock);
    *state = disk.state;
    *count = p->threads;
    return 0;
}

int darwin_session_restore_ready(const GuestMemory *memory, DarwinSessionWait *wait) {
    DarwinSession *s = darwin_session;
    int error = 0;
    if (wait->kind == DARWIN_WAIT_PIPE) {
        const GuestFileDescription *file = darwin_guest_session_description(wait->description);
        int end = 0;
        if (!file || !darwin_session_is_pipe(*guest_file_resource(file), &end) || end ||
            !wait->length || wait->length > INT32_MAX ||
            guest_memory_access_prefix(memory, (GuestAddress){wait->address}, wait->length, GUEST_WRITE) != wait->length)
            error = EINVAL;
    } else if (wait->kind == DARWIN_WAIT_FUTEX) {
        if (!wait->mask || wait->address & 3 || wait->complete > 1 ||
            wait->flags & ~(DARWIN_WAIT_PRIVATE | DARWIN_WAIT_TIMED | DARWIN_WAIT_REALTIME) ||
            guest_memory_access_prefix(memory, (GuestAddress){wait->address}, 4, GUEST_READ) != 4) error = EINVAL;
    } else if (wait->kind == DARWIN_WAIT_TIMED_POLL) {
        if (!wait->deadline || wait->address || wait->length || wait->description ||
            wait->flags || wait->mask || wait->complete) error = EINVAL;
    } else if (wait->kind) error = EINVAL;
    pthread_mutex_lock(&s->lock);
    if (!error && wait->kind != DARWIN_WAIT_TIMED_POLL) error = track_wait(wait, memory);
    session_checkpoint_report(&s->core, -error);
    if (error) {
        session_checkpoint_abort(&s->core, -error);
        notify(s);
    }
    pthread_mutex_unlock(&s->lock);
    return error;
}

int darwin_session_restore_barrier(void) {
    DarwinSession *s = darwin_session;
    pthread_mutex_lock(&s->lock);
    while (s->core.phase == SESSION_RESTORING) pthread_cond_wait(&s->changed, &s->lock);
    int error = s->core.phase == SESSION_COMMITTED ? 0 : -s->core.error;
    pthread_mutex_unlock(&s->lock);
    return error;
}

uint64_t darwin_session_arena(void) { return darwin_session->header.arena; }
