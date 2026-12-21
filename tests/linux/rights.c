// SCM_RIGHTS of every kind of open file description a guest commonly passes, between two
// processes, whatever file system the root is (runtime/refactor/14-unix-sockets.md, section 6).
// Run by tests/linux/run.sh on the host kernel first and then under the worker with a host
// directory as the root, a rootfs pack (--root PACK), an overlay (--upper DIR), and by
// tests/wasm/run.sh on vmia.wasm:
//
//   rights DIRECTORY [FILE]
//              in DIRECTORY (writable; on the root's own file system) a regular file and a
//              pathname socket are made; FILE (default: this program, argv[0]) is an existing
//              file only read. A fork child receives, over a socketpair and over a connection to
//              the pathname socket: the regular file, FILE, DIRECTORY (once more with O_PATH), the
//              root directory read one entry into, both ends of a pipe, one end of another
//              socketpair, a memfd and an eventfd. Each side then reads, writes,
//              seeks and fstats through them; an open file description is one, so the offset and
//              the status flags one process changes the other sees. Then, with a second child,
//              directories that change while they travel: one read by both processes in turns
//              while names before and after the position are made and removed (each name that
//              stays is read once, by one of them), F_SETFL on it (O_DIRECTORY stays), one removed
//              before it is sent, one renamed by the receiver after its first send and sent again,
//              and both, a removed one and one read into, inherited by a program posix_spawn
//              starts (an exec's handoff); a rewind by the other holder after names were removed
//              (the reader reads on in the directory as it is since); and a live directory whose
//              name ends in " (deleted)". Prints "check NAME" for each group that held, the
//              status flags of directories ("directory-flags", "root-flags": the callers compare
//              these lines with Linux's), then PASSED or FAILED.
//   rights --inherited GONE LIVE AT
//              what posix_spawn starts: GONE a removed directory's descriptor, LIVE one at AT.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            printf("FAIL %s %d: %s (errno %d)\n", side, __LINE__, #condition, errno);              \
            fflush(stdout);                                                                        \
            failures++;                                                                            \
        }                                                                                          \
    } while (0)

static const char *side = "parent";

static void passed(const char *name, int before) {
    if (failures == before) printf("check %s\n", name);
    fflush(stdout);
}

static int send_fds(int socket, const int *fds, int count, char tag) {
    char control[CMSG_SPACE(sizeof(int) * 8)];
    memset(control, 0, sizeof(control));
    struct iovec vector = {&tag, 1};
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1, .msg_control = control,
                             .msg_controllen = CMSG_SPACE(sizeof(int) * (size_t)count)};
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(sizeof(int) * (size_t)count);
    memcpy(CMSG_DATA(header), fds, sizeof(int) * (size_t)count);
    ssize_t sent = sendmsg(socket, &message, 0);
    if (sent != 1) printf("FAIL %s: sendmsg of %d rights (tag %c): %s\n", side, count, tag, strerror(errno));
    return sent == 1 ? 0 : -1;
}

// The rights of one message, in order; -1 when it brought no other count.
static int receive_fds(int socket, int *fds, int count, char tag) {
    char control[CMSG_SPACE(sizeof(int) * 8)];
    char got = 0;
    struct iovec vector = {&got, 1};
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1, .msg_control = control,
                             .msg_controllen = sizeof(control)};
    ssize_t received = recvmsg(socket, &message, MSG_CMSG_CLOEXEC);
    if (received != 1 || got != tag) {
        printf("FAIL %s: recvmsg (tag %c): %zd %c %s\n", side, tag, received, got ? got : '-', strerror(errno));
        return -1;
    }
    int found = 0;
    for (struct cmsghdr *header = CMSG_FIRSTHDR(&message); header; header = CMSG_NXTHDR(&message, header)) {
        if (header->cmsg_level != SOL_SOCKET || header->cmsg_type != SCM_RIGHTS) continue;
        found = (int)((header->cmsg_len - CMSG_LEN(0)) / sizeof(int));
        if (found == count) memcpy(fds, CMSG_DATA(header), sizeof(int) * (size_t)count);
    }
    if (found != count || (message.msg_flags & MSG_CTRUNC)) {
        printf("FAIL %s: %d rights of %d (tag %c, flags %#x)\n", side, found, count, tag, message.msg_flags);
        return -1;
    }
    return 0;
}

static int wait_byte(int socket, char expected) {
    char got = 0;
    if (read(socket, &got, 1) != 1 || got != expected) {
        printf("FAIL %s: waited for %c, got %c (%s)\n", side, expected, got ? got : '-', strerror(errno));
        return -1;
    }
    return 0;
}

static off_t offset(int fd) { return lseek(fd, 0, SEEK_CUR); }

static int has_entry(int directory, const char *name) {
    char buffer[4096];
    int found = 0;
    if (lseek(directory, 0, SEEK_SET) != 0) return 0;
    for (;;) {
        long count = syscall(SYS_getdents64, directory, buffer, sizeof(buffer));
        if (count <= 0) break;
        for (long at = 0; at < count;) {
            // struct linux_dirent64: d_ino, d_off, d_reclen, d_type, d_name.
            unsigned short reclen;
            memcpy(&reclen, buffer + at + 16, sizeof(reclen));
            if (!strcmp(buffer + at + 19, name)) found = 1;
            at += reclen;
        }
    }
    return found;
}

