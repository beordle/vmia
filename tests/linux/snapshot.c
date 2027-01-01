// A guest program for the snapshot tests (run.sh): it is snapshotted while it runs, killed, and
// restored in another worker, where it must go on as if nothing had happened.
//
//   snapshot counter N      prints "ids PID TID", then "count I" every 20 ms for I < N, then
//                           "ids PID TID" again, "user UID GID", "gs kept" and "done"; the
//                           monotonic clock must never go back, a restore keeps the pid and the
//                           tid, and the GS base arch_prctl set before the count
//   snapshot lazy-readers   races the first reads of cold pages, then checks a real access fault
//   snapshot state GO_FILE  sets up a pipe holding bytes, an eventfd, a timerfd, an epoll
//                           instance and a thread blocked in read(), prints "ready", and waits
//                           for GO_FILE; then checks each of them and prints "PASSED". The
//                           thread prints "reader PID TID" before it blocks and after. It also
//                           has /etc/hostname open partway, and a listening loopback socket,
//                           which a restore closes: its port is free again. A shared
//                           anonymous mapping split into three regions and a hole in one
//                           granule keeps its bytes, its protections and the hole, and stays
//                           shared with a fork child ("shared kept", "shared after fork"); the
//                           main thread's robust list head stays ("robust list kept"); a
//                           signalfd reads the SIGUSR2 left pending ("signalfd 12"), and a
//                           directory open by its path is one still ("directory kept")
//   snapshot pipe-capacity GO_FILE SIZE  checks the capacity of both ends and the bytes queued
//                           before the snapshot. SIZE=0 keeps the host's initial capacity.
//   snapshot pipe-slots GO_FILE  checks occupied pipe slots, writer readiness, and queued bytes.
//   snapshot signal GO_FILE on an x86-64-v3 guest: sets YMM1, raises SIGUSR1, and in the handler
//                           writes new values for YMM1 into the frame, prints "in handler" and
//                           waits for GO_FILE; after the handler returns, YMM1 must hold them.
//                           A second signal's frame must still be v3's. Prints "PASSED"
//   snapshot names N        looks up before.test (fake-ip, run.sh's DNS rules) and prints
//                           "before ADDRESS", counts as counter N does, then looks up before.test
//                           and after.test and prints "again ADDRESS" and "after ADDRESS"; exits 0
//                           when before.test kept its address and after.test has another
//   snapshot mapped FILE    maps a page of FILE (created) MAP_SHARED, writes into it, and counts
//                           as counter 60 does: a snapshot must refuse the shared file mapping (a
//                           host file's), and the guest go on
//   snapshot shm GO_FILE    makes /dev/shm content: a directory, a file with bytes past a hole,
//                           a POSIX shared memory object mapped MAP_SHARED, and one unlinked while
//                           open and mapped; prints "ready" and waits for GO_FILE; then checks
//                           that each kept its bytes, mode and size, that the mappings are still
//                           the files' (a write through one is read through the descriptor), and
//                           prints "PASSED"
//   snapshot sysv GO_FILE   makes System V objects (runtime/refactor/28-sysv-ipc.md): a segment by
//                           key, attached, with bytes; one attached and removed (IPC_RMID); a
//                           semaphore set with values and a SEM_UNDO adjustment; a queue with two
//                           messages; prints "ready" and waits for GO_FILE; then checks that each
//                           kept its id, its key, its attaches and its contents, that the attach is
//                           still the segment's (a second attach sees a write through it), and
//                           prints "PASSED"
//   snapshot locks DIR GO_FILE  takes, on DIR/locked (a host file) and on a /dev/shm file (the
//                           instance's), a flock write lock through one open file, an OFD write
//                           lock on bytes 0-9 through another, and a POSIX read lock from byte 20
//                           on through a third; prints "ready" and waits for GO_FILE; then a
//                           child finds each lock held ("locks kept: DIR" and "locks kept: shm")
//                           and prints "PASSED"
//   snapshot peer-clock FILE  prints "ready", then waits for FILE to hold a time of CLOCK_MONOTONIC
//                           that another process of the instance wrote (clock-now): its own clock,
//                           read after, must not be behind it. Prints "peer clock kept" or "peer
//                           clock ahead by N ns". One instance has one monotonic clock: a process
//                           that joined the restored instance by itself (`vmia exec`) reads it too.
//                           Then the same of a program it starts with posix_spawn ("spawned clock
//                           kept")
//   snapshot wall FILE      prints "ready", waits for FILE, and says in two processes, by the vDSO and by
//                           the call, whether the wall clock is as far from the monotonic one as before
//   snapshot clock-now FILE writes its CLOCK_MONOTONIC time to FILE (through FILE.new, renamed)
//   snapshot fork-later FORK_FILE GO_FILE  has no child, prints "ready" and waits for FORK_FILE;
//                           then forks a child that waits for GO_FILE and exits 7, and waits for
//                           it: prints "child 7" and "PASSED". run.sh makes FORK_FILE while a
//                           snapshot waits before the freeze (`--debug snapshot-hold`)
//   snapshot kept-twice GO     two processes' memory (compressible, not so, read-only, inaccessible,
//                           a memfd's, shared and private) kept through two snapshots, at "ready" and at "split" (GO: @MS, the
//                           time each waits, or a file, GO.1 and GO.2): "memory kept"
//   snapshot protnone GO_FILE  writes bytes into memory that then allows nothing: a mapping written
//                           and mprotect'ed PROT_NONE, and part of a 1 GiB PROT_NONE reservation
//                           made readable and writable, written, and made PROT_NONE again; prints
//                           "ready" and waits for GO_FILE (@MS: for MS milliseconds of the
//                           monotonic clock, which a restore goes on with: what tests/wasm's
//                           snapshot_ready.mjs gives); then makes both readable and finds the
//                           bytes kept ("protnone kept", "reservation kept"), the reservation's
//                           other pages zero ("reservation zero"), and prints "PASSED"
//   snapshot exit-held      forks a child that ends at once with exit (SYS_exit, its only thread:
//                           not exit_group), and waits for it: prints "child 7" and "PASSED". Under
//                           `--debug snapshot-exit-hold` the child's worker holds it mid-exit
//                           (first thread gone, not yet a zombie) until a snapshot has listed it
//   snapshot limits GO_FILE forks a child that keeps the limits it started with, sets its own
//                           RLIMIT_NOFILE to 300/3000 (at most its hard limit) and RLIMIT_NPROC to
//                           77/777, prints "ready" and waits for GO_FILE, which holds the hard
//                           RLIMIT_NOFILE of the restore's caller (0: as high as before). Then each
//                           process's limits must be what it had, the hard RLIMIT_NOFILE at most
//                           that, the soft at most the hard, and descriptors given up to the soft
//                           one: prints "limits own ok", "limits inherited ok" and "PASSED"
//   snapshot limits-prlimit GO_FILE  forks a child that sleeps 3 s in one nanosleep; prlimit sets
//                           its RLIMIT_NOFILE to 64 and its hard one, and prints "ready" before the
//                           child makes another call. Then, once GO_FILE (as for limits) is there,
//                           the child's limit must be 64, the hard one at most GO_FILE's, and its
//                           last descriptor 63: prints "limits prlimit ok" and "PASSED"
//   snapshot limits-none GO_FILE  sets no limit: prints "ready", and once GO_FILE (as for limits)
//                           is there its RLIMIT_NOFILE must be what it started with, the hard one at
//                           most GO_FILE's: prints "limits none ok" and "PASSED"
//   snapshot limits-zero GO_FILE  forks two children that set RLIMIT_NOFILE to {0, 0} (as OpenSSH's
//                           preauth child does) and {0, 5}, and prints "ready" once both have.
//                           Once GO_FILE is there (what it holds is not read), the parent sends
//                           each child SIGUSR1; then each child's limits must be what it set, no
//                           descriptor is given (EMFILE), and the second's soft limit rises to 5
//                           and gives descriptor 4: prints "limits {0, 0} ok", "limits {0, 5} ok"
//                           and "PASSED"
//   snapshot listing DIR COUNT GO_FILE  reads COUNT entries of DIR, one getdents each, prints "ready"
//                           and waits for GO_FILE; then reads on to the end and compares what it
//                           read, before and after, with DIR's names: "listing kept" when it read
//                           each once (a directory part way through its listing in a snapshot
//                           goes on from where it was), else which it read how often
//
// Output goes straight to descriptor 1 (dprintf), so that no stdio buffer is in a snapshot.

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/auxv.h>
#include <sys/syscall.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <spawn.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

