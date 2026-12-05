// Both ends report the queue length, even when no process holds both ends.
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

static int queue_length(int fd, int expected) {
    int bytes = -1;
    if (ioctl(fd, FIONREAD, &bytes) == 0 && bytes == expected) return 1;
    fprintf(stderr, "FIONREAD returned %d, expected %d\n", bytes, expected);
    return 0;
}

int main(void) {
    int data[2], command[2], reply[2];
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR || pipe(data) || pipe(command) || pipe(reply)) return 2;
    pid_t child = fork();
    if (child < 0) return 2;
    if (child == 0) {
        close(data[1]);
        close(command[1]);
        close(reply[0]);
        char buffer[3];
        if (read(command[0], buffer, 1) != 1 || !queue_length(data[0], 8) ||
            read(data[0], buffer, sizeof(buffer)) != sizeof(buffer) ||
            !queue_length(data[0], 5) || write(reply[1], "r", 1) != 1 ||
            read(command[0], buffer, 1) != 1)
            _exit(1);
        _exit(0);
    }
    close(data[0]);
    close(command[0]);
    close(reply[1]);
    char ack;
    int ok = queue_length(data[1], 0) && write(data[1], "12345678", 8) == 8 &&
             queue_length(data[1], 8) && write(command[1], "r", 1) == 1 &&
             read(reply[0], &ack, 1) == 1 && queue_length(data[1], 5) &&
             write(command[1], "x", 1) == 1;
    close(command[1]);
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) || !ok) return 1;
    if (!queue_length(data[1], 5) || write(data[1], "x", 1) != -1 || errno != EPIPE) return 1;
    puts("queue length shared across fork, unread bytes retained and last-reader close returned EPIPE");
    return 0;
}