enum { REGULAR, READONLY, FOLDER, PIPE_READ, PIPE_WRITE, SOCKET, MEMFD, EVENT, ROOT, LOCATOR, COUNT };

// One getdents of a buffer that holds the next entry and no other (the smallest that it fits, as
// two records take at least 48 bytes): the position moves past it alone.
static long one_entry(int directory) {
    char buffer[24 + 256];
    long count = -1;
    errno = EINVAL;
    for (size_t size = 24; size <= sizeof(buffer) && count < 0 && errno == EINVAL; size += 8)
        count = syscall(SYS_getdents64, directory, buffer, size);
    return count;
}

// The next entry's name, read alone (one_entry's buffer): 1, 0 at the end, -1 with errno.
static int next_name(int directory, char name[256]) {
    char buffer[24 + 256];
    long count = -1;
    errno = EINVAL;
    for (size_t size = 24; size <= sizeof(buffer) && count < 0 && errno == EINVAL; size += 8)
        count = syscall(SYS_getdents64, directory, buffer, size);
    if (count <= 0) return count < 0 ? -1 : 0;
    snprintf(name, 256, "%.255s", buffer + 19);
    return 1;
}

static void child(int pair, const char *socket_path, const char *file_name) {
    side = "child";
    int fds[COUNT];
    int named = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    memcpy(address.sun_path, socket_path, strlen(socket_path) + 1);
    CHECK(named >= 0 && connect(named, (struct sockaddr *)&address, sizeof(address)) == 0);
    // Over the socketpair: the regular file, the directory and the pipe; over the named socket
    // the rest, and the regular file once more.
    int first[5], second[6];
    if (receive_fds(pair, first, 5, 'A') || receive_fds(named, second, 6, 'B')) _exit(1);
    fds[REGULAR] = first[0], fds[FOLDER] = first[1], fds[PIPE_READ] = first[2], fds[PIPE_WRITE] = first[3];
    fds[ROOT] = first[4];
    fds[READONLY] = second[0], fds[SOCKET] = second[1], fds[MEMFD] = second[2], fds[EVENT] = second[3];
    int again = second[4];
    fds[LOCATOR] = second[5];
    off_t root_at;
    CHECK(read(pair, &root_at, sizeof(root_at)) == sizeof(root_at));
    wait_byte(pair, 'S'); // the parent printed what it did: the output's order is one

    int before = failures;
    struct stat status;
    char buffer[64] = {0};
    CHECK(fstat(fds[REGULAR], &status) == 0 && S_ISREG(status.st_mode) && status.st_size == 10);
    CHECK(offset(fds[REGULAR]) == 2); // where the parent left it
    CHECK(read(fds[REGULAR], buffer, 3) == 3 && !memcmp(buffer, "234", 3));
    CHECK(write(fds[REGULAR], "AB", 2) == 2);
    CHECK(offset(again) == 7); // the same description, by the other socket
    CHECK((fcntl(fds[REGULAR], F_GETFD) & FD_CLOEXEC) && (fcntl(again, F_GETFD) & FD_CLOEXEC));
    CHECK(fcntl(fds[REGULAR], F_SETFL, fcntl(fds[REGULAR], F_GETFL) | O_APPEND) == 0);
    struct stat other;
    CHECK(fstat(again, &other) == 0 && other.st_ino == status.st_ino && other.st_dev == status.st_dev);
    passed("child-regular", before);

    before = failures;
    CHECK(fstat(fds[READONLY], &status) == 0 && S_ISREG(status.st_mode));
    CHECK(offset(fds[READONLY]) == 100);
    char head[4];
    CHECK(read(fds[READONLY], head, 4) == 4);
    CHECK((fcntl(fds[READONLY], F_GETFL) & O_ACCMODE) == O_RDONLY);
    CHECK(write(fds[READONLY], "x", 1) == -1 && errno == EBADF);
    passed("child-readonly", before);

    before = failures;
    CHECK(fstat(fds[FOLDER], &status) == 0 && S_ISDIR(status.st_mode));
    CHECK(has_entry(fds[FOLDER], file_name));
    int opened = openat(fds[FOLDER], file_name, O_RDONLY);
    CHECK(opened >= 0 && pread(opened, buffer, 10, 0) == 10 && !memcmp(buffer, "01234AB789", 10));
    if (opened >= 0) close(opened);
    CHECK(mkdirat(fds[FOLDER], "made-by-child", 0755) == 0);
    passed("child-directory", before);

    before = failures;
    // The root directory, which the parent read one entry of: the same position, which moves for both.
    CHECK(fstat(fds[ROOT], &status) == 0 && S_ISDIR(status.st_mode));
    CHECK(offset(fds[ROOT]) == root_at);
    long got = one_entry(fds[ROOT]);
    CHECK(got > 0);
    CHECK(offset(fds[ROOT]) != root_at);
    CHECK(stat("/", &other) == 0 && other.st_ino == status.st_ino && other.st_dev == status.st_dev);
    passed("child-root", before);

    before = failures;
    // A directory opened with O_PATH stays one: a locator for *at calls, nothing to read.
    CHECK((fcntl(fds[LOCATOR], F_GETFL) & O_PATH) == O_PATH);
    CHECK(fstat(fds[LOCATOR], &status) == 0 && S_ISDIR(status.st_mode));
    CHECK(fstatat(fds[LOCATOR], file_name, &other, 0) == 0 && S_ISREG(other.st_mode));
    CHECK(one_entry(fds[LOCATOR]) == -1 && errno == EBADF);
    passed("child-path", before);

    before = failures;
    CHECK(fstat(fds[PIPE_READ], &status) == 0 && S_ISFIFO(status.st_mode));
    CHECK(read(fds[PIPE_READ], buffer, 5) == 5 && !memcmp(buffer, "parnt", 5));
    CHECK(write(fds[PIPE_WRITE], "child", 5) == 5);
    passed("child-pipe", before);

    before = failures;
    int type = 0;
    socklen_t length = sizeof(type);
    CHECK(fstat(fds[SOCKET], &status) == 0 && S_ISSOCK(status.st_mode));
    CHECK(getsockopt(fds[SOCKET], SOL_SOCKET, SO_TYPE, &type, &length) == 0 && type == SOCK_STREAM);
    CHECK(read(fds[SOCKET], buffer, 4) == 4 && !memcmp(buffer, "ping", 4));
    CHECK(write(fds[SOCKET], "pong", 4) == 4);
    passed("child-socket", before);

    before = failures;
    CHECK(fstat(fds[MEMFD], &status) == 0 && S_ISREG(status.st_mode) && status.st_size == 10);
    CHECK(offset(fds[MEMFD]) == 3);
    CHECK(read(fds[MEMFD], buffer, 2) == 2 && !memcmp(buffer, "fd", 2));
    CHECK(write(fds[MEMFD], "XY", 2) == 2);
    passed("child-memfd", before);

    before = failures;
    uint64_t value = 0;
    CHECK(read(fds[EVENT], &value, sizeof(value)) == sizeof(value) && value == 5);
    value = 7;
    CHECK(write(fds[EVENT], &value, sizeof(value)) == sizeof(value));
    passed("child-eventfd", before);

    CHECK(write(pair, "D", 1) == 1);
    // Wait until the parent has looked before the descriptions go with this process.
    wait_byte(pair, 'E');
    fflush(stdout);
    _exit(failures ? 1 : 0);
}