static int64_t monotonic_ns(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

static int64_t last_ns;

static void print_ids(const char *what) {
    dprintf(1, "%s %d %ld\n", what, (int)getpid(), (long)syscall(SYS_gettid));
}

// The monotonic clock goes on from where the snapshot was taken.
static void check_monotonic(void) {
    int64_t now = monotonic_ns();
    if (now < last_ns) {
        dprintf(1, "monotonic went back by %lld ns\n", (long long)(last_ns - now));
        exit(1);
    }
    last_ns = now;
}

static void pause_ms(int ms) {
    struct timespec delay = {0, ms * 1000000L};
    while (nanosleep(&delay, &delay) && errno == EINTR) {}
}

// The GS base the counter sets (arch_prctl ARCH_SET_GS), which no C library uses on x86-64.
static unsigned char gs_target[64];

static int counter(int count) {
    print_ids("ids");
    syscall(SYS_arch_prctl, 0x1001 /* ARCH_SET_GS */, (unsigned long)gs_target);
    for (int i = 0; i < count; ++i) {
        check_monotonic();
        dprintf(1, "count %d\n", i);
        pause_ms(20);
    }
    // An absolute sleep on the monotonic clock ends soon, whatever the host's clock says.
    struct timespec until;
    clock_gettime(CLOCK_MONOTONIC, &until);
    until.tv_nsec += 10000000;
    if (until.tv_nsec >= 1000000000) until.tv_sec += 1, until.tv_nsec -= 1000000000;
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &until, NULL) == EINTR) {}
    check_monotonic();
    print_ids("ids");
    // Who the restored process is: the credentials its snapshot recorded, or, for a snapshot of a
    // build that recorded none, those the restoring worker gives a first process.
    dprintf(1, "user %d %d\n", (int)getuid(), (int)getgid());
    unsigned long gs = 0;
    syscall(SYS_arch_prctl, 0x1004 /* ARCH_GET_GS */, &gs);
    dprintf(1, "gs %s\n", gs == (unsigned long)gs_target ? "kept" : "lost");
    dprintf(1, "done\n");
    return 0;
}

// Whether the time in `file` is not ahead of this process's clock, read after it: "WHO clock kept",
// or how far ahead it is.
static int peer_behind(const char *who, const char *file) {
    char text[32] = "";
    int fd = open(file, O_RDONLY);
    ssize_t got = fd >= 0 ? read(fd, text, sizeof(text) - 1) : -1;
    if (fd >= 0) close(fd);
    if (got <= 0) return -1;
    int64_t peer = strtoll(text, NULL, 10), own = monotonic_ns();
    if (own >= peer) dprintf(1, "%s clock kept\n", who);
    else dprintf(1, "%s clock ahead by %lld ns\n", who, (long long)(peer - own));
    return own >= peer ? 0 : 1;
}

static int peer_clock(const char *file) {
    dprintf(1, "ready\n");
    int result = -1;
    for (int tries = 0; tries < 3000 && result < 0; ++tries) { // 60 seconds
        result = peer_behind("peer", file);
        if (result < 0) pause_ms(20);
    }
    if (result < 0) {
        dprintf(1, "no peer time\n");
        return 1;
    }
    // A program this process starts with posix_spawn (vfork and execve: on Linux a worker of the
    // zygote's, which was forked before the restore) reads the same clock.
    char spawned[4096];
    snprintf(spawned, sizeof(spawned), "%s.spawn", file);
    char *arguments[] = {"snapshot", "clock-now", spawned, NULL};
    pid_t child;
    int status = 0;
    if (posix_spawn(&child, "/proc/self/exe", NULL, NULL, arguments, environ) ||
        waitpid(child, &status, 0) != child || status) {
        dprintf(1, "cannot spawn\n");
        return 1;
    }
    return peer_behind("spawned", spawned) || result;
}

// How far the wall clock is from the monotonic one, by the vDSO or by the system call.
static int64_t wall_gap(int by_call) {
    struct timespec wall, steady;
    if (by_call ? syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &steady) || syscall(SYS_clock_gettime, CLOCK_REALTIME, &wall)
                : clock_gettime(CLOCK_MONOTONIC, &steady) || clock_gettime(CLOCK_REALTIME, &wall))
        return INT64_MIN;
    return (wall.tv_sec - steady.tv_sec) * INT64_C(1000) + (wall.tv_nsec - steady.tv_nsec) / 1000000;
}

static int wall_moved(const char *who, const char *file) {
    int64_t before[2] = {wall_gap(0), wall_gap(1)};
    for (int tries = 0; tries < 3000 && access(file, F_OK); ++tries) pause_ms(20); // 60 seconds
    for (int by_call = 0; by_call < 2; ++by_call) {
        int64_t moved = wall_gap(by_call) - before[by_call];
        dprintf(1, "%s %s: wall clock %s\n", who, by_call ? "call" : "vdso",
                moved > -300 && moved < 300 ? "kept" : moved >= 1000 && moved < 60000 ? "moved" : "wrong");
    }
    return 0;
}

static int wall(const char *file) {
    pid_t child = fork();
    if (!child) _exit(wall_moved("child", file));
    dprintf(1, "ready\n");
    int status = wall_moved("parent", file), ended = 0;
    return child < 0 || waitpid(child, &ended, 0) != child || ended || status;
}

static int clock_now(const char *file) {
    char name[4096], text[32];
    snprintf(name, sizeof(name), "%s.new", file);
    int length = snprintf(text, sizeof(text), "%lld\n", (long long)monotonic_ns());
    int fd = open(name, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || write(fd, text, (size_t)length) != length || close(fd) || rename(name, file)) return 1;
    return 0;
}

// The IPv4 address getaddrinfo gives `name`, as text, or "none".
static void lookup(const char *name, char *text) {
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM}, *list = NULL;
    strcpy(text, "none");
    if (!getaddrinfo(name, "80", &hints, &list) && list)
        inet_ntop(AF_INET, &((struct sockaddr_in *)list->ai_addr)->sin_addr, text, INET_ADDRSTRLEN);
    if (list) freeaddrinfo(list);
}

static int names(int count) {
    char before[INET_ADDRSTRLEN], again[INET_ADDRSTRLEN], after[INET_ADDRSTRLEN];
    lookup("before.test", before);
    dprintf(1, "before %s\n", before);
    if (counter(count)) return 1;
    lookup("before.test", again);
    lookup("after.test", after);
    dprintf(1, "again %s\nafter %s\n", again, after);
    return strcmp(before, again) || !strcmp(before, after);
}

static int blocked[2];

static void *reader(void *argument) {
    (void)argument;
    char buffer[32] = {0};
    print_ids("reader");
    ssize_t count = read(blocked[0], buffer, sizeof(buffer) - 1);
    dprintf(1, "thread read %zd: %s\n", count, count > 0 ? buffer : "");
    print_ids("reader");
    return NULL;
}

static int fail(const char *what) {
    dprintf(1, "FAILED: %s (%s)\n", what, strerror(errno));
    return 1;
}

