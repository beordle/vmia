// Guest microbenchmarks for tests/perf/bench.py: one operation per case, repeated in a loop for a
// time budget, timed in the guest so that the startup of whatever runs the program is not in the
// number. Prints one line per case:
//
//   CASE NS_PER_OP OPS
//
//   micro [-b BUDGET_MS] [-d WORK_DIR] [-x HELLO] [-t TREE] CASE...
//   micro -m TREE
//
// BUDGET_MS (default 200) is how long the measured loop runs. The count is found by doubling a
// batch until it takes a tenth of the budget (the doubling is the warmup); the measured loop then
// runs as many operations as fit the budget at that rate. WORK_DIR (default .) is where the I/O
// cases make their files; HELLO is the program the exec cases start (hello.c), which they run as
// "hello -q" so that it prints nothing. TREE (default /bench/tree) is the tree io.walk-image walks,
// which `micro -m TREE` makes beforehand: the tree io.walk makes for itself, in a root that does
// not change while the case runs.
//
// An "operation" is what the case's table entry says: one system call round trip, one fork and
// wait, one 1 MiB chunk of a file, one directory entry. The harness reports ns per operation.

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <linux/futex.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

static const char *work_dir = ".";
static const char *hello_path = "hello";
static const char *tree_path = "/bench/tree";

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static void die(const char *what) {
    fprintf(stderr, "micro: %s: %s\n", what, strerror(errno));
    exit(1);
}

#define CHECK(expr) do { if ((expr) < 0) die(#expr); } while (0)

static void write_all(int fd, const void *data, size_t size) {
    const char *p = data;
    while (size) {
        ssize_t n = write(fd, p, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) die("write");
        p += n;
        size -= (size_t)n;
    }
}

static void read_all(int fd, void *data, size_t size) {
    char *p = data;
    while (size) {
        ssize_t n = read(fd, p, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) die("read");
        p += n;
        size -= (size_t)n;
    }
}

// A case: `setup` prepares state once (and may start a helper process or thread), `run` does
// `count` operations, `teardown` ends what setup started. `per_op` is how many reported operations
// one counted operation is (the directory walk counts entries).
typedef struct Case {
    const char *name;
    void (*setup)(void);
    void (*run)(uint64_t count);
    void (*teardown)(void);
    uint64_t per_op;
} Case;

static uint64_t sink;

// probe.spin: fixed arithmetic, for the harness's noise probe (run natively only).
static void run_spin(uint64_t count) {
    uint64_t x = sink | 1;
    for (uint64_t i = 0; i < count; ++i) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
    }
    sink = x;
}

static void run_getpid(uint64_t count) {
    for (uint64_t i = 0; i < count; ++i) sink += (uint64_t)syscall(SYS_getpid);
}

static void run_clock(uint64_t count) {
    struct timespec t;
    for (uint64_t i = 0; i < count; ++i) {
        clock_gettime(CLOCK_MONOTONIC, &t);
        sink += (uint64_t)t.tv_nsec;
    }
}

static int pipe_fds[2], back_fds[2];
static pid_t helper = -1;

static void setup_pipe(void) { CHECK(pipe(pipe_fds)); }

static void run_pipe_rw(uint64_t count) {
    char byte = 1;
    for (uint64_t i = 0; i < count; ++i) {
        write_all(pipe_fds[1], &byte, 1);
        read_all(pipe_fds[0], &byte, 1);
    }
}

static void teardown_pipe(void) {
    close(pipe_fds[0]);
    close(pipe_fds[1]);
}

static void end_helper(void) {
    int status;
    if (helper > 0 && waitpid(helper, &status, 0) < 0) die("waitpid");
    if (helper > 0 && (!WIFEXITED(status) || WEXITSTATUS(status))) {
        fprintf(stderr, "micro: helper failed\n");
        exit(1);
    }
    helper = -1;
}

// A child that answers every byte on pipe_fds with one on back_fds until EOF.
static void setup_pingpong(void) {
    CHECK(pipe(pipe_fds));
    CHECK(pipe(back_fds));
    CHECK(helper = fork());
    if (!helper) {
        close(pipe_fds[1]);
        close(back_fds[0]);
        char byte;
        while (read(pipe_fds[0], &byte, 1) == 1)
            if (write(back_fds[1], &byte, 1) != 1) _exit(1);
        _exit(0);
    }
    close(pipe_fds[0]);
    close(back_fds[1]);
}