// ---- Directories that change while they travel ------------------------------------------------

enum { NAMES_PER_TURN = 7, STAYING = 30, MOVING = 20, MAX_READ = 256, STALE_NAMES = 40, STALE_READ = 12 };

typedef struct {
    int count;
    char names[NAMES_PER_TURN][64];
} Turn;

// Every name read, one getdents each, until the end: by both processes at once.
typedef struct {
    int count;
    char names[MAX_READ][64];
} Race;

static void read_race(int directory, Race *race) {
    char name[256];
    race->count = 0;
    for (int got; race->count < MAX_READ && (got = next_name(directory, name)) != 0;) {
        if (got < 0) {
            CHECK(got == 0);
            break;
        }
        snprintf(race->names[race->count++], sizeof(race->names[0]), "%.63s", name);
    }
}

// Up to NAMES_PER_TURN entries of `directory`, one getdents each.
static void read_turn(int directory, Turn *turn) {
    char name[256];
    turn->count = 0;
    while (turn->count < NAMES_PER_TURN) {
        int got = next_name(directory, name);
        if (got <= 0) {
            CHECK(got == 0);
            break;
        }
        snprintf(turn->names[turn->count++], sizeof(turn->names[0]), "%.63s", name);
    }
}

static int write_all(int fd, const void *data, size_t size) {
    return write(fd, data, size) == (ssize_t)size ? 0 : -1;
}

static int read_all(int fd, void *data, size_t size) {
    for (size_t done = 0; done < size;) {
        ssize_t got = read(fd, (char *)data + done, size - done);
        if (got <= 0) return -1;
        done += (size_t)got;
    }
    return 0;
}

static int is_empty_dir_gone(int directory) {
    char buffer[256];
    errno = 0;
    return syscall(SYS_getdents64, directory, buffer, sizeof(buffer)) == -1 && errno == ENOENT;
}

