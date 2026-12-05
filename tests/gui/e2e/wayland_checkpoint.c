#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static int request_sync(int fd, uint32_t id) {
    uint32_t request[] = {1, 12u << 16, id};
    return write(fd, request, sizeof(request)) == sizeof(request) ? 0 : -1;
}

static int receive_sync(int fd, uint32_t id) {
    // A sync callback sends done, then the display sends delete_id.
    for (unsigned event = 0; event < 2; ++event) {
        uint32_t reply[3];
        size_t received = 0;
        while (received < sizeof(reply)) {
            ssize_t bytes = read(fd, (char *)reply + received, sizeof(reply) - received);
            if (bytes < 0 && errno == EINTR) continue;
            if (bytes <= 0) return -1;
            received += (size_t)bytes;
        }
        if (reply[1] != ((12u << 16) | event) || reply[0] != (event ? 1 : id) ||
            (event && reply[2] != id)) return -1;
    }
    return 0;
}

int main(void) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un peer = {.sun_family = AF_UNIX, .sun_path = "/tmp/wayland-0"};
    if (fd < 0 || connect(fd, (void *)&peer, sizeof(peer))) {
        perror("Wayland connect");
        return 2;
    }
    if (request_sync(fd, 8) || receive_sync(fd, 8) || request_sync(fd, 9)) return 3;
    int counter = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    int alias = dup(counter);
    uint64_t value = UINT64_C(1) << 40;
    if (counter < 0 || alias < 0 || write(counter, &value, sizeof(value)) != sizeof(value)) return 9;
    int flags = fcntl(STDIN_FILENO, F_GETFL);
    if (flags < 0 || fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK)) return 4;
    if (puts("wayland checkpoint ready") == EOF || fflush(stdout)) return 5;
    for (;;) {
        char command;
        ssize_t bytes = read(STDIN_FILENO, &command, 1);
        if (bytes == 1) {
            if (command != 'X') return 6;
            break;
        }
        if (!bytes || (errno != EAGAIN && errno != EINTR)) return 7;
    }
    if (receive_sync(fd, 9) || request_sync(fd, 10) || receive_sync(fd, 10)) return 8;
    if (read(alias, &value, sizeof(value)) != sizeof(value) || value != (UINT64_C(1) << 40) ||
        read(counter, &value, sizeof(value)) != -1 || errno != EAGAIN ||
        fcntl(counter, F_GETFD) != FD_CLOEXEC || fcntl(alias, F_GETFD) != 0) return 10;
    puts("wayland queued event and new roundtrip verified");
    return 0;
}