static void run_pingpong(uint64_t count) {
    char byte = 1;
    for (uint64_t i = 0; i < count; ++i) {
        write_all(pipe_fds[1], &byte, 1);
        read_all(back_fds[0], &byte, 1);
    }
}

static void teardown_pingpong(void) {
    close(pipe_fds[1]);
    end_helper();
    close(back_fds[0]);
}

// Two threads hand a token back and forth through one futex word: 0 is the main thread's turn,
// 1 the partner's, 2 tells the partner to stop.
static _Atomic uint32_t turn;
static pthread_t partner;

static void futex_wait(uint32_t expected) {
    while (atomic_load(&turn) == expected) syscall(SYS_futex, &turn, FUTEX_WAIT_PRIVATE, expected, NULL, NULL, 0);
}

static void futex_set(uint32_t value) {
    atomic_store(&turn, value);
    syscall(SYS_futex, &turn, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
}

static void *partner_main(void *unused) {
    (void)unused;
    for (;;) {
        futex_wait(0);
        if (atomic_load(&turn) == 2) return NULL;
        futex_set(0);
    }
}

static void setup_futex(void) {
    atomic_store(&turn, 0);
    if (pthread_create(&partner, NULL, partner_main, NULL)) die("pthread_create");
}

static void run_futex(uint64_t count) {
    for (uint64_t i = 0; i < count; ++i) {
        futex_set(1);
        futex_wait(1);
    }
}

static void teardown_futex(void) {
    futex_set(2);
    pthread_join(partner, NULL);
}

static void wait_child(pid_t pid) {
    int status;
    if (waitpid(pid, &status, 0) != pid) die("waitpid");
    if (!WIFEXITED(status) || WEXITSTATUS(status)) {
        fprintf(stderr, "micro: child failed (status %#x)\n", status);
        exit(1);
    }
}

static void run_fork(uint64_t count) {
    for (uint64_t i = 0; i < count; ++i) {
        pid_t pid = fork();
        if (pid < 0) die("fork");
        if (!pid) _exit(0);
        wait_child(pid);
    }
}

static void run_fork_exec(uint64_t count) {
    char *argv[] = {(char *)hello_path, "-q", NULL};
    for (uint64_t i = 0; i < count; ++i) {
        pid_t pid = fork();
        if (pid < 0) die("fork");
        if (!pid) {
            execve(hello_path, argv, environ);
            _exit(127);
        }
        wait_child(pid);
    }
}

static void run_spawn(uint64_t count) {
    char *argv[] = {(char *)hello_path, "-q", NULL};
    for (uint64_t i = 0; i < count; ++i) {
        pid_t pid;
        errno = posix_spawn(&pid, hello_path, NULL, NULL, argv, environ);
        if (errno) die("posix_spawn");
        wait_child(pid);
    }
}

static void *empty_thread(void *arg) { return arg; }

static void run_thread(uint64_t count) {
    for (uint64_t i = 0; i < count; ++i) {
        pthread_t thread;
        if (pthread_create(&thread, NULL, empty_thread, NULL)) die("pthread_create");
        pthread_join(thread, NULL);
    }
}

static void run_mmap(uint64_t count) {
    for (uint64_t i = 0; i < count; ++i) {
        void *p = mmap(NULL, 64 << 10, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) die("mmap");
        munmap(p, 64 << 10);
    }
}

// One operation is one page touched for the first time, in 64 MiB mappings.
enum { FAULT_REGION = 64 << 20, PAGE = 4096 };

static void run_fault(uint64_t count) {
    while (count) {
        uint64_t pages = count < FAULT_REGION / PAGE ? count : FAULT_REGION / PAGE;
        char *p = mmap(NULL, FAULT_REGION, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) die("mmap");
        for (uint64_t i = 0; i < pages; ++i) p[i * PAGE] = 1;
        munmap(p, FAULT_REGION);
        count -= pages;
    }
}

// File cases: one operation is a 1 MiB chunk of a 64 MiB file, written or read in place.
enum { CHUNK = 1 << 20, FILE_CHUNKS = 64 };
static char *chunk;
static int file_fd = -1;
static char file_path[4096];

static void open_file(int create) {
    snprintf(file_path, sizeof(file_path), "%s/micro-io.%d", work_dir, (int)getpid());
    chunk = malloc(CHUNK);
    if (!chunk) die("malloc");
    memset(chunk, 0x5a, CHUNK);
    CHECK(file_fd = open(file_path, O_RDWR | O_CREAT | O_TRUNC, 0600));
    if (create)
        for (int i = 0; i < FILE_CHUNKS; ++i) write_all(file_fd, chunk, CHUNK);
}

static void setup_write(void) { open_file(0); }
static void setup_read(void) { open_file(1); }

static void run_write(uint64_t count) {
    for (uint64_t i = 0; i < count; ++i) {
        ssize_t n = pwrite(file_fd, chunk, CHUNK, (off_t)(i % FILE_CHUNKS) * CHUNK);
        if (n != CHUNK) die("pwrite");
    }
}

static void run_read(uint64_t count) {
    for (uint64_t i = 0; i < count; ++i) {
        ssize_t n = pread(file_fd, chunk, CHUNK, (off_t)(i % FILE_CHUNKS) * CHUNK);
        if (n != CHUNK) die("pread");
        sink += (unsigned char)chunk[i & (CHUNK - 1)];
    }
}

static void teardown_file(void) {
    close(file_fd);
    unlink(file_path);
    free(chunk);
}

// Small files: one operation is one file's life: create, close, stat, open, close, unlink, done
// in batches as a build or an unpacker does (all created, then all stat'ed, ...).
enum { BATCH = 100 };
static char dir_path[4096];

static void make_dir(const char *kind) {
    snprintf(dir_path, sizeof(dir_path), "%s/micro-%s.%d", work_dir, kind, (int)getpid());
    CHECK(mkdir(dir_path, 0700));
}

static void setup_small(void) { make_dir("files"); }

static void run_small(uint64_t count) {
    char name[4200];
    struct stat st;
    for (uint64_t done = 0; done < count; done += BATCH) {
        uint64_t n = count - done < BATCH ? count - done : BATCH;
        for (uint64_t i = 0; i < n; ++i) {
            snprintf(name, sizeof(name), "%s/f%llu", dir_path, (unsigned long long)i);
            int fd = open(name, O_WRONLY | O_CREAT | O_EXCL, 0600);
            if (fd < 0) die("open create");
            close(fd);
        }
        for (uint64_t i = 0; i < n; ++i) {
            snprintf(name, sizeof(name), "%s/f%llu", dir_path, (unsigned long long)i);
            CHECK(stat(name, &st));
            int fd = open(name, O_RDONLY);
            if (fd < 0) die("open");
            close(fd);
        }
        for (uint64_t i = 0; i < n; ++i) {
            snprintf(name, sizeof(name), "%s/f%llu", dir_path, (unsigned long long)i);
            CHECK(unlink(name));
        }
    }
}

static void teardown_small(void) { rmdir(dir_path); }

// Directory walk: a tree of WALK_DIRS directories of WALK_FILES files; one operation is one entry
// visited (nftw stats each).
enum { WALK_DIRS = 200, WALK_FILES = 10, WALK_ENTRIES = 1 + WALK_DIRS * (1 + WALK_FILES) };
static uint64_t visited;

// The tree's directories and files below `root`, which exists.
static void make_tree(const char *root) {
    char name[4300];
    for (int d = 0; d < WALK_DIRS; ++d) {
        snprintf(name, sizeof(name), "%s/d%d", root, d);
        CHECK(mkdir(name, 0700));
        for (int f = 0; f < WALK_FILES; ++f) {
            snprintf(name, sizeof(name), "%s/d%d/f%d", root, d, f);
            int fd = open(name, O_WRONLY | O_CREAT, 0600);
            if (fd < 0) die("open");
            close(fd);
        }
    }
}

static void setup_walk(void) {
    make_dir("tree");
    make_tree(dir_path);
}

// io.walk-image: the same walk of a tree made beforehand (micro -m), which stays.
static void setup_walk_image(void) { snprintf(dir_path, sizeof(dir_path), "%s", tree_path); }

static int visit(const char *path, const struct stat *st, int type, struct FTW *ftw) {
    (void)path, (void)st, (void)type, (void)ftw;
    ++visited;
    return 0;
}

static void run_walk(uint64_t count) {
    for (uint64_t i = 0; i < count; ++i) {
        visited = 0;
        CHECK(nftw(dir_path, visit, 32, FTW_PHYS));
        if (visited != WALK_ENTRIES) {
            fprintf(stderr, "micro: walk visited %llu entries\n", (unsigned long long)visited);
            exit(1);
        }
    }
}

// io.walk-mt: WALK_THREADS threads walk the same tree at once; one operation is one entry of one
// walk, so a runtime whose lookups do not serialize reports a quarter of io.walk's time.
// io.walk-mt-image: the same of the tree made beforehand (io.walk-image's).
enum { WALK_THREADS = 4 };
static _Thread_local uint64_t visited_here;

static int visit_here(const char *path, const struct stat *st, int type, struct FTW *ftw) {
    (void)path, (void)st, (void)type, (void)ftw;
    ++visited_here;
    return 0;
}

static void *walker(void *count) {
    for (uint64_t i = 0; i < (uint64_t)(uintptr_t)count; ++i) {
        visited_here = 0;
        CHECK(nftw(dir_path, visit_here, 32, FTW_PHYS));
        if (visited_here != WALK_ENTRIES) {
            fprintf(stderr, "micro: walk visited %llu entries\n", (unsigned long long)visited_here);
            exit(1);
        }
    }
    return NULL;
}

static void run_walk_mt(uint64_t count) {
    pthread_t threads[WALK_THREADS];
    for (int i = 0; i < WALK_THREADS; ++i)
        if (pthread_create(&threads[i], NULL, walker, (void *)(uintptr_t)count)) die("pthread_create");
    for (int i = 0; i < WALK_THREADS; ++i) pthread_join(threads[i], NULL);
}

static int remove_entry(const char *path, const struct stat *st, int type, struct FTW *ftw) {
    (void)st, (void)type, (void)ftw;
    return remove(path);
}

static void teardown_walk(void) { nftw(dir_path, remove_entry, 32, FTW_DEPTH | FTW_PHYS); }

// TCP on 127.0.0.1 between this process and a forked child.
static int listener = -1, conn = -1;
static struct sockaddr_in server_addr;

static void listen_loopback(void) {
    CHECK(listener = socket(AF_INET, SOCK_STREAM, 0));
    server_addr = (struct sockaddr_in){.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    CHECK(bind(listener, (struct sockaddr *)&server_addr, sizeof(server_addr)));
    socklen_t size = sizeof(server_addr);
    CHECK(getsockname(listener, (struct sockaddr *)&server_addr, &size));
    CHECK(listen(listener, 128));
}

static int connect_loopback(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) die("socket");
    CHECK(connect(fd, (struct sockaddr *)&server_addr, sizeof(server_addr)));
    int one = 1;
    CHECK(setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)));
    return fd;
}