static void moving_child(int pair) {
    side = "child";
    int list, gone, moved, again;
    char byte;
    if (receive_fds(pair, &list, 1, 'L')) _exit(1);
    // Turns: the parent says when; this side reads and gives back what it read.
    for (;;) {
        if (read_all(pair, &byte, 1) || byte != 'T') break;
        Turn turn;
        read_turn(list, &turn);
        if (write_all(pair, &turn, sizeof(turn))) _exit(1);
    }
    if (byte == 'C') {
        static Race race;
        read_race(list, &race);
        if (write_all(pair, &race, sizeof(race))) _exit(1);
        if (read_all(pair, &byte, 1)) _exit(1);
    }
    if (byte != 'F') _exit(1);
    // After each group, how many of its checks failed here.
    int before = failures, group;
    // F_SETFL through the received description: the directory stays one, for both. The parent
    // prints the flags, which are compared with Linux's whole.
    int flags = fcntl(list, F_GETFL), report[3];
    report[1] = flags;
    CHECK(flags >= 0 && (flags & O_DIRECTORY));
    CHECK(fcntl(list, F_SETFL, flags | O_NONBLOCK) == 0);
    flags = fcntl(list, F_GETFL);
    report[2] = flags;
    CHECK(flags >= 0 && (flags & O_DIRECTORY) && (flags & O_NONBLOCK));
    report[0] = failures - before;
    CHECK(write_all(pair, report, sizeof(report)) == 0);

    // A rewind here, read back to where the parent is, after the parent removed names: what the
    // parent reads on is the directory as it was at the rewind (Linux lists it again at position 0
    // for every holder of the description, od->cache).
    int stale;
    if (receive_fds(pair, &stale, 1, 'S')) _exit(1);
    CHECK(read_all(pair, &byte, 1) == 0 && byte == 'W');
    char name[256];
    CHECK(lseek(stale, 0, SEEK_SET) == 0);
    for (int index = 0; index < STALE_READ; ++index) CHECK(next_name(stale, name) == 1);
    off_t stale_at = offset(stale);
    close(stale);
    CHECK(write_all(pair, &stale_at, sizeof(stale_at)) == 0);

    // A live directory whose name ends as a removed one's mark does: it is the directory.
    int named;
    if (receive_fds(pair, &named, 1, 'D')) _exit(1);
    before = failures;
    struct stat status, where;
    CHECK(fstat(named, &status) == 0 && S_ISDIR(status.st_mode) && status.st_nlink >= 2);
    CHECK(stat("x (deleted)", &where) == 0 && where.st_ino == status.st_ino && where.st_dev == status.st_dev);
    CHECK(fstatat(named, "inner", &where, 0) == 0 && S_ISREG(where.st_mode));
    close(named);
    group = failures - before;
    CHECK(write_all(pair, &group, sizeof(group)) == 0);

    // A directory removed before it was sent: it arrives, and is a removed directory.
    if (receive_fds(pair, &gone, 1, 'G')) _exit(1);
    before = failures;
    CHECK(fstat(gone, &status) == 0 && S_ISDIR(status.st_mode) && status.st_nlink == 0);
    CHECK(is_empty_dir_gone(gone));
    CHECK(openat(gone, "made", O_RDWR | O_CREAT, 0644) == -1 && errno == ENOENT);
    close(gone);
    group = failures - before;
    CHECK(write_all(pair, &group, sizeof(group)) == 0);

    // A directory renamed (here) after it was first sent, then sent again: the second one is the
    // directory where it is now.
    if (receive_fds(pair, &moved, 1, 'M')) _exit(1);
    before = failures;
    close(moved);
    CHECK(read_all(pair, &byte, 1) == 0 && byte == 'R');
    CHECK(rename("moved-a", "moved-b") == 0);
    CHECK(write_all(pair, "r", 1) == 0);
    if (receive_fds(pair, &again, 1, 'N')) _exit(1);
    CHECK(fstat(again, &status) == 0 && stat("moved-b", &where) == 0 && status.st_ino == where.st_ino &&
          status.st_dev == where.st_dev);
    CHECK(fstatat(again, "inner", &where, 0) == 0 && S_ISREG(where.st_mode));
    close(again);
    group = failures - before;
    CHECK(write_all(pair, &group, sizeof(group)) == 0);
    _exit(failures ? 1 : 0);
}