static int pipe_capacity(const char *go, int size) {
    int ends[2];
    if (pipe(ends)) return fail("pipe");
    // Put the write end first in the snapshot's descriptor order.
    int reader = fcntl(ends[0], F_DUPFD_CLOEXEC, ends[1] + 1);
    if (reader < 0 || close(ends[0])) return fail("pipe read end");
    int writer = ends[1];
    int initial = fcntl(writer, F_GETPIPE_SZ);
    int capacity = size ? fcntl(writer, F_SETPIPE_SZ, size) : initial;
    if (capacity <= 0 || fcntl(reader, F_GETPIPE_SZ) != capacity) return fail("set pipe capacity");

    const char payload[] = "queued before restore";
    if (write(writer, payload, sizeof(payload)) != sizeof(payload)) return fail("write pipe");
    dprintf(1, "ready: capacity %d (initial %d)\n", capacity, initial);
    while (access(go, F_OK)) pause_ms(10);

    int read_capacity = fcntl(reader, F_GETPIPE_SZ);
    int write_capacity = fcntl(writer, F_GETPIPE_SZ);
    dprintf(1, "capacity after restore: read %d, write %d\n", read_capacity, write_capacity);
    if (read_capacity != capacity || write_capacity != capacity) return 1;
    char bytes[sizeof(payload)];
    if (close(writer) || read(reader, bytes, sizeof(bytes)) != sizeof(bytes) ||
        memcmp(bytes, payload, sizeof(bytes)) || read(reader, bytes, sizeof(bytes)) != 0)
        return fail("restored pipe queue");
    dprintf(1, "PASSED\n");
    return 0;
}

static int pipe_slots(const char *go) {
    enum { PAGE = 4096 };
    int ends[2];
    if (pipe2(ends, O_NONBLOCK)) return fail("pipe");
    // Save the write end first, before the read end that owns the queue record.
    int reader = fcntl(ends[0], F_DUPFD_CLOEXEC, ends[1] + 1), writer = ends[1];
    if (reader < 0 || close(ends[0])) return fail("pipe read end");
    char page[PAGE], byte;
    memset(page, 'a', sizeof(page));
    if (fcntl(writer, F_SETPIPE_SZ, 2 * PAGE) != 2 * PAGE ||
        write(writer, page, sizeof(page)) != sizeof(page) || write(writer, "b", 1) != 1 ||
        read(reader, page, PAGE - 1) != PAGE - 1)
        return fail("fill two slots and partly read the first");
    dprintf(1, "ready: two live slots with two bytes queued\n");
    while (access(go, F_OK)) pause_ms(10);

    struct pollfd writable = {.fd = writer, .events = POLLOUT};
    if (poll(&writable, 1, 0) != 0) return fail("a full slot queue must not report POLLOUT");
    if (write(writer, page, sizeof(page)) != -1 || errno != EAGAIN)
        return fail("a full slot queue must reject another page");
    if (fcntl(writer, F_SETPIPE_SZ, PAGE) != -1 || errno != EBUSY)
        return fail("a partly read buffer must prevent shrink");
    if (read(reader, &byte, 1) != 1 || byte != 'a' ||
        poll(&writable, 1, 0) != 1 || !(writable.revents & POLLOUT) ||
        fcntl(writer, F_SETPIPE_SZ, PAGE) != PAGE || fcntl(reader, F_GETPIPE_SZ) != PAGE ||
        read(reader, &byte, 1) != 1 || byte != 'b')
        return fail("drain the first slot, shrink and read the rest");
    if (close(writer) || read(reader, &byte, 1) != 0) return fail("end of pipe");
    dprintf(1, "PASSED: occupied slots, write readiness and queued bytes\n");
    return close(reader) ? fail("pipe read end") : 0;
}

// A robust list with no entry: its head points at itself.
static struct {
    void *next;
    long futex_offset;
    void *pending;
} robust_head = {&robust_head, 0, NULL};

static int state(const char *go) {
    // Four shared pages: 0 read-write, 1 read-only, 2 unmapped, 3 read-write.
    long page = sysconf(_SC_PAGESIZE);
    unsigned char *shared = mmap(NULL, 4 * page, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shared == MAP_FAILED) return fail("shared mmap");
    for (int i = 0; i < 4; ++i) memset(shared + i * page, 0x40 + i, page);
    if (mprotect(shared + page, page, PROT_READ) || munmap(shared + 2 * page, page)) return fail("shared split");
    if (syscall(SYS_set_robust_list, &robust_head, sizeof(robust_head))) return fail("set_robust_list");
    int held[2];
    if (pipe(held) || pipe(blocked)) return fail("pipe");
    if (write(held[1], "held bytes", 10) != 10) return fail("write");
    int counter_fd = eventfd(7, EFD_CLOEXEC);
    int timer = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
    struct itimerspec every = {{0, 50000000}, {0, 50000000}};
    if (counter_fd < 0 || timer < 0 || timerfd_settime(timer, 0, &every, NULL)) return fail("eventfd/timerfd");
    int poller = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event watch = {.events = EPOLLIN, .data.u64 = 0x5eed};
    if (poller < 0 || epoll_ctl(poller, EPOLL_CTL_ADD, counter_fd, &watch)) return fail("epoll");
    int hostname = open("/etc/hostname", O_RDONLY | O_CLOEXEC);
    char first[2];
    if (hostname < 0 || read(hostname, first, 2) != 2) return fail("/etc/hostname");
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof(address);
    int listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listener < 0 || bind(listener, (struct sockaddr *)&address, sizeof(address)) || listen(listener, 1) ||
        getsockname(listener, (struct sockaddr *)&address, &size))
        return fail("loopback listener");
    // A signalfd for SIGUSR2, which is blocked and pending; and a directory open by its path.
    sigset_t usr2;
    sigemptyset(&usr2);
    sigaddset(&usr2, SIGUSR2);
    int signals = sigprocmask(SIG_BLOCK, &usr2, NULL) ? -1 : signalfd(-1, &usr2, SFD_CLOEXEC);
    if (signals < 0 || raise(SIGUSR2)) return fail("signalfd");
    int root = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root < 0) return fail("open /");
    pthread_t thread;
    if (pthread_create(&thread, NULL, reader, NULL)) return fail("pthread_create");
    pause_ms(50); // the thread is in read() by now
    check_monotonic();
    dprintf(1, "ready\n");
    while (access(go, F_OK)) {
        check_monotonic();
        pause_ms(10);
    }
    dprintf(1, "go\n");

    if (write(blocked[1], "unblocked", 9) != 9) return fail("write to the blocked thread");
    if (pthread_join(thread, NULL)) return fail("pthread_join");
    char buffer[32] = {0};
    close(held[1]);
    ssize_t count = read(held[0], buffer, sizeof(buffer) - 1);
    dprintf(1, "pipe held %zd: %s\n", count, count > 0 ? buffer : "");
    if (read(held[0], buffer, sizeof(buffer)) != 0) return fail("the pipe's end");
    struct epoll_event ready;
    int events = epoll_wait(poller, &ready, 1, 1000);
    dprintf(1, "epoll %d 0x%llx\n", events, events == 1 ? (unsigned long long)ready.data.u64 : 0ull);
    uint64_t value = 0;
    if (read(counter_fd, &value, sizeof(value)) != sizeof(value)) return fail("eventfd read");
    dprintf(1, "eventfd %llu\n", (unsigned long long)value);
    if (read(timer, &value, sizeof(value)) != sizeof(value) || !value) return fail("timerfd read");
    dprintf(1, "timerfd fired\n");
    struct itimerspec left;
    if (timerfd_gettime(timer, &left) || (left.it_interval.tv_nsec != 50000000)) return fail("timerfd interval");
    // The open identity file goes on where it was.
    char rest[256] = {0}, whole[256] = {0};
    ssize_t rest_size = read(hostname, rest, sizeof(rest) - 1);
    int again = open("/etc/hostname", O_RDONLY | O_CLOEXEC);
    ssize_t whole_size = again < 0 ? -1 : read(again, whole, sizeof(whole) - 1);
    if (rest_size < 0 || whole_size != rest_size + 2 || memcmp(whole, first, 2) || strcmp(whole + 2, rest))
        return fail("/etc/hostname after the restore");
    dprintf(1, "hostname continued\n");
    // The listener of the guest's own loopback goes on: its port is still its own, and it takes connections.
    errno = 0;
    if (read(listener, buffer, 1) >= 0 || errno != ENOTCONN) return fail("read from the restored listener");
    int second = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    errno = 0;
    if (second < 0 || bind(second, (struct sockaddr *)&address, sizeof(address)) >= 0 || errno != EADDRINUSE)
        return fail("the restored listener's port");
    if (connect(second, (struct sockaddr *)&address, sizeof(address))) return fail("connect to the restored listener");
    int accepted = accept4(listener, NULL, NULL, SOCK_CLOEXEC);
    if (accepted < 0 || write(second, "c", 1) != 1 || read(accepted, buffer, 1) != 1 || buffer[0] != 'c')
        return fail("a connection to the restored listener");
    if (close(accepted) || close(second)) return fail("close the connection");
    dprintf(1, "listener kept\n");
    // The shared mapping: its bytes, and the hole, which mincore finds unmapped (ENOMEM).
    unsigned char vector;
    if (shared[0] != 0x40 || shared[page] != 0x41 || shared[3 * page + page - 1] != 0x43)
        return fail("the shared mapping's bytes");
    errno = 0;
    if (mincore(shared + 2 * page, page, &vector) == 0 || errno != ENOMEM) return fail("the shared mapping's hole");
    if (mincore(shared + page, page, &vector)) return fail("the shared mapping's read-only page");
    dprintf(1, "shared kept\n");
    pid_t child = fork();
    if (child < 0) return fail("fork");
    if (!child) {
        shared[0] = 0x50;
        shared[3 * page] = 0x53;
        _exit(0);
    }
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status))
        return fail("the fork child");
    if (shared[0] != 0x50 || shared[3 * page] != 0x53) return fail("the shared mapping after a fork");
    dprintf(1, "shared after fork\n");
    void *head = NULL;
    size_t head_size = 0;
    if (syscall(SYS_get_robust_list, 0, &head, &head_size) || head != &robust_head || head_size != sizeof(robust_head))
        return fail("the robust list after the restore");
    dprintf(1, "robust list kept\n");
    struct signalfd_siginfo pending;
    if (read(signals, &pending, sizeof(pending)) != sizeof(pending) || pending.ssi_signo != SIGUSR2)
        return fail("the signalfd after the restore");
    dprintf(1, "signalfd %u\n", pending.ssi_signo);
    struct stat directory;
    if (fstat(root, &directory) || !S_ISDIR(directory.st_mode) || fchdir(root) || chdir("/")) return fail("the open directory");
    dprintf(1, "directory kept\n");
    check_monotonic();
    dprintf(1, "PASSED\n");
    return 0;
}

