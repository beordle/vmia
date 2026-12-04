#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static int fail(const char *what) {
    fprintf(stderr, "%s: errno=%d\n", what, errno);
    return 1;
}

static int listed(const char *path, ino_t inode) {
    char *directory = strdup(path);
    if (!directory) return 0;
    char *name = strrchr(directory, '/');
    if (!name || name == directory) {
        free(directory);
        return 0;
    }
    *name++ = '\0';
    DIR *dev = opendir(directory);
    int found = 0;
    if (dev) {
        for (struct dirent *entry; (entry = readdir(dev)); ) {
            if (!strcmp(name, entry->d_name)) {
                found = entry->d_ino == inode && entry->d_type == DT_CHR;
                break;
            }
        }
        closedir(dev);
    }
    free(directory);
    return found;
}

static int read_message(int fd, const char *expected) {
    int epoll = epoll_create1(EPOLL_CLOEXEC);
    if (epoll < 0) return 0;
    struct epoll_event ready = {.events = EPOLLIN, .data.fd = fd};
    char bytes[16];
    size_t size = strlen(expected), seen = 0;
    if (epoll_ctl(epoll, EPOLL_CTL_ADD, fd, &ready)) goto done;
    while (seen < size) {
        if (epoll_wait(epoll, &ready, 1, 3000) != 1 || !(ready.events & EPOLLIN) || ready.data.fd != fd) break;
        ssize_t count = read(fd, bytes + seen, size - seen);
        if (count <= 0) break;
        seen += (size_t)count;
    }
done:
    close(epoll);
    return seen == size && !memcmp(bytes, expected, size);
}

typedef struct { int fd, passed; } Peer;

static int reply(int fd, const char *request, const char *response) {
    if (!read_message(fd, request)) return 0;
    struct timespec delay = {.tv_nsec = 25000000};
    nanosleep(&delay, NULL);
    size_t length = strlen(response);
    return write(fd, response, length) == (ssize_t)length;
}

static void *reply_on_peer(void *argument) {
    Peer *peer = argument;
    peer->passed = reply(peer->fd, "hello", "world") && reply(peer->fd, "again", "done");
    return NULL;
}

static int blocking_round_trip(int fd) {
    if (fcntl(fd, F_SETFL, 0) || write(fd, "again", 5) != 5) return 0;
    char answer[4];
    size_t seen = 0;
    while (seen < sizeof(answer)) {
        ssize_t count = read(fd, answer + seen, sizeof(answer) - seen);
        if (count <= 0) return 0;
        seen += (size_t)count;
    }
    return !memcmp(answer, "done", sizeof(answer));
}

static int pair_round_trip(int fd, const char *path, const struct termios *mode) {
    Peer peer = {.fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC)};
    if (peer.fd < 0) return 0;
    struct termios original;
    int passed = 0;
    if (!tcgetattr(peer.fd, &original)) {
        pthread_t thread;
        if (!tcsetattr(peer.fd, TCSANOW, mode) && !tcflush(peer.fd, TCIOFLUSH) &&
            !pthread_create(&thread, NULL, reply_on_peer, &peer)) {
            passed = write(fd, "hello", 5) == 5 && read_message(fd, "world") && blocking_round_trip(fd);
            pthread_join(thread, NULL);
            passed &= peer.passed;
        }
        if (tcsetattr(peer.fd, TCSANOW, &original)) passed = 0;
    }
    close(peer.fd);
    return passed;
}

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    int pair = !strcmp(argv[2], "pair");
    int pty = !strcmp(argv[2], "pty");
    int loopback = !strcmp(argv[2], "loopback");
    if (pair ? argc != 4 : argc != 3 || (!pty && !loopback)) return 2;
    struct stat by_name, by_fd;
    int fd = open(argv[1], O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0 || stat(argv[1], &by_name) || fstat(fd, &by_fd) || !S_ISCHR(by_fd.st_mode) ||
        by_name.st_rdev != by_fd.st_rdev || by_name.st_ino != by_fd.st_ino ||
        fcntl(fd, F_GETFD) != FD_CLOEXEC) return fail("open serial character device");
    if (!listed(argv[1], by_name.st_ino)) return fail("list serial character device");
    char byte;
    if (readlink(argv[1], &byte, 1) != -1 || errno != EINVAL) return fail("serial character device readlink");
    struct termios original, mode, reported;
    if (tcgetattr(fd, &original)) return fail("read serial settings");
    mode = original;
    cfmakeraw(&mode);
    mode.c_cflag |= CLOCAL | CREAD;
    mode.c_cc[VMIN] = 1;
    mode.c_cc[VTIME] = 0;
    const char *check = "set and read raw 115200 baud";
    if (cfsetispeed(&mode, B115200) || cfsetospeed(&mode, B115200) || tcsetattr(fd, TCSANOW, &mode) ||
        tcgetattr(fd, &reported) || cfgetispeed(&reported) != B115200 || cfgetospeed(&reported) != B115200 ||
        (reported.c_lflag & (ICANON | ECHO)) || tcflush(fd, TCIOFLUSH)) goto restore;
    int alias = dup(fd);
    check = "shared status flags and independent CLOEXEC";
    if (alias < 0 || fcntl(alias, F_GETFD) != 0 || fcntl(alias, F_SETFL, 0) < 0 ||
        (fcntl(fd, F_GETFL) & O_NONBLOCK) || fcntl(fd, F_SETFL, O_NONBLOCK) < 0 ||
        !(fcntl(alias, F_GETFL) & O_NONBLOCK) || close(fd)) goto restore;
    fd = alias;
    check = "empty nonblocking read";
    if (read(fd, &byte, 1) != -1 || errno != EAGAIN) goto restore;
    check = "serial round trip and epoll readiness";
    if (pair) {
        if (!pair_round_trip(fd, argv[3], &mode)) goto restore;
    } else if (write(fd, "hello", 5) != 5 || !read_message(fd, loopback ? "hello" : "world")) goto restore;
    if (tcsetattr(fd, TCSANOW, &original) || close(fd)) return fail("restore settings and close");
    fd = open(argv[1], O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) return fail("reopen serial port");
    if (pty) {
        if (tcsetattr(fd, TCSANOW, &mode)) return fail("set reopened port raw");
        if (write(fd, "hangup", 6) != 6) return fail("request disconnect");
        struct pollfd ready = {fd, POLLIN, 0};
        if (poll(&ready, 1, 3000) != 1 || !(ready.revents & (POLLHUP | POLLERR)))
            return fail("disconnect readiness");
        ssize_t result = read(fd, &byte, 1);
        if (result > 0 || (result < 0 && errno != EIO && errno != ENXIO)) return fail("disconnected read");
    }
    if (close(fd)) return fail("release reopened port");
    puts(pair ? "host serial virtual pair round trip OK" :
         loopback ? "host serial hardware loopback OK" : "host serial PTY round trip and hangup OK");
    return 0;

restore:
    fail(check);
    (void)tcsetattr(fd, TCSANOW, &original);
    return 1;
}
