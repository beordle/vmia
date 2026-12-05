// Two processes lock disjoint ranges, then each requests the other's range.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int record_lock(int fd, int cmd, int type, off_t byte) {
    struct flock lock = {.l_type = type, .l_whence = SEEK_SET, .l_start = byte, .l_len = 1};
    return fcntl(fd, cmd, &lock);
}

static void alarm_handler(int signal_number) { (void)signal_number; }

static int blocked(pid_t child, const _Atomic int *ready) {
    char path[64], stat[128];
    snprintf(path, sizeof(path), "/proc/%d/stat", (int)child);
    const struct timespec pause = {.tv_nsec = 1000000};
    for (int attempt = 0; attempt < 3000; ++attempt) {
        if (atomic_load(ready)) {
            int fd = open(path, O_RDONLY | O_CLOEXEC);
            if (fd >= 0) {
                ssize_t size = read(fd, stat, sizeof(stat) - 1);
                close(fd);
                if (size > 0) {
                    stat[size] = 0;
                    char *name_end = strrchr(stat, ')');
                    if (name_end && name_end[1] == ' ' && name_end[2] == 'S') return 1;
                }
            }
        }
        nanosleep(&pause, NULL);
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc > 2) return 2;
    char path[4096];
    const char *dir = argc == 2 ? argv[1] : "/dev/shm";
    if (snprintf(path, sizeof(path), "%s/vmia-lock-cycle.XXXXXX", dir) >= (int)sizeof(path)) return 2;
    int fd = mkstemp(path);
    if (fd < 0) {
        perror("create lock file");
        return 1;
    }
    if (unlink(path) || record_lock(fd, F_SETLK, F_WRLCK, 0)) return 1;
    _Atomic int *ready = mmap(NULL, sizeof(*ready), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (ready == MAP_FAILED) return 1;
    atomic_init(ready, 0);
    struct sigaction action = {.sa_handler = alarm_handler};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGALRM, &action, NULL)) return 1;

    pid_t child = fork();
    if (child < 0) return 1;
    if (!child) {
        if (record_lock(fd, F_SETLK, F_WRLCK, 1)) _exit(1);
        atomic_store(ready, 1);
        _exit(record_lock(fd, F_SETLKW, F_WRLCK, 0) != 0);
    }
    int waiting = blocked(child, ready);
    int error = 0;
    if (waiting) {
        alarm(2);
        error = record_lock(fd, F_SETLKW, F_WRLCK, 1) < 0 ? errno : 0;
        alarm(0);
    }
    int unlock_error = record_lock(fd, F_SETLK, F_UNLCK, 0);
    if (!waiting || unlock_error) kill(child, SIGKILL);
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status)) {
        fputs("initial lock waiter did not finish after unlock\n", stderr);
        return 1;
    }
    if (error != EDEADLK) {
        fprintf(stderr, "closing POSIX lock cycle returned errno %d, expected EDEADLK\n", error);
        return 1;
    }
    puts("POSIX lock cycle returned EDEADLK and original waiter finished");
    return close(fd) != 0;
}