// The parent's side; `directory` is the working directory, where the names are made.
static void moving(const char *program) {
    side = "parent";
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) {
        printf("FAIL parent: socketpair: %s\n", strerror(errno));
        failures++;
        return;
    }
    pid_t pid = fork();
    if (pid == 0) {
        close(pair[0]);
        moving_child(pair[1]);
    }
    close(pair[1]);
    int before = failures;
    char name[256];
    CHECK(mkdir("list", 0755) == 0);
    for (int index = 0; index < STAYING; ++index) {
        snprintf(name, sizeof(name), "list/stay%02d", index);
        int fd = open(name, O_WRONLY | O_CREAT, 0644);
        CHECK(fd >= 0);
        close(fd);
    }
    for (int index = 0; index < MOVING; ++index) {
        snprintf(name, sizeof(name), "list/old%02d", index);
        CHECK(mkdir(name, 0755) == 0);
    }
    int list = open("list", O_RDONLY | O_DIRECTORY);
    CHECK(list >= 0);
    // Who read what: the parent's turns, then the child's, by turn.
    static char read_names[MAX_READ][64];
    int read_count = 0, made = 0, removed = 0;
    Turn turn;
    read_turn(list, &turn);
    for (int index = 0; index < turn.count && read_count < MAX_READ; ++index)
        snprintf(read_names[read_count++], 64, "%.63s", turn.names[index]);
    if (pid < 0 || send_fds(pair[0], &list, 1, 'L')) {
        failures++;
        if (pid > 0) kill(pid, SIGKILL);
    } else {
        // Between any two turns, names are made and removed; the one that reads next may list the
        // directory again, so a position must mean the same there.
        for (int turns = 0, ended = 0; turns < 40 && !ended; ++turns) {
            // More removed than made: where a position counts entries, it moves past names.
            for (int step = 0; step < 3 && removed < MOVING; ++step) {
                snprintf(name, sizeof(name), "list/old%02d", removed++);
                CHECK(rmdir(name) == 0);
            }
            snprintf(name, sizeof(name), "list/new%02d", made++);
            CHECK(mkdir(name, 0755) == 0);
            if (turns % 2) {
                read_turn(list, &turn);
            } else {
                CHECK(write_all(pair[0], "T", 1) == 0);
                CHECK(read_all(pair[0], &turn, sizeof(turn)) == 0);
            }
            ended = turn.count < NAMES_PER_TURN;
            for (int index = 0; index < turn.count && read_count < MAX_READ; ++index)
                snprintf(read_names[read_count++], 64, "%.63s", turn.names[index]);
        }
        // Each name read once at most, and each name that stayed once.
        for (int index = 0; index < read_count; ++index)
            for (int other = index + 1; other < read_count; ++other)
                if (!strcmp(read_names[index], read_names[other])) {
                    printf("FAIL parent: %s read twice\n", read_names[index]);
                    failures++;
                }
        for (int index = 0; index < STAYING + 2; ++index) {
            if (index < STAYING) snprintf(name, sizeof(name), "stay%02d", index);
            else snprintf(name, sizeof(name), "%s", index == STAYING ? "." : "..");
            int seen = 0;
            for (int at = 0; at < read_count; ++at) seen += !strcmp(read_names[at], name);
            if (seen != 1) {
                printf("FAIL parent: %s read %d times\n", name, seen);
                failures++;
            }
        }
        passed("positions", before);

        // Both read on from one position at once: each name once, by one of them, as getdents
        // moves the description's position under its lock (f_pos_lock).
        before = failures;
        static Race mine, theirs;
        CHECK(lseek(list, 0, SEEK_SET) == 0);
        CHECK(write_all(pair[0], "C", 1) == 0);
        read_race(list, &mine);
        CHECK(read_all(pair[0], &theirs, sizeof(theirs)) == 0);
        DIR *expected = opendir("list");
        int names = 0;
        for (struct dirent *entry; expected && (entry = readdir(expected));) {
            int seen = 0;
            for (int at = 0; at < mine.count; ++at) seen += !strcmp(mine.names[at], entry->d_name);
            for (int at = 0; at < theirs.count; ++at) seen += !strcmp(theirs.names[at], entry->d_name);
            if (seen != 1) {
                printf("FAIL parent: %s read %d times at once\n", entry->d_name, seen);
                failures++;
            }
            ++names;
        }
        CHECK(expected && names == mine.count + theirs.count);
        if (expected) closedir(expected);
        passed("positions-at-once", before);

        before = failures;
        int child_failures = 0, report[3] = {-1, -1, -1};
        CHECK(write_all(pair[0], "F", 1) == 0);
        CHECK(read_all(pair[0], report, sizeof(report)) == 0 && !report[0]);
        int flags = fcntl(list, F_GETFL), shared = flags;
        CHECK(flags >= 0 && (flags & O_DIRECTORY) && (flags & O_NONBLOCK));
        // And here, where the description was made: still a directory.
        CHECK(fcntl(list, F_SETFL, flags & ~O_NONBLOCK) == 0);
        flags = fcntl(list, F_GETFL);
        CHECK(flags >= 0 && (flags & O_DIRECTORY) && !(flags & O_NONBLOCK));
        printf("directory-flags received %#x set %#x here %#x reset %#x\n", report[1], report[2], shared, flags);
        passed("directory-flags", before);

        // A rewind by the child (back to where this side is) after this side removed names it had
        // not read: this side reads on in the directory as it is since, not in its own older listing.
        before = failures;
        CHECK(mkdir("stale", 0755) == 0);
        for (int index = 0; index < STALE_NAMES; ++index) {
            snprintf(name, sizeof(name), "stale/f%02d", index);
            int fd = open(name, O_WRONLY | O_CREAT, 0644);
            CHECK(fd >= 0);
            close(fd);
        }
        int stale = open("stale", O_RDONLY | O_DIRECTORY);
        CHECK(stale >= 0 && send_fds(pair[0], &stale, 1, 'S') == 0);
        static char kept[STALE_READ][64];
        for (int index = 0; index < STALE_READ; ++index) {
            CHECK(next_name(stale, name) == 1);
            snprintf(kept[index], sizeof(kept[0]), "%.63s", name);
        }
        for (int index = 0; index < STALE_NAMES; ++index) {
            char file[16];
            snprintf(file, sizeof(file), "f%02d", index);
            int read_it = 0;
            for (int at = 0; at < STALE_READ; ++at) read_it |= !strcmp(kept[at], file);
            if (!read_it) CHECK(unlinkat(stale, file, 0) == 0);
        }
        // The child reads as many entries as this side did: where positions are names' cookies (ext4,
        // an overlay here) it stops where this side is, which this side cannot tell from its own move.
        off_t child_at = -1;
        CHECK(write_all(pair[0], "W", 1) == 0 && read_all(pair[0], &child_at, sizeof(child_at)) == 0);
        for (int got; (got = next_name(stale, name)) != 0;) {
            CHECK(got == 1);
            if (got != 1) break;
            struct stat status;
            if (strcmp(name, ".") && strcmp(name, "..") && fstatat(stale, name, &status, AT_SYMLINK_NOFOLLOW)) {
                printf("FAIL parent: %s, removed before the rewind, read after it\n", name);
                failures++;
            }
        }
        for (int index = 0; index < STALE_NAMES; ++index) {
            snprintf(name, sizeof(name), "f%02d", index);
            unlinkat(stale, name, 0);
        }
        close(stale);
        CHECK(rmdir("stale") == 0);
        passed("rewound-elsewhere", before);

        // A directory whose name ends as a removed one's does in /proc (" (deleted)") is no
        // removed directory: it arrives as itself, beside the directory of the shorter name.
        before = failures;
        CHECK(mkdir("x (deleted)", 0755) == 0 && mkdir("x", 0755) == 0);
        int inner_file = open("x (deleted)/inner", O_WRONLY | O_CREAT, 0644);
        CHECK(inner_file >= 0);
        close(inner_file);
        int named = open("x (deleted)", O_RDONLY | O_DIRECTORY);
        CHECK(named >= 0 && send_fds(pair[0], &named, 1, 'D') == 0);
        CHECK(read_all(pair[0], &child_failures, sizeof(child_failures)) == 0 && !child_failures);
        close(named);
        unlink("x (deleted)/inner");
        rmdir("x (deleted)");
        rmdir("x");
        passed("deleted-in-name", before);

        before = failures;
        CHECK(mkdir("gone", 0755) == 0);
        int gone = open("gone", O_RDONLY | O_DIRECTORY);
        CHECK(gone >= 0 && rmdir("gone") == 0);
        CHECK(is_empty_dir_gone(gone));
        CHECK(send_fds(pair[0], &gone, 1, 'G') == 0);
        CHECK(read_all(pair[0], &child_failures, sizeof(child_failures)) == 0 && !child_failures);
        close(gone);
        passed("removed-directory", before);

        before = failures;
        CHECK(mkdir("moved-a", 0755) == 0);
        int inner = open("moved-a/inner", O_WRONLY | O_CREAT, 0644);
        CHECK(inner >= 0);
        close(inner);
        int moved = open("moved-a", O_RDONLY | O_DIRECTORY);
        CHECK(moved >= 0 && send_fds(pair[0], &moved, 1, 'M') == 0);
        char byte = 0;
        CHECK(write_all(pair[0], "R", 1) == 0 && read_all(pair[0], &byte, 1) == 0 && byte == 'r');
        CHECK(send_fds(pair[0], &moved, 1, 'N') == 0);
        CHECK(read_all(pair[0], &child_failures, sizeof(child_failures)) == 0 && !child_failures);
        close(moved);
        passed("renamed-directory", before);
    }
    int status = 0;
    if (pid > 0) {
        CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    close(pair[0]);

    // An exec's handoff: posix_spawn's program inherits a removed directory and one read into,
    // whose position it then moves.
    before = failures;
    CHECK(mkdir("spawned", 0755) == 0);
    int gone = open("spawned", O_RDONLY | O_DIRECTORY);
    CHECK(gone >= 0 && rmdir("spawned") == 0);
    CHECK(list >= 0 && lseek(list, 0, SEEK_SET) == 0 && next_name(list, name) == 1 && next_name(list, name) == 1);
    off_t at = lseek(list, 0, SEEK_CUR);
    char gone_text[16], list_text[16], at_text[32];
    snprintf(gone_text, sizeof(gone_text), "%d", gone);
    snprintf(list_text, sizeof(list_text), "%d", list);
    snprintf(at_text, sizeof(at_text), "%lld", (long long)at);
    char *arguments[] = {(char *)program, "--inherited", gone_text, list_text, at_text, NULL};
    pid_t spawned;
    extern char **environ;
    CHECK(posix_spawn(&spawned, program, NULL, NULL, arguments, environ) == 0);
    status = 0;
    CHECK(waitpid(spawned, &status, 0) == spawned);
    if (!WIFEXITED(status) || WEXITSTATUS(status)) {
        printf("FAIL parent: the spawned program ended with %#x\n", status);
        failures++;
    }
    CHECK(lseek(list, 0, SEEK_CUR) != at); // it read on
    close(gone);
    passed("spawned-directories", before);
    if (list >= 0) close(list);
    for (int index = 0; index < STAYING; ++index) {
        snprintf(name, sizeof(name), "list/stay%02d", index);
        unlink(name);
    }
    for (int index = removed; index < MOVING; ++index) {
        snprintf(name, sizeof(name), "list/old%02d", index);
        rmdir(name);
    }
    for (int index = 0; index < made; ++index) {
        snprintf(name, sizeof(name), "list/new%02d", index);
        rmdir(name);
    }
    rmdir("list");
    unlink("moved-b/inner");
    rmdir("moved-b");
}

