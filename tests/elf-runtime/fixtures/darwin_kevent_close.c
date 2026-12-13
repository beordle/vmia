// kqueue watches the descriptor, even when a duplicate keeps its file alive.
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "kevent close failed at line %d: %s\n", __LINE__, #x); return 1; } } while (0)

static int watch(int queue, int fd) {
    struct kevent change;
    EV_SET(&change, fd, EVFILT_READ, EV_ADD, 0, 0, (void *)(uintptr_t)(fd + 1));
    return kevent(queue, &change, 1, NULL, 0, NULL);
}

int main(int argc, char **argv) {
    int a[2], b[2], queue = kqueue();
    CHECK(queue >= 0 && !pipe(a) && !pipe(b));
    // A stream consumer probing a pipe must distinguish it from a closed descriptor.
    int one = 1;
    CHECK(setsockopt(a[0], SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one)) == -1 && errno == ENOTSOCK);
    int alias = dup(a[0]);
    CHECK(alias >= 0 && !watch(queue, a[0]));
    struct kevent change;
    EV_SET(&change, a[0], EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, NULL);
    CHECK(!kevent(queue, &change, 1, NULL, 0, NULL));
    CHECK(!close(a[0]));
    CHECK(setsockopt(a[0], SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one)) == -1 && errno == EBADF);
    CHECK(write(a[1], "a", 1) == 1);
    const struct timespec now = {0, 0};
    struct kevent events[4];
    CHECK(kevent(queue, NULL, 0, events, 4, &now) == 0);
    // A user filter with the same numeric identifier is unrelated to the closed file.
    EV_SET(&change, a[0], EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);
    CHECK(kevent(queue, &change, 1, events, 4, &now) == 1);
    CHECK(events[0].filter == EVFILT_USER && events[0].ident == (uintptr_t)a[0]);
    CHECK(dup2(b[0], a[0]) == a[0] && !watch(queue, a[0]));
    CHECK(kevent(queue, NULL, 0, events, 4, &now) == 0);
    CHECK(dup2(-1, a[0]) == -1 && errno == EBADF);
    CHECK(dup2(a[0], a[0]) == a[0]);
    CHECK(write(b[1], "b", 1) == 1);
    CHECK(kevent(queue, NULL, 0, events, 4, &now) == 1);
    CHECK(events[0].ident == (uintptr_t)a[0] && events[0].filter == EVFILT_READ);
    CHECK(events[0].udata == (void *)(uintptr_t)(a[0] + 1));
    CHECK(dup2(alias, a[0]) == a[0]);
    CHECK(kevent(queue, NULL, 0, events, 4, &now) == 0);
    // A late delete after the descriptor number is reused must consult the
    // kqueue registration, not Linux epoll eligibility of the replacement file.
    CHECK(argc > 0);
    int regular = open(argv[0], O_RDONLY);
    CHECK(regular >= 0 && dup2(regular, a[0]) == a[0]);
    EV_SET(&change, a[0], EVFILT_READ, EV_DELETE, 0, 0, NULL);
    CHECK(kevent(queue, &change, 1, NULL, 0, NULL) == -1 && errno == ENOENT);
    return 0;
}