// A signal frame the guest is in when the snapshot is taken: the restored process reads it back
// with the layout of the CPU it was saved with (abi/signal_layout.h), whatever the restoring
// worker's own CPU is. YMM1's halves are at fpstate + 160 + 16 (XMM1) and at fpstate + 576 + 16
// (component 2, as x86-64-v3's CPUID 0xd.2 puts it).
static const char *signal_go;
static int signal_calls;
static uint64_t signal_xfeatures;
static uint32_t signal_size;

static void on_signal(int signal, siginfo_t *info, void *context) {
    (void)signal, (void)info;
    unsigned char *fpstate = *(unsigned char **)((char *)context + 40 + 8 * 23); // uc_mcontext.fpregs
    memcpy(&signal_xfeatures, fpstate + 472, 8);
    memcpy(&signal_size, fpstate + 480, 4);
    if (signal_calls++) return;
    memset(fpstate + 160 + 16, 0x11, 16);
    memset(fpstate + 576 + 16, 0x22, 16);
    dprintf(1, "in handler\n");
    while (access(signal_go, F_OK)) pause_ms(10);
}

static void raise_with_ymm1(unsigned char out[32]) {
    unsigned char in[32];
    memset(in, 0x33, sizeof(in));
    long pid = getpid();
    __asm__ volatile("vmovdqu %1, %%ymm1\n\tmov %2, %%rdi\n\tmov $10, %%esi\n\tmov $62, %%eax\n\tsyscall\n\t"
                     "vmovdqu %%ymm1, %0\n\tvzeroupper"
                     : "=m"(*(unsigned char(*)[32])out)
                     : "m"(in), "r"(pid)
                     : "rax", "rcx", "rdx", "rsi", "rdi", "r11", "xmm1", "memory");
}

static int signal_frame(const char *go) {
    signal_go = go;
    struct sigaction action = {.sa_sigaction = on_signal, .sa_flags = SA_SIGINFO};
    sigaction(SIGUSR1, &action, NULL);
    unsigned char ymm1[32];
    raise_with_ymm1(ymm1);
    for (int i = 0; i < 32; ++i)
        if (ymm1[i] != (i < 16 ? 0x11 : 0x22)) return fail("YMM1 is not what the handler put in the frame");
    if (signal_xfeatures != 0x7 || signal_size != 832) return fail("the first frame is not x86-64-v3's");
    raise_with_ymm1(ymm1);
    if (signal_calls != 2) return fail("the second signal did not arrive");
    if (signal_xfeatures != 0x7 || signal_size != 832) {
        dprintf(1, "frame xfeatures %#llx size %u\n", (unsigned long long)signal_xfeatures, signal_size);
        return fail("the restored process's frame is not x86-64-v3's");
    }
    if (getauxval(51) != 1776) return fail("AT_MINSIGSTKSZ is not x86-64-v3's");
    dprintf(1, "PASSED\n");
    return 0;
}

static int mapped(const char *path) {
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || ftruncate(fd, 4096)) return fail("cannot create the file to map");
    char *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (page == MAP_FAILED) return fail("cannot map the file shared");
    close(fd);
    strcpy(page, "mapped");
    return counter(60);
}

static int mapped_ro(const char *path, const char *go) {
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || ftruncate(fd, 4096) || pwrite(fd, "ro-mapped-snapshot-ok", 22, 0) != 22)
        return fail("cannot create the read-only file to map");
    close(fd);
    fd = open(path, O_RDONLY);
    if (fd < 0) return fail("cannot reopen read-only file");
    char *page = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
    if (page == MAP_FAILED) return fail("cannot map the read-only file shared");
    close(fd);
    dprintf(1, "ready\n");
    while (access(go, F_OK)) pause_ms(10);
    if (memcmp(page, "ro-mapped-snapshot-ok", 22) != 0) return fail("read-only mapped bytes changed");
    if (!mprotect(page, 4096, PROT_READ | PROT_WRITE) || errno != EACCES)
        return fail("read-only shared mapping became writable");
    dprintf(1, "PASSED\n");
    return 0;
}

static int shm(const char *go) {
    if (mkdir("/dev/shm/dir", 0750) && errno != EEXIST) return fail("cannot make /dev/shm/dir");
    int file = open("/dev/shm/dir/file", O_RDWR | O_CREAT | O_TRUNC, 0640);
    if (file < 0 || pwrite(file, "head", 4, 0) != 4 || pwrite(file, "tail", 4, 3 * 4096) != 4)
        return fail("cannot write /dev/shm/dir/file");
    close(file);
    int object = shm_open("/vmia-snapshot", O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (object < 0 || ftruncate(object, 8192)) return fail("cannot make a shared memory object");
    char *shared = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, object, 0);
    if (shared == MAP_FAILED) return fail("cannot map the shared memory object");
    strcpy(shared + 4096, "mapped before");
    int gone = open("/dev/shm/gone", O_RDWR | O_CREAT | O_EXCL, 0600);
    if (gone < 0 || ftruncate(gone, 4096)) return fail("cannot make /dev/shm/gone");
    char *unlinked = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, gone, 0);
    if (unlinked == MAP_FAILED || unlink("/dev/shm/gone")) return fail("cannot map and unlink /dev/shm/gone");
    strcpy(unlinked, "nameless");
    dprintf(1, "ready\n");
    while (access(go, F_OK)) pause_ms(10);

    struct stat status;
    char buffer[16] = {0};
    file = open("/dev/shm/dir/file", O_RDONLY);
    if (file < 0 || fstat(file, &status) || status.st_size != 3 * 4096 + 4 || (status.st_mode & 07777) != 0640 ||
        pread(file, buffer, 4, 0) != 4 || memcmp(buffer, "head", 4) || pread(file, buffer, 4, 4096) != 4 ||
        memcmp(buffer, "\0\0\0\0", 4) || pread(file, buffer, 4, 3 * 4096) != 4 || memcmp(buffer, "tail", 4))
        return fail("/dev/shm/dir/file changed");
    close(file);
    if (stat("/dev/shm/dir", &status) || (status.st_mode & 07777) != 0750) return fail("/dev/shm/dir changed");
    if (strcmp(shared + 4096, "mapped before")) return fail("the shared memory object's mapping lost its bytes");
    strcpy(shared, "written after");
    if (pread(object, buffer, 13, 0) != 13 || memcmp(buffer, "written after", 13))
        return fail("the mapping is not the shared memory object's any more");
    if (pwrite(object, "W", 1, 4096) != 1 || shared[4096] != 'W') return fail("a write is not seen through the mapping");
    if (strcmp(unlinked, "nameless") || fstat(gone, &status) || status.st_nlink != 0 ||
        pread(gone, buffer, 8, 0) != 8 || memcmp(buffer, "nameless", 8))
        return fail("the unlinked file changed");
    unlinked[0] = 'N';
    if (pread(gone, buffer, 1, 0) != 1 || buffer[0] != 'N') return fail("the unlinked file's mapping is not its own");
    if (shm_unlink("/vmia-snapshot")) return fail("cannot unlink the shared memory object");
    dprintf(1, "PASSED\n");
    return 0;
}