// ".." of a directory whose name was removed is still its parent, from the working directory
// (chdir) and from a descriptor (openat), as Linux keeps a removed dentry's parent: what a walk
// starts at has no path, and finds its way up all the same. `work` is the working directory.
static void removed_dotdot(const char *work) {
    int before = failures;
    char removed[PATH_MAX + 64];
    snprintf(removed, sizeof(removed), "%s/gone-dotdot", work);
    struct stat here, up;
    CHECK(stat(".", &here) == 0 && mkdir(removed, 0755) == 0);
    int fd = open(removed, O_RDONLY | O_DIRECTORY);
    CHECK(fd >= 0 && chdir(removed) == 0 && rmdir(removed) == 0);
    int parent = fd >= 0 ? openat(fd, "..", O_RDONLY | O_DIRECTORY) : -1;
    CHECK(parent >= 0 && fstat(parent, &up) == 0 && up.st_ino == here.st_ino && up.st_dev == here.st_dev);
    CHECK(fd >= 0 && fstatat(fd, "..", &up, 0) == 0 && up.st_ino == here.st_ino && up.st_dev == here.st_dev);
    CHECK(chdir("..") == 0 && stat(".", &up) == 0 && up.st_ino == here.st_ino && up.st_dev == here.st_dev);
    if (parent >= 0) close(parent);
    if (fd >= 0) close(fd);
    if (chdir(work)) {
        printf("FAIL parent: back to %s: %s\n", work, strerror(errno));
        failures++;
    }
    passed("removed-dotdot", before);
}

