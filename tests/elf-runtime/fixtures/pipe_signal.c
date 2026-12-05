#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "signal handler uses a lock-free counter");
static atomic_int delivered;

static void caught(int signal) {
    (void)signal;
    atomic_store(&delivered, 1);
}

struct sender {
    pthread_t reader;
    int pipe;
    int restart;
    int single_kick;
    atomic_int reading;
    int failed;
};

static void *interrupt_reader(void *argument) {
    struct sender *sender = argument;
    while (!atomic_load(&sender->reading)) usleep(1000);
    // Let the reader enter its syscall. Retry in the regular probe in case a
    // busy host ran the sender before the reader could start waiting.
    for (int attempt = 0; attempt < 50; ++attempt) {
        if (usleep(20000)) {
            sender->failed = 1;
            break;
        }
        if (atomic_load(&delivered)) break;
        if ((!attempt || !sender->single_kick) && pthread_kill(sender->reader, SIGUSR1)) {
            sender->failed = 1;
            break;
        }
    }
    if (sender->restart || !atomic_load(&delivered)) {
        // Supply data after a handled signal in the restart case, or release
        // a stuck reader so the single-kick probe fails within its deadline.
        char byte = 'x';
        if (write(sender->pipe, &byte, 1) != 1) sender->failed = 1;
    }
    return NULL;
}

static int check_read(int restart, int single_kick) {
    struct sigaction action = {.sa_handler = caught, .sa_flags = restart ? SA_RESTART : 0};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGUSR1, &action, NULL)) return 1;
    atomic_store(&delivered, 0);
    int ends[2];
    if (pipe(ends)) return 2;
    struct sender sender = {.reader = pthread_self(), .pipe = ends[1],
                            .restart = restart, .single_kick = single_kick};
    pthread_t thread;
    if (pthread_create(&thread, NULL, interrupt_reader, &sender)) return 3;
    atomic_store(&sender.reading, 1);
    char byte = 0;
    ssize_t result = read(ends[0], &byte, 1);
    int error = errno;
    int joined = pthread_join(thread, NULL);
    close(ends[0]);
    close(ends[1]);
    if (joined || sender.failed || !atomic_load(&delivered)) return 4;
    return (restart ? result == 1 && byte == 'x' : result == -1 && error == EINTR) ? 0 : 5;
}

int main(int argc, char **argv) {
    int single_kick = argc == 2 && !strcmp(argv[1], "--single-kick");
    if (argc != 1 && !single_kick) return 2;
    int error = check_read(0, single_kick);
    if (!error) error = check_read(1, single_kick);
    if (error) {
        fprintf(stderr, "pipe signal check %d failed\n", error);
        return 1;
    }
    puts("pipe read signals respect EINTR and SA_RESTART");
    return 0;
}