// The child accepts connections and closes each at once, until the parent ends it.
static void setup_connect(void) {
    listen_loopback();
    CHECK(helper = fork());
    if (!helper) {
        for (;;) {
            int fd = accept(listener, NULL, NULL);
            if (fd < 0) _exit(1);
            close(fd);
        }
    }
}

static void run_connect(uint64_t count) {
    char byte;
    for (uint64_t i = 0; i < count; ++i) {
        int fd = connect_loopback();
        // The peer's close: the whole connection was set up and torn down.
        if (read(fd, &byte, 1) != 0) die("connect read");
        close(fd);
    }
}

static void teardown_connect(void) {
    kill(helper, SIGKILL);
    int status;
    if (waitpid(helper, &status, 0) != helper) die("waitpid");
    helper = -1;
    close(listener);
}

// The child accepts one connection and serves it: 'e' mode echoes each byte, 's' mode reads
// everything and answers one byte at EOF.
static void serve_one(char mode) {
    listen_loopback();
    CHECK(helper = fork());
    if (!helper) {
        int fd = accept(listener, NULL, NULL);
        if (fd < 0) _exit(1);
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        static char buffer[1 << 16];
        ssize_t n;
        while ((n = read(fd, buffer, mode == 'e' ? 1 : sizeof(buffer))) > 0)
            if (mode == 'e' && write(fd, buffer, 1) != 1) _exit(1);
        if (n < 0) _exit(1);
        if (mode == 's' && write(fd, "k", 1) != 1) _exit(1);
        _exit(0);
    }
    close(listener);
    conn = connect_loopback();
}