// F_GETFL of the root directory opened in several ways (writing, O_TRUNC and O_CREAT refused with
// EISDIR, on a read-only root too, and O_DIRECT with EINVAL), then after F_SETFL of O_APPEND and
// O_NONBLOCK (which a directory keeps), of O_ASYNC and O_SYNC (the first never set: a directory has
// no fasync; the second not one F_SETFL changes) and of O_DIRECT (which it refuses): one line, which
// the callers compare with Linux's whole. By "/.": "/" ends as a name with a slash does, which the
// worker still records as O_DIRECTORY (refactor/90-known-defects.md).
static void root_flags(void) {
    static const int modes[] = {O_RDONLY, O_RDONLY | O_DIRECTORY, O_RDONLY | O_DIRECTORY | O_NOFOLLOW,
                                O_RDONLY | O_NONBLOCK, O_PATH, O_PATH | O_DIRECTORY, O_RDONLY | O_DIRECTORY | O_CLOEXEC,
                                O_RDONLY | O_DIRECT, O_RDONLY | O_DIRECTORY | O_DIRECT, O_RDONLY | O_TRUNC,
                                O_RDONLY | O_DIRECT | O_TRUNC, O_PATH | O_TRUNC | O_DIRECT, O_RDONLY | O_CREAT,
                                O_WRONLY, O_RDWR | O_DIRECT};
    printf("root-flags");
    for (size_t index = 0; index < sizeof(modes) / sizeof(modes[0]); ++index) {
        int fd = open("/.", modes[index], 0);
        printf(" %#x", fd < 0 ? -errno : fcntl(fd, F_GETFL));
        if (fd >= 0) close(fd);
    }
    int fd = open("/.", O_RDONLY | O_DIRECTORY);
    int set = fd < 0 ? -1 : fcntl(fd, F_SETFL, O_APPEND | O_NONBLOCK);
    printf(" setfl %d %#x", set ? -errno : 0, fd < 0 ? -1 : fcntl(fd, F_GETFL));
    set = fd < 0 ? -1 : fcntl(fd, F_SETFL, O_ASYNC | O_SYNC);
    printf(" async %d %#x", set ? -errno : 0, fd < 0 ? -1 : fcntl(fd, F_GETFL));
    errno = 0;
    set = fd < 0 ? -1 : fcntl(fd, F_SETFL, O_DIRECT);
    printf(" direct %d %#x\n", set ? -errno : 0, fd < 0 ? -1 : fcntl(fd, F_GETFL));
    if (fd >= 0) close(fd);
}

static int inherited(char **argv) {
    side = "spawned";
    int gone = atoi(argv[2]), list = atoi(argv[3]);
    long long at = atoll(argv[4]);
    struct stat status;
    char name[256];
    CHECK(fstat(gone, &status) == 0 && S_ISDIR(status.st_mode) && status.st_nlink == 0);
    CHECK(is_empty_dir_gone(gone));
    CHECK(fstat(list, &status) == 0 && S_ISDIR(status.st_mode));
    CHECK(lseek(list, 0, SEEK_CUR) == at);
    CHECK(next_name(list, name) == 1);
    return failures ? 1 : 0;
}

