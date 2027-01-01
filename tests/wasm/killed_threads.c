// Guest test: processes that end while other workers are still busy with them, three at a time.
//
// Each child's threads end each on the worker that ran it, some at the same time, and its fast
// ITIMER_REAL may be being posted by any worker as the process goes (kernel_sched_timer_end). The
// process may be freed once the last thread is let go of, whichever that is and whatever the others
// still do in ending (runtime/worker/wasm_*.c, end_thread and let_go). A failure is a hang, a trap or
// a wrong status, and not one that comes every time: the caller runs this several times, at once.
//
//   killed_threads ROUNDS THREADS

#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

enum { KILLED, EXITS, ALL_EXIT, THREADS_LEAVE, WAYS }; // how a child ends; each but the first with status 7
enum { AT_ONCE = 3 };

static _Atomic int go;
static int way;

static void on_alarm(int signal) { (void)signal; }

static void *live(void *number) {
    while (!atomic_load(&go)) {
        if ((long)number % 2) getppid();
        else usleep(20);
    }
    if (way == ALL_EXIT) _exit(7);
    if (way == THREADS_LEAVE) return NULL;
    for (;;) pause();
}

static void child(int round, int threads, int timer) {
    if (timer) {
        struct itimerval every = {{0, 50}, {0, 50}};
        signal(SIGALRM, on_alarm);
        setitimer(ITIMER_REAL, &every, NULL);
    }
    pthread_t thread[16];
    for (long i = 0; i < threads; ++i)
        if (pthread_create(&thread[i], NULL, live, (void *)i)) _exit(2);
    usleep((unsigned)round % 7 * 60);
    atomic_store(&go, 1);
    if (way == KILLED) for (;;) pause();
    if (way == THREADS_LEAVE)
        for (int i = 0; i < threads; ++i) pthread_join(thread[i], NULL);
    _exit(7);
}

int main(int argc, char **argv) {
    int rounds = argc > 1 ? atoi(argv[1]) : 100, threads = argc > 2 ? atoi(argv[2]) : 6;
    if (threads < 0 || threads > 16) return 2;
    unsigned seed = 1;
    for (int round = 0; round < rounds; ++round) {
        way = round % WAYS;
        int timer = round / WAYS % 2, alone = timer && round / WAYS % 4 == 3; // alone: a timer and no other thread
        pid_t pid[AT_ONCE];
        for (int i = 0; i < AT_ONCE; ++i) {
            pid[i] = fork();
            if (pid[i] < 0) return perror("fork"), 1;
            if (!pid[i]) child(round, alone ? 0 : threads, timer);
        }
        if (way == KILLED) usleep((useconds_t)(rand_r(&seed) % 500));
        for (int i = 0; way == KILLED && i < AT_ONCE; ++i)
            if (kill(pid[i], SIGKILL)) return perror("kill"), 1;
        for (int i = 0; i < AT_ONCE; ++i) {
            int status = 0;
            if (waitpid(pid[i], &status, 0) != pid[i]) return perror("waitpid"), 1;
            if (way == KILLED ? !WIFSIGNALED(status) || WTERMSIG(status) != SIGKILL
                              : !WIFEXITED(status) || WEXITSTATUS(status) != 7)
                return printf("round %d: status %#x\n", round, (unsigned)status), 1;
        }
    }
    printf("KILLED_THREADS_OK %d\n", rounds);
    return 0;
}
