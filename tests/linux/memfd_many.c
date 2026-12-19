/* Thousands of memfds made by one process, sent to another with SCM_RIGHTS and mapped shared by
   both, all open at once: Wine's server makes a memfd for every section a Windows program creates
   and hands it to the program so, and Chromium (Electron) makes thousands of them while it loads a
   page. Linux bounds them by RLIMIT_NOFILE and fs.file-max alone, nothing an instance's tables
   may stop short of.

   The count is the smaller of MEMFDS and a third of RLIMIT_NOFILE's hard limit (a process whose
   files share one host process holds them more than once there). Self-checking; the native
   kernel is its oracle. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

enum { MEMFDS = 10000, BATCH = 200 };

static int failed;

#define CHECK(condition, ...)                                                                      \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            printf(__VA_ARGS__);                                                                   \
            printf(" (errno %d %s)\n", errno, strerror(errno));                                    \
            failed = 1;                                                                            \
        }                                                                                          \
    } while (0)

static int send_fds(int sock, const int *fds, int count) {
    char byte = 'm';
    struct iovec iov = {&byte, 1};
    union {
        char buf[CMSG_SPACE(BATCH * sizeof(int))];
        struct cmsghdr align;
    } u;
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf,
                         .msg_controllen = CMSG_SPACE(count * sizeof(int))};
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(count * sizeof(int));
    memcpy(CMSG_DATA(cmsg), fds, count * sizeof(int));
    return sendmsg(sock, &msg, 0) == 1 ? 0 : -1;
}

static int receive_fds(int sock, int *fds, int count) {
    char byte;
    struct iovec iov = {&byte, 1};
    union {
        char buf[CMSG_SPACE(BATCH * sizeof(int))];
        struct cmsghdr align;
    } u;
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof(u.buf)};
    if (recvmsg(sock, &msg, 0) != 1) return -1;
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    if (!cmsg || cmsg->cmsg_type != SCM_RIGHTS || cmsg->cmsg_len != CMSG_LEN(count * sizeof(int))) {
        errno = msg.msg_flags & MSG_CTRUNC ? EMFILE : EPROTO;
        return -1;
    }
    memcpy(fds, CMSG_DATA(cmsg), count * sizeof(int));
    return 0;
}

// The memfds: made here, sent to a child, which maps each shared, checks what this process wrote
// and writes its answer, which this process then reads.
static void memfds_in_flight(int memfds) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair)) {
        CHECK(0, "socketpair");
        return;
    }
    int *fds = calloc(memfds, sizeof(int));
    for (int i = 0; i < memfds; ++i) {
        fds[i] = (int)syscall(SYS_memfd_create, "nofile_many", 0);
        if (fds[i] < 0) {
            CHECK(0, "memfd_create %d of %d", i, memfds);
            return;
        }
        uint32_t mark = 0x51000000u + (uint32_t)i;
        if (ftruncate(fds[i], 4096) || pwrite(fds[i], &mark, sizeof(mark), 0) != sizeof(mark)) {
            CHECK(0, "memfd %d: ftruncate/pwrite", i);
            return;
        }
    }
    pid_t child = fork();
    if (!child) {
        close(pair[0]);
        for (int i = 0; i < memfds; ++i) close(fds[i]); // the ones it receives are its only ones
        int *got = calloc(memfds, sizeof(int));
        uint32_t **maps = calloc(memfds, sizeof(*maps));
        for (int at = 0; at < memfds; at += BATCH) {
            int n = memfds - at < BATCH ? memfds - at : BATCH;
            if (receive_fds(pair[1], got + at, n)) {
                printf("child: recvmsg of memfds %d..%d: %s\n", at, at + n - 1, strerror(errno));
                _exit(1);
            }
        }
        for (int i = 0; i < memfds; ++i) {
            maps[i] = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, got[i], 0);
            if (maps[i] == MAP_FAILED) {
                printf("child: mmap of memfd %d (fd %d): %s\n", i, got[i], strerror(errno));
                _exit(1);
            }
            if (*maps[i] != 0x51000000u + (uint32_t)i) {
                printf("child: memfd %d holds %#x\n", i, *maps[i]);
                _exit(1);
            }
            *maps[i] = 0x52000000u + (uint32_t)i;
        }
        char done = 'd';
        if (write(pair[1], &done, 1) != 1) _exit(1);
        // Everything stays open and mapped until the parent has looked.
        if (read(pair[1], &done, 1) != 1) _exit(1);
        _exit(0);
    }
    close(pair[1]);
    for (int at = 0; at < memfds && !failed; at += BATCH) {
        int n = memfds - at < BATCH ? memfds - at : BATCH;
        CHECK(!send_fds(pair[0], fds + at, n), "sendmsg of memfds %d..%d", at, at + n - 1);
    }
    char done = 0;
    if (!failed) CHECK(read(pair[0], &done, 1) == 1 && done == 'd', "the child did not map the memfds");
    for (int i = 0; i < memfds && !failed && done == 'd'; ++i) {
        uint32_t mark = 0;
        CHECK(pread(fds[i], &mark, sizeof(mark), 0) == sizeof(mark) && mark == 0x52000000u + (uint32_t)i,
              "memfd %d: the child's write is not there (%#x)", i, mark);
    }
    if (write(pair[0], "x", 1) != 1) CHECK(0, "release the child");
    close(pair[0]);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
          "child status %#x", status);
    for (int i = 0; i < memfds; ++i) close(fds[i]);
    free(fds);
}

int main(void) {
    struct rlimit limit;
    if (getrlimit(RLIMIT_NOFILE, &limit)) return perror("getrlimit"), 1;
    if (limit.rlim_max < 3 * 1024) {
        printf("memfd_many skipped: RLIMIT_NOFILE's hard limit is %llu\n", (unsigned long long)limit.rlim_max);
        return 0;
    }
    limit.rlim_cur = limit.rlim_max;
    if (setrlimit(RLIMIT_NOFILE, &limit)) return perror("setrlimit to the hard limit"), 1;
    int memfds = (int)(limit.rlim_max / 3) < MEMFDS ? (int)(limit.rlim_max / 3) : MEMFDS;
    memfds_in_flight(memfds);
    if (!failed) printf("memfd_many ok (%d memfds)\n", memfds);
    return failed;
}