static int sysv(const char *go) {
    enum { KEY = 0x53595356 };
    int segment = shmget(KEY, 3 * 4096 + 5, IPC_CREAT | IPC_EXCL | 0640);
    char *attach = segment < 0 ? (void *)-1 : shmat(segment, NULL, 0);
    int removed = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600);
    char *orphan = removed < 0 ? (void *)-1 : shmat(removed, NULL, 0);
    if (attach == (void *)-1 || orphan == (void *)-1) return fail("cannot make the segments");
    strcpy(attach, "segment head");
    strcpy(attach + 3 * 4096, "tail");
    strcpy(orphan, "removed but attached");
    if (shmctl(removed, IPC_RMID, NULL)) return fail("cannot remove a segment");
    int set = semget(IPC_PRIVATE, 3, IPC_CREAT | 0600);
    struct sembuf up[2] = {{0, 7, 0}, {2, 2, SEM_UNDO}};
    if (set < 0 || semop(set, up, 2)) return fail("cannot set up the semaphores");
    int queue = msgget(IPC_PRIVATE, IPC_CREAT | 0600);
    struct {
        long type;
        char text[8];
    } message = {2, "second"}, first = {1, "first"};
    if (queue < 0 || msgsnd(queue, &message, 7, 0) || msgsnd(queue, &first, 6, 0)) return fail("cannot queue messages");
    dprintf(1, "ready\n");
    while (access(go, F_OK)) pause_ms(10);

    struct shmid_ds status;
    if (shmget(KEY, 0, 0) != segment) return fail("the segment is not found by its key");
    if (shmctl(segment, IPC_STAT, &status) || status.shm_nattch != 1 || status.shm_segsz != 3 * 4096 + 5 ||
        (status.shm_perm.mode & 0777) != 0640)
        return fail("the segment's record changed");
    if (strcmp(attach, "segment head") || strcmp(attach + 3 * 4096, "tail")) return fail("the segment lost its bytes");
    char *again = shmat(segment, NULL, SHM_RDONLY);
    if (again == (void *)-1) return fail("cannot attach the segment again");
    strcpy(attach + 100, "written after");
    if (strcmp(again + 100, "written after")) return fail("the attach is not the segment's any more");
    if (shmctl(segment, IPC_STAT, &status) || status.shm_nattch != 2) return fail("a new attach does not count");
    if (shmdt(again) || shmdt(attach) || shmctl(segment, IPC_RMID, NULL)) return fail("cannot detach and remove");
    if (strcmp(orphan, "removed but attached")) return fail("the removed segment's attach lost its bytes");
    if (shmctl(removed, IPC_STAT, &status) || status.shm_nattch != 1 || !(status.shm_perm.mode & 01000))
        return fail("the removed segment's record changed");
    if (shmdt(orphan) || shmctl(removed, IPC_STAT, &status) != -1) return fail("the removed segment stays");
    if (semctl(set, 0, GETVAL) != 7 || semctl(set, 1, GETVAL) != 0 || semctl(set, 2, GETVAL) != 2)
        return fail("the semaphores changed");
    struct sembuf down = {2, -2, SEM_UNDO};
    if (semop(set, &down, 1) || semctl(set, 2, GETVAL) != 0) return fail("cannot take the semaphore back");
    memset(&message, 0, sizeof(message));
    if (msgrcv(queue, &message, sizeof(message.text), 0, IPC_NOWAIT) != 7 || message.type != 2 ||
        strcmp(message.text, "second"))
        return fail("the first message changed");
    if (msgrcv(queue, &message, sizeof(message.text), 0, IPC_NOWAIT) != 6 || message.type != 1 ||
        strcmp(message.text, "first"))
        return fail("the second message changed");
    if (semctl(set, 0, IPC_RMID) || msgctl(queue, IPC_RMID, NULL)) return fail("cannot remove the set and the queue");
    dprintf(1, "PASSED\n");
    return 0;
}

static int set_lock(int fd, int command, short type, off_t start, off_t length) {
    struct flock lock = {.l_type = type, .l_whence = SEEK_SET, .l_start = start, .l_len = length};
    return fcntl(fd, command, &lock);
}

// The three kinds of advisory lock on `path`, through three open files of it.
static int take_locks(const char *path, int held[3]) {
    for (int i = 0; i < 3; ++i)
        if ((held[i] = open(path, O_RDWR | O_CREAT, 0644)) < 0) return fail("cannot open the locked file");
    if (flock(held[0], LOCK_EX | LOCK_NB) || set_lock(held[1], F_OFD_SETLK, F_WRLCK, 0, 10) ||
        set_lock(held[2], F_SETLK, F_RDLCK, 20, 0))
        return fail("cannot take the locks");
    return 0;
}

// In another process: each of the locks take_locks took is in the way of the same lock here.
static int locks_held(const char *path, const char *name, pid_t holder) {
    pid_t child = fork();
    if (child < 0) return fail("cannot fork");
    if (!child) {
        int fd = open(path, O_RDWR);
        if (fd < 0) _exit(10);
        if (flock(fd, LOCK_EX | LOCK_NB) == 0 || errno != EWOULDBLOCK) _exit(11);
        if (set_lock(fd, F_OFD_SETLK, F_WRLCK, 5, 1) == 0 || errno != EAGAIN) _exit(12);
        struct flock probe = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 25, .l_len = 1};
        if (fcntl(fd, F_GETLK, &probe) || probe.l_type != F_RDLCK || probe.l_start != 20 || probe.l_len != 0 ||
            probe.l_pid != holder)
            _exit(13);
        if (set_lock(fd, F_SETLK, F_RDLCK, 30, 1)) _exit(14); // a read lock shares
        _exit(0);
    }
    int status;
    if (waitpid(child, &status, 0) != child) return fail("cannot wait for the child");
    if (!WIFEXITED(status) || WEXITSTATUS(status)) {
        dprintf(1, "locks lost: %s (child status %d)\n", name, WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        return 1;
    }
    dprintf(1, "locks kept: %s\n", name);
    return 0;
}

// Advisory locks across the snapshot: the restore takes each again (refactor/11-snapshot.md,
// "文件锁").
static int locks(const char *directory, const char *go) {
    char host[4096];
    const char *shm = "/dev/shm/snapshot-locked";
    snprintf(host, sizeof(host), "%s/locked", directory);
    int on_host[3], on_shm[3];
    if (take_locks(host, on_host) || take_locks(shm, on_shm)) return 1;
    dprintf(1, "ready\n");
    while (access(go, F_OK)) pause_ms(10);
    int failed = locks_held(host, directory, getpid());
    failed |= locks_held(shm, "shm", getpid());
    unlink(host);
    unlink(shm);
    if (failed) return 1;
    dprintf(1, "PASSED\n");
    return 0;
}