static void setup_latency(void) { serve_one('e'); }
static void setup_stream(void) {
    serve_one('s');
    chunk = malloc(CHUNK);
    if (!chunk) die("malloc");
    memset(chunk, 0x33, CHUNK);
}

static void run_latency(uint64_t count) {
    char byte = 1;
    for (uint64_t i = 0; i < count; ++i) {
        write_all(conn, &byte, 1);
        read_all(conn, &byte, 1);
    }
}

// One operation is 1 MiB sent in 64 KiB writes. The data still in flight when the loop ends is
// small next to the budget's worth (socket buffers are a few MiB at most).
static void run_stream(uint64_t count) {
    for (uint64_t i = 0; i < count; ++i)
        for (int part = 0; part < 16; ++part) write_all(conn, chunk + part * (CHUNK / 16), CHUNK / 16);
}

static void teardown_stream_or_latency(void) {
    shutdown(conn, SHUT_WR);
    char byte;
    while (read(conn, &byte, 1) > 0) {}
    close(conn);
    end_helper();
    free(chunk);
    chunk = NULL;
}

static const Case cases[] = {
    {"probe.spin", NULL, run_spin, NULL, 1},
    {"sys.getpid", NULL, run_getpid, NULL, 1},
    {"sys.pipe-rw", setup_pipe, run_pipe_rw, teardown_pipe, 1},
    {"sys.pipe-pingpong", setup_pingpong, run_pingpong, teardown_pingpong, 1},
    {"sys.clock-gettime", NULL, run_clock, NULL, 1},
    {"sys.futex", setup_futex, run_futex, teardown_futex, 1},
    {"proc.fork-exit-wait", NULL, run_fork, NULL, 1},
    {"proc.fork-exec", NULL, run_fork_exec, NULL, 1},
    {"proc.posix-spawn", NULL, run_spawn, NULL, 1},
    {"proc.thread", NULL, run_thread, NULL, 1},
    {"mem.mmap-munmap", NULL, run_mmap, NULL, 1},
    {"mem.page-fault", NULL, run_fault, NULL, 1},
    {"io.write", setup_write, run_write, teardown_file, 1},
    {"io.read", setup_read, run_read, teardown_file, 1},
    {"io.small-files", setup_small, run_small, teardown_small, 1},
    {"io.walk", setup_walk, run_walk, teardown_walk, WALK_ENTRIES},
    {"io.walk-image", setup_walk_image, run_walk, NULL, WALK_ENTRIES},
    {"io.walk-mt", setup_walk, run_walk_mt, teardown_walk, WALK_ENTRIES * WALK_THREADS},
    {"io.walk-mt-image", setup_walk_image, run_walk_mt, NULL, WALK_ENTRIES * WALK_THREADS},
    {"net.tcp-connect", setup_connect, run_connect, teardown_connect, 1},
    {"net.tcp-latency", setup_latency, run_latency, teardown_stream_or_latency, 1},
    {"net.tcp-throughput", setup_stream, run_stream, teardown_stream_or_latency, 1},
};

