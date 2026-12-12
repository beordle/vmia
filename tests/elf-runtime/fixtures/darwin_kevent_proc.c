// A child exit belongs to the registered process, even after waitpid reaps it.
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/event.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "kevent proc failed at line %d: %s\n", __LINE__, #x); return 1; } } while (0)

static int run(int reap_first) {
    int gate[2];
    CHECK(pipe(gate) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        char c;
        close(gate[1]);
        if (read(gate[0], &c, 1) != 1) _exit(2);
        usleep(20000);
        _exit(17);
    }
    close(gate[0]);
    int q = kqueue();
    CHECK(q >= 0);
    unsigned notes = NOTE_EXIT | (reap_first ? NOTE_EXITSTATUS : 0);
    struct kevent change, event;
    // Closing and deleting watches must release them. Re-registering a live
    // watch changes its udata without queuing a second notification.
    int other = kqueue();
    CHECK(other >= 0);
    EV_SET(&change, child, EVFILT_PROC, EV_ADD, NOTE_EXIT, 0, (void *)1);
    CHECK(kevent(other, &change, 1, NULL, 0, NULL) == 0);
    CHECK(close(other) == 0);
    CHECK(kevent(q, &change, 1, NULL, 0, NULL) == 0);
    change.flags = EV_DELETE;
    CHECK(kevent(q, &change, 1, NULL, 0, NULL) == 0);
    CHECK(kevent(q, &change, 1, NULL, 0, NULL) == -1 && errno == ENOENT);
    EV_SET(&change, child, EVFILT_PROC, EV_ADD | EV_ONESHOT, notes, 0, (void *)1);
    CHECK(kevent(q, &change, 1, NULL, 0, NULL) == 0);
    change.udata = (void *)42;
    CHECK(kevent(q, &change, 1, NULL, 0, NULL) == 0);
    CHECK(write(gate[1], "a", 1) == 1);
    close(gate[1]);
    int status = 0;
    if (reap_first) CHECK(waitpid(child, &status, 0) == child);
    const struct timespec limit = {.tv_sec = 2}, now = {0};
    int n;
    do { n = kevent(q, NULL, 0, &event, 1, &limit); } while (n < 0 && errno == EINTR);
    if (!reap_first) CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 17);
    CHECK(n == 1 && event.filter == EVFILT_PROC && event.ident == (uintptr_t)child);
    CHECK((event.flags & EV_EOF) && event.fflags == notes && event.udata == (void *)42);
    CHECK(event.data == (reap_first ? status : 0));
    CHECK(kevent(q, NULL, 0, &event, 1, &now) == 0);
    CHECK(close(q) == 0);
    return 0;
}

int main(void) {
    return run(0) || run(1);
}
