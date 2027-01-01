// What a guest gets when the host refuses it another thread or process: EAGAIN from both, more than
// once, and it goes on; when the host allows them again, both work. spawn_limit.py runs it, and
// changes the limit each time this program has said a line, before it answers with one.
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

static void *nothing(void *argument) { return argument; }

static int thread_error(void) {
    pthread_t thread;
    int error = pthread_create(&thread, NULL, nothing, NULL);
    if (!error) pthread_join(thread, NULL);
    return error;
}

static int fork_error(void) {
    pid_t child = fork();
    if (child < 0) return errno;
    if (!child) _exit(0);
    int status;
    return waitpid(child, &status, 0) == child && !status ? 0 : -1;
}

int main(void) {
    char line[16];
    // The first fork makes what the worker keeps for its children: the limit is met by the guest's own.
    if (thread_error() || fork_error()) return 1;
    puts("ready");
    fflush(stdout);
    if (!fgets(line, sizeof(line), stdin)) return 2;
    for (int i = 0; i < 3; ++i)
        if (thread_error() != EAGAIN || fork_error() != EAGAIN) return 3;
    puts("refused");
    fflush(stdout);
    if (!fgets(line, sizeof(line), stdin)) return 4;
    if (thread_error() || fork_error()) return 5;
    puts("spawn_limit ok");
    return 0;
}