// Holds `path` open across the snapshot and checks that its offset goes on where it was: the
// restore finds the file again by its path, in whatever directory it binds there (the same one as
// another host sees it, with other device and inode numbers).
static int open_file(const char *path, const char *go) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || write(fd, "before\n", 7) != 7) return 1;
    printf("ready\n");
    fflush(stdout);
    while (access(go, F_OK)) pause_ms(10);
    off_t at = lseek(fd, 0, SEEK_CUR);
    int ok = at == 7 && write(fd, "after\n", 6) == 6;
    printf(ok ? "PASSED\n" : "FAILED (offset %lld)\n", (long long)at);
    return !ok;
}

// New threads start after the cut. If they already existed at snapshot time the restore
// barrier would prefill writable memory. Synchronize in user space before each cold read.
enum { READERS = 4, BLOCKS = 16, STRIDE = 65536 };
static volatile unsigned char *cold;
static unsigned arrivals[BLOCKS];

static void *read_cold(void *unused) {
    (void)unused;
    for (unsigned i = 0; i < BLOCKS; ++i) {
        __atomic_add_fetch(&arrivals[i], 1, __ATOMIC_RELEASE);
        while (__atomic_load_n(&arrivals[i], __ATOMIC_ACQUIRE) < READERS) {}
        if (cold[i * STRIDE] != i + 1) _exit(4);
    }
    return NULL;
}

static void denied_read(int sig, siginfo_t *info, void *context) {
    (void)context;
    _exit(sig == SIGSEGV && info->si_code == SEGV_ACCERR && info->si_addr == cold ? 0 : 5);
}

static int lazy_readers(void) {
    cold = mmap(NULL, BLOCKS * STRIDE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (cold == MAP_FAILED) return 1;
    for (unsigned i = 0; i < BLOCKS; ++i) cold[i * STRIDE] = (unsigned char)(i + 1);
    dprintf(1, "ready\n");
    pause_ms(800);
    pthread_t readers[READERS - 1];
    for (unsigned i = 0; i < READERS - 1; ++i)
        if (pthread_create(&readers[i], NULL, read_cold, NULL)) return 2;
    read_cold(NULL);
    for (unsigned i = 0; i < READERS - 1; ++i)
        if (pthread_join(readers[i], NULL)) return 3;
    // A saved chunk can stay READY after the guest revokes access. Never retry it forever.
    struct sigaction action = {.sa_sigaction = denied_read, .sa_flags = SA_SIGINFO};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGSEGV, &action, NULL) || mprotect((void *)cold, STRIDE, PROT_NONE)) return 6;
    dprintf(1, "readers done\n");
    (void)cold[0];
    return 7;
}