int main(int argc, char **argv) {
    if (argc == 5 && !strcmp(argv[1], "--inherited")) return inherited(argv);
    if (argc < 2) {
        fprintf(stderr, "usage: rights DIRECTORY [FILE]\n");
        return 2;
    }
    const char *directory = argv[1];
    const char *readonly_path = argc > 2 ? argv[2] : argv[0];
    char path[PATH_MAX + 64], socket_path[100], absolute[PATH_MAX];
    if (directory[0] != '/' && realpath(directory, absolute)) directory = absolute;
    snprintf(path, sizeof(path), "%s/rights.%d.file", directory, (int)getpid());
    // A socket's name has room for 107 bytes: one in a deep directory is named from inside it.
    if (strlen(directory) + 32 < sizeof(socket_path))
        snprintf(socket_path, sizeof(socket_path), "%.68s/rights.%d.sock", directory, (int)getpid());
    else if (chdir(directory) == 0)
        snprintf(socket_path, sizeof(socket_path), "rights.%d.sock", (int)getpid());
    else
        snprintf(socket_path, sizeof(socket_path), "/nonexistent/%s", "rights.sock");
    const char *file_name = strrchr(path, '/') + 1;
    setvbuf(stdout, NULL, _IOLBF, 0);

    // The sockets first, then the child, then the files: the child holds none of them but by
    // what it receives.
    int before = failures;
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    memcpy(address.sun_path, socket_path, strlen(socket_path) + 1);
    unlink(socket_path);
    CHECK(listener >= 0 && bind(listener, (struct sockaddr *)&address, sizeof(address)) == 0 && listen(listener, 1) == 0);
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    if (failures) {
        printf("FAILED\n");
        return 1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return 1;
    }
    if (pid == 0) {
        close(pair[0]);
        close(listener);
        child(pair[1], socket_path, file_name);
    }

    int fds[COUNT];
    fds[REGULAR] = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    CHECK(fds[REGULAR] >= 0 && write(fds[REGULAR], "0123456789", 10) == 10 && lseek(fds[REGULAR], 2, SEEK_SET) == 2);
    fds[READONLY] = open(readonly_path, O_RDONLY);
    CHECK(fds[READONLY] >= 0 && lseek(fds[READONLY], 100, SEEK_SET) == 100);
    fds[FOLDER] = open(directory, O_RDONLY | O_DIRECTORY);
    CHECK(fds[FOLDER] >= 0);
    int pipe_ends[2], to_child[2], from_child[2];
    CHECK(pipe(to_child) == 0 && pipe(from_child) == 0);
    fds[PIPE_READ] = to_child[0], fds[PIPE_WRITE] = from_child[1];
    pipe_ends[0] = from_child[0], pipe_ends[1] = to_child[1];
    int other[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, other) == 0);
    fds[SOCKET] = other[1];
    fds[MEMFD] = memfd_create("rights", 0);
    CHECK(fds[MEMFD] >= 0 && write(fds[MEMFD], "memfd-data", 10) == 10 && lseek(fds[MEMFD], 3, SEEK_SET) == 3);
    fds[EVENT] = eventfd(5, 0);
    CHECK(fds[EVENT] >= 0);
    fds[ROOT] = open("/", O_RDONLY | O_DIRECTORY);
    CHECK(fds[ROOT] >= 0 && one_entry(fds[ROOT]) > 0);
    off_t root_at = offset(fds[ROOT]);
    CHECK(root_at > 0);
    fds[LOCATOR] = open(directory, O_PATH | O_DIRECTORY);
    CHECK(fds[LOCATOR] >= 0);
    passed("made", before);
    if (failures) {
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        unlink(path);
        unlink(socket_path);
        printf("FAILED\n");
        return 1;
    }
    close(pair[1]);
    int connection = accept(listener, NULL, NULL);
    CHECK(connection >= 0);

    before = failures;
    int first[5] = {fds[REGULAR], fds[FOLDER], fds[PIPE_READ], fds[PIPE_WRITE], fds[ROOT]};
    int second[6] = {fds[READONLY], fds[SOCKET], fds[MEMFD], fds[EVENT], fds[REGULAR], fds[LOCATOR]};
    int sent = !send_fds(pair[0], first, 5, 'A') && !send_fds(connection, second, 6, 'B');
    CHECK(sent);
    CHECK(write(pair[0], &root_at, sizeof(root_at)) == sizeof(root_at));
    // The parent no longer needs its own copies of what only the child uses.
    close(fds[PIPE_READ]);
    close(fds[PIPE_WRITE]);
    close(fds[SOCKET]);
    passed("sent", before);
    if (sent) CHECK(write(pair[0], "S", 1) == 1);
    char buffer[64] = {0};
    if (sent) {
        CHECK(write(pipe_ends[1], "parnt", 5) == 5);
        CHECK(write(other[0], "ping", 4) == 4);
        CHECK(wait_byte(pair[0], 'D') == 0);

        before = failures;
        CHECK(offset(fds[REGULAR]) == 7); // the child read 3 and wrote 2
        CHECK(pread(fds[REGULAR], buffer, 10, 0) == 10 && !memcmp(buffer, "01234AB789", 10));
        CHECK(fcntl(fds[REGULAR], F_GETFL) & O_APPEND); // the child's status flags
        CHECK(write(fds[REGULAR], "Z", 1) == 1 && offset(fds[REGULAR]) == 11);
        passed("parent-regular", before);

        before = failures;
        CHECK(offset(fds[READONLY]) == 104);
        passed("parent-readonly", before);

        before = failures;
        struct stat made;
        CHECK(fstatat(fds[FOLDER], "made-by-child", &made, 0) == 0 && S_ISDIR(made.st_mode));
        CHECK(unlinkat(fds[FOLDER], "made-by-child", AT_REMOVEDIR) == 0);
        passed("parent-directory", before);

        before = failures;
        CHECK(offset(fds[ROOT]) != root_at); // the child read one more entry
        passed("parent-root", before);

        before = failures;
        CHECK(read(pipe_ends[0], buffer, 5) == 5 && !memcmp(buffer, "child", 5));
        passed("parent-pipe", before);

        before = failures;
        CHECK(read(other[0], buffer, 4) == 4 && !memcmp(buffer, "pong", 4));
        passed("parent-socket", before);

        before = failures;
        CHECK(offset(fds[MEMFD]) == 7);
        CHECK(pread(fds[MEMFD], buffer, 10, 0) == 10 && !memcmp(buffer, "memfdXYata", 10));
        passed("parent-memfd", before);

        before = failures;
        uint64_t value = 0;
        CHECK(read(fds[EVENT], &value, sizeof(value)) == sizeof(value) && value == 7);
        passed("parent-eventfd", before);
        CHECK(write(pair[0], "E", 1) == 1);
    } else {
        kill(pid, SIGKILL);
    }
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    if (sent) CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    unlink(path);
    unlink(socket_path);
    root_flags();
    {
        // The second part works in a directory of its own, by relative names.
        char work[PATH_MAX + 64], program[PATH_MAX + 64];
        snprintf(work, sizeof(work), "%s/rights.%d.moving", directory, (int)getpid());
        if (argv[0][0] == '/') snprintf(program, sizeof(program), "%s", argv[0]);
        else if (getcwd(program, sizeof(program) - 1)) {
            size_t length = strlen(program);
            snprintf(program + length, sizeof(program) - length, "/%s", argv[0]);
        }
        if (mkdir(work, 0755) || chdir(work)) {
            printf("FAIL parent: %s: %s\n", work, strerror(errno));
            failures++;
        } else {
            moving(program);
            removed_dotdot(work);
            if (chdir("/") == 0) rmdir(work);
        }
    }
    printf(failures ? "FAILED\n" : "PASSED\n");
    return failures ? 1 : 0;
}
