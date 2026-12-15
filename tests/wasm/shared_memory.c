// Shared mappings between processes and the kernel (host/wasm/memory.h, "Shared mappings"): a memfd
// mapped MAP_SHARED, written through the mapping and through write(2), in one process and across a
// fork and an SCM_RIGHTS; shared anonymous memory across a fork; mremap of a shared mapping; a sparse
// memfd of a TiB, which holds only what was written (core/fs/tmpfs.c, resize: a WebAssembly object
// takes its whole capacity when it is made). Prints one line per check; native Linux is the answer
// (tests/wasm/run.sh compares).
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

enum { SIZE = 3 * 4096 };

static void check(const char *name, int ok) { printf("%s: %s\n", name, ok ? "ok" : "FAILED"); }

static void wait_byte(int fd) {
    char c;
    if (read(fd, &c, 1) != 1) _exit(3);
}

static void post_byte(int fd) {
    if (write(fd, "x", 1) != 1) _exit(3);
}

static int send_fd(int socket, int fd) {
    char byte = 0, control[CMSG_SPACE(sizeof(int))] = {0};
    struct iovec vector = {&byte, 1};
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control)};
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(header), &fd, sizeof(int));
    return sendmsg(socket, &message, 0) == 1 ? 0 : -1;
}

static int receive_fd(int socket) {
    char byte, control[CMSG_SPACE(sizeof(int))];
    struct iovec vector = {&byte, 1};
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control)};
    if (recvmsg(socket, &message, 0) != 1) return -1;
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    int fd;
    if (!header || header->cmsg_type != SCM_RIGHTS) return -1;
    memcpy(&fd, CMSG_DATA(header), sizeof(int));
    return fd;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    int fd = memfd_create("pool", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, SIZE)) return 1;
    unsigned char *map = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) return 2;

    // One process: the mapping and the file are one.
    memcpy(map + 4096, "through the mapping", 20);
    char text[32] = {0};
    check("read sees the mapping", pread(fd, text, 20, 4096) == 20 && !strcmp(text, "through the mapping"));
    check("mapping sees write", pwrite(fd, "written", 8, 8000) == 8 && !strcmp((char *)map + 8000, "written"));

    // A child writes, the parent sees; they take turns 200 times on one counter.
    int to_child[2], to_parent[2];
    if (pipe(to_child) || pipe(to_parent)) return 4;
    volatile uint32_t *counter = (uint32_t *)(map + 100);
    *counter = 0;
    pid_t child = fork();
    if (child < 0) { perror("fork"); return 8; }
    if (!child) {
        strcpy((char *)map + 200, "from the child");
        post_byte(to_parent[1]);
        for (int i = 0; i < 100; ++i) {
            wait_byte(to_child[0]);
            *counter += 1;
            post_byte(to_parent[1]);
        }
        _exit(0);
    }
    wait_byte(to_parent[0]);
    check("parent sees the child's write", !strcmp((char *)map + 200, "from the child"));
    for (int i = 0; i < 100; ++i) {
        *counter += 1;
        post_byte(to_child[1]);
        wait_byte(to_parent[0]);
    }
    int status;
    waitpid(child, &status, 0);
    check("taking turns", *counter == 200);

    // Shared anonymous memory across a fork.
    volatile uint32_t *anonymous = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    *anonymous = 1;
    child = fork();
    if (child < 0) { perror("fork"); return 8; }
    if (!child) {
        *anonymous = 42;
        _exit(0);
    }
    waitpid(child, &status, 0);
    check("shared anonymous memory", *anonymous == 42);

    // A file sent to an unrelated process (forked before the file existed), which maps and writes it.
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) return 5;
    child = fork();
    if (child < 0) { perror("fork"); return 8; }
    if (!child) {
        int received = receive_fd(pair[1]);
        unsigned char *view = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, received, 0);
        if (received < 0 || view == MAP_FAILED) _exit(1);
        int ok = !strcmp((char *)view + 4096, "through the mapping");
        strcpy((char *)view + 12000, "from the receiver");
        munmap(view, SIZE);
        post_byte(pair[1]);
        _exit(ok ? 0 : 1);
    }
    int sent = memfd_create("sent", 0);
    if (sent < 0 || ftruncate(sent, SIZE)) return 6;
    unsigned char *mine = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, sent, 0);
    strcpy((char *)mine + 4096, "through the mapping");
    send_fd(pair[0], sent);
    wait_byte(pair[0]);
    waitpid(child, &status, 0);
    check("receiver saw the sender", WIFEXITED(status) && !WEXITSTATUS(status));
    check("sender sees the receiver", !strcmp((char *)mine + 12000, "from the receiver"));
    memset(text, 0, sizeof(text));
    check("read sees the receiver", pread(sent, text, 18, 12000) == 18 && !strcmp(text, "from the receiver"));

    // mremap keeps what a shared mapping maps.
    unsigned char *moved = mremap(map, SIZE, 2 * SIZE, MREMAP_MAYMOVE);
    check("mremap keeps the bytes", moved != MAP_FAILED && !strcmp((char *)moved + 200, "from the child"));
    if (ftruncate(fd, 2 * SIZE)) return 7;
    strcpy((char *)moved + SIZE + 10, "grown");
    memset(text, 0, sizeof(text));
    check("the grown part is the file", pread(fd, text, 6, SIZE + 10) == 6 && !strcmp(text, "grown"));

    // A file's size is not what its object holds: a TiB, of which a few bytes are written.
    int sparse = memfd_create("sparse", MFD_CLOEXEC);
    struct stat stats;
    static char zeros[4096], got[4096];
    check("a sparse file of a TiB", sparse >= 0 && !ftruncate(sparse, 1LL << 40) && !fstat(sparse, &stats) &&
                                         stats.st_size == 1LL << 40);
    memset(got, 1, sizeof(got));
    check("its middle reads as zero", pread(sparse, got, sizeof(got), 1LL << 39) == (ssize_t)sizeof(got) &&
                                          !memcmp(got, zeros, sizeof(got)));
    memset(got, 1, sizeof(got));
    check("its end reads as zero", pread(sparse, got, sizeof(got), (1LL << 40) - 4096) == (ssize_t)sizeof(got) &&
                                       !memcmp(got, zeros, sizeof(got)));
    memset(got, 1, sizeof(got));
    check("a write near its start reads back", pwrite(sparse, "near", 4, 5000) == 4 &&
                                                   pread(sparse, got, 4104, 1000) == 4104 && !memcmp(got + 4000, "near", 4) &&
                                                   !memcmp(got, zeros, 4000) && !memcmp(got + 4004, zeros, 100));
    memset(got, 1, sizeof(got));
    check("what a shrink took reads as zero", !ftruncate(sparse, 5002) && !ftruncate(sparse, 1LL << 40) &&
                                                  pread(sparse, got, 8, 5000) == 8 && !memcmp(got, "ne\0\0\0\0\0\0", 8));
    return 0;
}
