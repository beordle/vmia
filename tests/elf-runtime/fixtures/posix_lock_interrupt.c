// Interrupt a verified blocking F_SETLKW, then repeat with SA_RESTART.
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

typedef struct {
    _Atomic int waiting, caught, done;
    int error;
} State;

static State *state;
static const struct timespec delay = {.tv_nsec = 1000000};
enum { CHECKS = 3000 };

static void handler(int signal_number) {
    (void)signal_number;
    atomic_store(&state->caught, 1);
}

static int record_lock(int fd, int command, int type) {
    struct flock lock = {.l_type = type, .l_whence = SEEK_SET, .l_len = 1};
    return fcntl(fd, command, &lock);
}

static int wait_for(const _Atomic int *flag) {
    for (unsigned i = 0; i < CHECKS; ++i) {
        if (atomic_load(flag)) return 1;
        nanosleep(&delay, NULL);
    }
    return 0;
}

static int sleeping(pid_t pid) {
    char path[64], status[128];
    snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    for (unsigned i = 0; i < CHECKS; ++i) {
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            ssize_t size = read(fd, status, sizeof(status) - 1);
            close(fd);
            if (size > 0) {
                status[size] = 0;
                char *name_end = strrchr(status, ')');
                if (name_end && name_end[1] == ' ' && name_end[2] == 'S') return 1;
            }
        }
        nanosleep(&delay, NULL);
    }
    return 0;
}

static int check_wait(int fd, int restart) {
    atomic_store(&state->waiting, 0);
    atomic_store(&state->caught, 0);
    atomic_store(&state->done, 0);
    if (record_lock(fd, F_SETLK, F_WRLCK)) return 1;
    pid_t child = fork();
    if (child < 0) return 1;
    if (!child) {
        struct sigaction action = {.sa_handler = handler, .sa_flags = restart ? SA_RESTART : 0};
        sigemptyset(&action.sa_mask);
        if (sigaction(SIGUSR1, &action, NULL)) _exit(1);
        atomic_store(&state->waiting, 1);
        state->error = record_lock(fd, F_SETLKW, F_WRLCK) < 0 ? errno : 0;
        atomic_store(&state->done, 1);
        _exit(0);
    }

    int delivered = wait_for(&state->waiting) && sleeping(child) && !kill(child, SIGUSR1) && wait_for(&state->caught);
    int returned = delivered && (restart ? sleeping(child) && !atomic_load(&state->done) : wait_for(&state->done));
    if (!returned) kill(child, SIGKILL);
    int unlock_error = record_lock(fd, F_SETLK, F_UNLCK);
    int status;
    int reaped = waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status);
    if (!delivered || !returned || unlock_error || !reaped || !atomic_load(&state->done) ||
        state->error != (restart ? 0 : EINTR)) {
        fprintf(stderr, "%s: handler %d, expected progress %d, completed %d, errno %d\n",
                restart ? "SA_RESTART" : "EINTR", delivered, returned, atomic_load(&state->done), state->error);
        return 1;
    }
    return 0;
}

int main(void) {
    char path[] = "/dev/shm/vmia-lock-interrupt.XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) {
        perror("create interrupt test file");
        return 1;
    }
    if (unlink(path)) return 1;
    state = mmap(NULL, sizeof(*state), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (state == MAP_FAILED) return 1;
    atomic_init(&state->waiting, 0);
    atomic_init(&state->caught, 0);
    atomic_init(&state->done, 0);
    if (check_wait(fd, 0) || check_wait(fd, 1)) return 1;
    puts("F_SETLKW returned EINTR or restarted according to the signal action");
    return close(fd) != 0;
}