// A process forked after the snapshot began but before the instance froze (refactor/11-snapshot.md,
// "会话快照模型"): the processes saved are those there once it is frozen.
static int fork_later(const char *fork_file, const char *go) {
    dprintf(1, "ready\n");
    while (access(fork_file, F_OK)) pause_ms(5);
    pid_t child = fork();
    if (child < 0) return 1;
    if (!child) {
        while (access(go, F_OK)) pause_ms(10);
        _exit(7);
    }
    int status = 0;
    if (waitpid(child, &status, 0) != child) return 3;
    dprintf(1, "child %d\n", WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    int ok = WIFEXITED(status) && WEXITSTATUS(status) == 7;
    dprintf(1, ok ? "PASSED\n" : "FAILED\n");
    return !ok;
}

// Memory that allows nothing keeps what was written into it before (Linux keeps the pages; so must
// a snapshot).
static int protnone(const char *go) {
    enum { SMALL = 16 * 4096, USED = 32 * 4096 };
    const size_t reserved = (size_t)1 << 30, used_at = (size_t)300 << 20;
    unsigned char *small = mmap(NULL, SMALL, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    unsigned char *big = mmap(NULL, reserved, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (small == MAP_FAILED || big == MAP_FAILED) return 3;
    for (size_t i = 0; i < SMALL; ++i) small[i] = (unsigned char)(i * 7 + 1);
    unsigned char *used = big + used_at;
    if (mprotect(used, USED, PROT_READ | PROT_WRITE)) return 4;
    // Every page but the last two written; those stay zero.
    for (size_t i = 0; i < USED - 2 * 4096; ++i) used[i] = (unsigned char)(i * 13 + 5);
    if (mprotect(small, SMALL, PROT_NONE) || mprotect(used, USED, PROT_NONE)) return 5;
    dprintf(1, "ready\n");
    if (go[0] == '@') {
        for (int64_t until = monotonic_ns() + atoll(go + 1) * 1000000; monotonic_ns() < until;) pause_ms(10);
    } else {
        while (access(go, F_OK)) pause_ms(10);
    }
    if (mprotect(small, SMALL, PROT_READ) || mprotect(big, reserved, PROT_READ)) return 6;
    int small_kept = 1, big_kept = 1, zero = 1;
    for (size_t i = 0; i < SMALL; ++i) small_kept &= small[i] == (unsigned char)(i * 7 + 1);
    for (size_t i = 0; i < USED; ++i)
        big_kept &= used[i] == (i < USED - 2 * 4096 ? (unsigned char)(i * 13 + 5) : 0);
    for (size_t at = 0; at < reserved; at += (size_t)1 << 20) // a byte of every MiB around the part used
        if (at < used_at || at >= used_at + USED) zero &= big[at] == 0 && big[at + 4095] == 0;
    dprintf(1, "protnone %s\n", small_kept ? "kept" : "lost");
    dprintf(1, "reservation %s\n", big_kept ? "kept" : "lost");
    dprintf(1, "reservation %s\n", zero ? "zero" : "not zero");
    int ok = small_kept && big_kept && zero;
    dprintf(1, ok ? "PASSED\n" : "FAILED\n");
    return !ok;
}

// Two processes' memory of every kind through two snapshots: "ready" is where the first is taken, "split"
// where the second is, of a guest that has touched nothing of it in between but a few pages, and has
// changed what others allow, so that what a lazy restore has not loaded yet lies across mappings.
enum { KEPT_PAGE = 4096, KEPT_PAGES = 96, KEPT_KINDS = 6 };

static unsigned char kept_byte(int kind, int who, size_t at) {
    if (kind == 1) { // nothing a compressor finds
        uint64_t x = ((uint64_t)at / 8 + 1) * UINT64_C(0x9e3779b97f4a7c15) ^ (uint64_t)(who + 1) << 40;
        x ^= x >> 29, x *= UINT64_C(0xbf58476d1ce4e5b9), x ^= x >> 32;
        return (unsigned char)(x >> at % 8 * 8);
    }
    return (unsigned char)(at / 64 * 5 + (size_t)kind * 17 + (size_t)who * 3 + 1);
}

static void kept_wait(const char *go, int turn) {
    if (go[0] == '@') {
        for (int64_t until = monotonic_ns() + atoll(go + 1) * 1000000; monotonic_ns() < until;) pause_ms(10);
    } else {
        char path[512];
        snprintf(path, sizeof(path), "%s.%d", go, turn);
        while (access(path, F_OK)) pause_ms(10);
    }
}

static int kept_twice(const char *go) {
    const size_t size = KEPT_PAGES * KEPT_PAGE;
    unsigned char *kind[KEPT_KINDS];
    int turns[2];
    if (pipe(turns)) return 3;
    int file = memfd_create("kept", 0);
    if (file < 0 || ftruncate(file, (off_t)size)) return 4;
    for (int k = 0; k < KEPT_KINDS; ++k) { // 4: a file's bytes, shared; 5: the same, but for pages of its own
        kind[k] = mmap(NULL, size, PROT_READ | PROT_WRITE, (k == 4 ? MAP_SHARED : MAP_PRIVATE) | (k < 4 ? MAP_ANONYMOUS : 0),
                       k < 4 ? -1 : file, 0);
        if (kind[k] == MAP_FAILED) return 4;
    }
    for (size_t i = 0; i < size; ++i) kind[4][i] = kept_byte(4, 0, i);
    pid_t child = fork();
    if (child < 0) return 5;
    int who = !child;
    for (int k = 0; k < 4; ++k)
        for (size_t i = 0; i < size; ++i) kind[k][i] = kept_byte(k, who, i);
    for (size_t i = 0; i < size; i += 2 * KEPT_PAGE + 1) kind[5][i] ^= 0x55;
    if (mprotect(kind[2], size, PROT_READ) || mprotect(kind[3], size, PROT_NONE)) return 6;
    char byte = 0;
    if (child) { // both hold all of it by "ready"
        if (read(turns[0], &byte, 1) != 1) return 7;
        dprintf(1, "ready\n");
    } else if (write(turns[1], &byte, 1) != 1) {
        return 7;
    }
    kept_wait(go, 1);
    // A page in the middle of what was written as one, of another protection, one gone, one written.
    for (int k = 0; k < 4; ++k)
        if (mprotect(kind[k] + 21 * KEPT_PAGE, KEPT_PAGE, k == 2 ? PROT_NONE : PROT_READ)) return 8;
    if (mprotect(kind[0] + 24 * KEPT_PAGE, 40 * KEPT_PAGE, PROT_NONE)) return 8; // much of it, as a whole
    if (munmap(kind[0] + 70 * KEPT_PAGE, KEPT_PAGE)) return 9;
    kind[1][50 * KEPT_PAGE + 5] ^= 0xff;
    if (child) dprintf(1, "split\n");
    kept_wait(go, 2);
    int lost = 0;
    for (int k = 0; k < KEPT_KINDS; ++k) {
        size_t wrong = 0, first = 0;
        if (k == 0 || k == 2 || k == 3) {
            if (mprotect(kind[k], (k ? KEPT_PAGES : 70) * KEPT_PAGE, PROT_READ)) return 10;
        }
        for (size_t i = 0; i < size; ++i) {
            if (k == 0 && i / KEPT_PAGE == 70) continue;
            unsigned char want = k < 4 ? kept_byte(k, who, i) : kept_byte(4, 0, i);
            if (k == 5 && i % (2 * KEPT_PAGE + 1) == 0) want ^= 0x55;
            if (k == 1 && i == 50 * KEPT_PAGE + 5) want ^= 0xff;
            if (kind[k][i] != want && !wrong++) first = i;
        }
        if (wrong) dprintf(1, "process %d, memory %d: %zu bytes wrong from %zu\n", who, k, wrong, first), lost = 1;
    }
    if (!child) _exit(lost);
    int status = 0;
    if (waitpid(child, &status, 0) != child || status) lost = 1;
    dprintf(1, "memory %s\n", lost ? "lost" : "kept");
    dprintf(1, lost ? "FAILED\n" : "PASSED\n");
    return lost;
}

static int exit_held(void) {
    pid_t child = fork();
    if (child < 0) return 1;
    if (!child) syscall(SYS_exit, 7);
    int status = 0;
    if (waitpid(child, &status, 0) != child) return 3;
    dprintf(1, "child %d\n", WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    int ok = WIFEXITED(status) && WEXITSTATUS(status) == 7;
    dprintf(1, ok ? "PASSED\n" : "FAILED\n");
    return !ok;
}

// GO_FILE's number, once it is there.
static unsigned long wait_cap(const char *go) {
    while (access(go, F_OK)) pause_ms(10);
    char text[32] = {0};
    int fd = open(go, O_RDONLY);
    if (fd >= 0) {
        if (read(fd, text, sizeof(text) - 1) < 0) text[0] = 0;
        close(fd);
    }
    return strtoul(text, NULL, 10);
}

// RLIMIT_NOFILE is `want`, its hard limit at most `cap` (0: none), and RLIMIT_NPROC `nproc` when it
// is not NULL; the last descriptor given is the soft limit less one, where that is few enough to try.
static int limits_kept(const char *who, struct rlimit want, unsigned long cap, const struct rlimit *nproc) {
    if (cap && want.rlim_max > cap) want.rlim_max = cap;
    if (want.rlim_cur > want.rlim_max) want.rlim_cur = want.rlim_max;
    struct rlimit seen, procs;
    int ok = !getrlimit(RLIMIT_NOFILE, &seen) && seen.rlim_cur == want.rlim_cur && seen.rlim_max == want.rlim_max;
    if (!ok)
        dprintf(1, "limits %s: RLIMIT_NOFILE %lu/%lu, wanted %lu/%lu\n", who, (unsigned long)seen.rlim_cur,
                (unsigned long)seen.rlim_max, (unsigned long)want.rlim_cur, (unsigned long)want.rlim_max);
    if (nproc && (getrlimit(RLIMIT_NPROC, &procs) || procs.rlim_cur != nproc->rlim_cur ||
                  procs.rlim_max != nproc->rlim_max)) {
        dprintf(1, "limits %s: RLIMIT_NPROC %lu/%lu\n", who, (unsigned long)procs.rlim_cur, (unsigned long)procs.rlim_max);
        ok = 0;
    }
    if (ok && want.rlim_cur <= 4096) {
        int last = -1, error = 0;
        for (;;) {
            int fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
            if (fd < 0) {
                error = errno;
                break;
            }
            last = fd;
            if ((rlim_t)fd > want.rlim_cur) break;
        }
        if (last != (int)want.rlim_cur - 1 || error != EMFILE) {
            dprintf(1, "limits %s: the last descriptor %d, then %s\n", who, last, error ? strerror(error) : "none");
            ok = 0;
        }
    }
    if (ok) dprintf(1, "limits %s ok\n", who);
    return ok;
}

static int limits(const char *go) {
    struct rlimit start, own, nproc = {77, 777};
    if (getrlimit(RLIMIT_NOFILE, &start)) return 1;
    pid_t child = fork();
    if (child == 0) _exit(limits_kept("inherited", start, wait_cap(go), NULL) ? 0 : 1);
    own.rlim_max = start.rlim_max < 3000 ? start.rlim_max : 3000;
    own.rlim_cur = own.rlim_max < 300 ? own.rlim_max : 300;
    if (child < 0 || setrlimit(RLIMIT_NOFILE, &own) || setrlimit(RLIMIT_NPROC, &nproc)) {
        dprintf(1, "limits: cannot set up (%s)\n", strerror(errno));
        return 1;
    }
    dprintf(1, "ready\n");
    int ok = limits_kept("own", own, wait_cap(go), &nproc);
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status)) ok = 0;
    if (ok) dprintf(1, "PASSED\n");
    return ok ? 0 : 1;
}

// prlimit on a child blocked in one call: what it changed is the child's after a restore too, though
// the child made no call between the two.
static int limits_prlimit(const char *go) {
    struct rlimit start;
    if (getrlimit(RLIMIT_NOFILE, &start)) return 1;
    struct rlimit want = {64, start.rlim_max};
    pid_t child = fork();
    if (child == 0) {
        struct timespec sleep = {3, 0};
        while (nanosleep(&sleep, &sleep) && errno == EINTR) continue;
        _exit(limits_kept("prlimit", want, wait_cap(go), NULL) ? 0 : 1);
    }
    pause_ms(200); // the child is in nanosleep() by now
    if (child < 0 || prlimit(child, RLIMIT_NOFILE, &want, NULL)) {
        dprintf(1, "limits-prlimit: cannot set up (%s)\n", strerror(errno));
        return 1;
    }
    dprintf(1, "ready\n");
    int status, ok = 1;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status)) ok = 0;
    if (ok) dprintf(1, "PASSED\n");
    return ok ? 0 : 1;
}

// A process that set no limit keeps the ones it started with, the instance's.
static int limits_none(const char *go) {
    struct rlimit start;
    if (getrlimit(RLIMIT_NOFILE, &start)) return 1;
    dprintf(1, "ready\n");
    int ok = limits_kept("none", start, wait_cap(go), NULL);
    if (ok) dprintf(1, "PASSED\n");
    return ok ? 0 : 1;
}