static void measure(const Case *c, uint64_t budget_ns) {
    if (c->setup) c->setup();
    // Warmup and calibration: double a batch until it takes a tenth of the budget.
    uint64_t batch = 1, took;
    for (;;) {
        uint64_t start = now_ns();
        c->run(batch);
        took = now_ns() - start;
        if (took >= budget_ns / 10 || batch >= (UINT64_C(1) << 40)) break;
        batch *= 2;
    }
    uint64_t count = (uint64_t)((double)batch * (double)budget_ns / (double)(took ? took : 1));
    if (count < 1) count = 1;
    uint64_t start = now_ns();
    c->run(count);
    took = now_ns() - start;
    if (c->teardown) c->teardown();
    uint64_t ops = count * c->per_op;
    printf("%s %.3f %llu\n", c->name, (double)took / (double)ops, (unsigned long long)ops);
    fflush(stdout);
}

int main(int argc, char **argv) {
    uint64_t budget_ms = 200;
    int option;
    while ((option = getopt(argc, argv, "b:d:x:t:m:")) != -1) {
        switch (option) {
        case 'b': budget_ms = strtoull(optarg, NULL, 10); break;
        case 'd': work_dir = optarg; break;
        case 'x': hello_path = optarg; break;
        case 't': tree_path = optarg; break;
        case 'm':
            if (mkdir(optarg, 0755)) die("mkdir");
            make_tree(optarg);
            return 0;
        default: return 2;
        }
    }
    if (optind == argc) {
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) puts(cases[i].name);
        return 0;
    }
    for (int i = optind; i < argc; ++i) {
        const Case *found = NULL;
        for (size_t j = 0; j < sizeof(cases) / sizeof(cases[0]); ++j)
            if (!strcmp(cases[j].name, argv[i])) found = &cases[j];
        if (!found) {
            fprintf(stderr, "micro: unknown case %s\n", argv[i]);
            return 2;
        }
        measure(found, budget_ms * 1000000u);
    }
    return 0;
}