// A child at `want` (soft 0) whose descriptors are 0, 1 and 2: once its parent has sent SIGUSR1,
// which stays blocked and pending (it looks with sigpending: no descriptor is needed), its limits
// are still `want`, no descriptor is given, and where the hard limit is above 0 the soft one rises to
// it and gives descriptors up to it less one again.
static int limits_zero_child(struct rlimit want) {
    char who[32];
    snprintf(who, sizeof(who), "{%lu, %lu}", (unsigned long)want.rlim_cur, (unsigned long)want.rlim_max);
    for (sigset_t pending; sigpending(&pending) || !sigismember(&pending, SIGUSR1);) pause_ms(10);
    struct rlimit seen;
    if (getrlimit(RLIMIT_NOFILE, &seen) || seen.rlim_cur != want.rlim_cur || seen.rlim_max != want.rlim_max) {
        dprintf(1, "limits %s: RLIMIT_NOFILE %lu/%lu\n", who, (unsigned long)seen.rlim_cur, (unsigned long)seen.rlim_max);
        return 1;
    }
    int fd = open("/dev/null", O_RDONLY);
    if (fd >= 0 || errno != EMFILE) {
        dprintf(1, "limits %s: open gives %d (%s), not EMFILE\n", who, fd, fd < 0 ? strerror(errno) : "");
        return 1;
    }
    if (want.rlim_max) {
        want.rlim_cur = want.rlim_max;
        if (setrlimit(RLIMIT_NOFILE, &want)) {
            dprintf(1, "limits %s: raising the soft limit: %s\n", who, strerror(errno));
            return 1;
        }
        int last = -1, error = 0;
        while ((fd = open("/dev/null", O_RDONLY)) >= 0 && fd < 64) last = fd;
        error = fd < 0 ? errno : 0;
        if (last != (int)want.rlim_cur - 1 || error != EMFILE) {
            dprintf(1, "limits %s: the last descriptor %d, then %s\n", who, last, error ? strerror(error) : "none");
            return 1;
        }
    }
    dprintf(1, "limits %s ok\n", who);
    return 0;
}

// RLIMIT_NOFILE with a soft limit of 0, and a hard one of 0 too: Linux allows both.
static int limits_zero(const char *go) {
    const struct rlimit limits[] = {{0, 0}, {0, 5}};
    pid_t children[2];
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGUSR1);
    if (sigprocmask(SIG_BLOCK, &signals, NULL)) return 1;
    for (int i = 0; i < 2; ++i) {
        children[i] = fork();
        if (children[i] == 0) {
            for (int fd = 3; fd < 100; ++fd) close(fd);
            _exit(setrlimit(RLIMIT_NOFILE, &limits[i]) ? 1 : limits_zero_child(limits[i]));
        }
        // Ready once the child's limit is set, which prlimit reads.
        struct rlimit seen = {1, 1};
        while (children[i] > 0 && !prlimit(children[i], RLIMIT_NOFILE, NULL, &seen) &&
               (seen.rlim_cur != limits[i].rlim_cur || seen.rlim_max != limits[i].rlim_max))
            pause_ms(10);
        if (children[i] < 0 || seen.rlim_cur != limits[i].rlim_cur || seen.rlim_max != limits[i].rlim_max) {
            dprintf(1, "limits-zero: cannot set up (%s)\n", strerror(errno));
            return 1;
        }
    }
    dprintf(1, "ready\n");
    while (access(go, F_OK)) pause_ms(10);
    int ok = 1;
    for (int i = 0; i < 2; ++i) {
        int status;
        if (kill(children[i], SIGUSR1) || waitpid(children[i], &status, 0) != children[i] || !WIFEXITED(status) || WEXITSTATUS(status)) ok = 0;
    }
    if (ok) dprintf(1, "PASSED\n");
    return ok ? 0 : 1;
}

// One entry of `fd` per getdents (the smallest buffer it fits): 1 with its name, 0 at the end.
static int listing_next(int fd, char name[256]) {
    char buffer[24 + 256];
    long count = -1;
    errno = EINVAL;
    for (size_t size = 24; size <= sizeof(buffer) && count < 0 && errno == EINVAL; size += 8)
        count = syscall(SYS_getdents64, fd, buffer, size);
    if (count <= 0) return count < 0 ? -1 : 0;
    snprintf(name, 256, "%.255s", buffer + 19);
    return 1;
}

enum { LISTING_MAX = 256 };
static char listing_read[LISTING_MAX][256];

static int listing(const char *directory, int count, const char *go) {
    int fd = open(directory, O_RDONLY | O_DIRECTORY), read_count = 0, got;
    if (fd < 0) return fail("open the directory");
    while (read_count < count && (got = listing_next(fd, listing_read[read_count])) == 1) ++read_count;
    dprintf(1, "read %d, ready\n", read_count);
    while (access(go, F_OK)) pause_ms(10);
    while (read_count < LISTING_MAX && (got = listing_next(fd, listing_read[read_count])) == 1) ++read_count;
    if (got < 0) return fail("getdents");
    DIR *names = opendir(directory);
    if (!names) return fail("opendir");
    int wrong = 0, total = 0;
    for (struct dirent *entry; (entry = readdir(names));) {
        int seen = 0;
        for (int at = 0; at < read_count; ++at) seen += !strcmp(listing_read[at], entry->d_name);
        if (seen != 1) dprintf(1, "listing: %s read %d times\n", entry->d_name, seen), wrong = 1;
        ++total;
    }
    closedir(names);
    if (total != read_count) dprintf(1, "listing: %d read, %d names\n", read_count, total), wrong = 1;
    if (!wrong) dprintf(1, "listing kept\n");
    return wrong;
}

int main(int argc, char **argv) {
    last_ns = monotonic_ns();
    if (argc == 2 && !strcmp(argv[1], "lazy-readers")) return lazy_readers();
    if (argc == 3 && !strcmp(argv[1], "counter")) return counter(atoi(argv[2]));
    if (argc == 3 && !strcmp(argv[1], "peer-clock")) return peer_clock(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "wall")) return wall(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "clock-now")) return clock_now(argv[2]);
    if (argc == 4 && !strcmp(argv[1], "open-file")) return open_file(argv[2], argv[3]);
    if (argc == 3 && !strcmp(argv[1], "state")) return state(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "signal")) return signal_frame(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "names")) return names(atoi(argv[2]));
    if (argc == 3 && !strcmp(argv[1], "mapped")) return mapped(argv[2]);
    if (argc == 4 && !strcmp(argv[1], "mapped-ro")) return mapped_ro(argv[2], argv[3]);
    if (argc == 3 && !strcmp(argv[1], "shm")) return shm(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "sysv")) return sysv(argv[2]);
    if (argc == 4 && !strcmp(argv[1], "locks")) return locks(argv[2], argv[3]);
    if (argc == 4 && !strcmp(argv[1], "pipe-capacity")) return pipe_capacity(argv[2], atoi(argv[3]));
    if (argc == 3 && !strcmp(argv[1], "pipe-slots")) return pipe_slots(argv[2]);
    if (argc == 4 && !strcmp(argv[1], "fork-later")) return fork_later(argv[2], argv[3]);
    if (argc == 2 && !strcmp(argv[1], "exit-held")) return exit_held();
    if (argc == 3 && !strcmp(argv[1], "limits")) return limits(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "limits-prlimit")) return limits_prlimit(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "limits-none")) return limits_none(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "limits-zero")) return limits_zero(argv[2]);
    if (argc == 5 && !strcmp(argv[1], "listing")) return listing(argv[2], atoi(argv[3]), argv[4]);
    if (argc == 3 && !strcmp(argv[1], "protnone")) return protnone(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "kept-twice")) return kept_twice(argv[2]);
    dprintf(2, "usage: snapshot counter N | snapshot lazy-readers | snapshot state GO_FILE | snapshot signal GO_FILE | snapshot names N |"
               " snapshot mapped FILE | snapshot shm GO_FILE | snapshot pipe-capacity GO_FILE SIZE |"
               " snapshot pipe-slots GO_FILE\n");
    return 2;
}
