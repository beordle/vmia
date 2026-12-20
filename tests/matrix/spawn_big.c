// A process with much memory written and a second thread starts children (vmia-mt.wasm,
// refactor/34-wasm.md section 4.0.1): a fork shares what the parent wrote with the child until one
// of them writes it again, it does not copy it, so a process may fork with more than half of the
// instance's memory written. On Linux the output is "SPAWN_BIG_OK MIB COUNT", status 0; stderr
// says how long the COUNT spawns took, in milliseconds.
//
//   spawn_big MIB COUNT [spawn|fork] [THREADS]   (default spawn, 1 extra thread)
//
// spawn: posix_spawn /bin/true (musl: clone with CLONE_VM | CLONE_VFORK) and waitpid; fork: fork,
// the child checks a few bytes of what the parent wrote and _exits, the parent waitpids.
#define _GNU_SOURCE
#include <pthread.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

enum { MAX_THREADS = 8, PAGE = 4096 };

static volatile int stop;

static void *idle(void *arg) {
    (void)arg;
    while (!stop) usleep(1000);
    return NULL;
}

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    size_t mib = (size_t)strtoul(argv[1], NULL, 10);
    int count = atoi(argv[2]);
    int use_fork = argc > 3 && !strcmp(argv[3], "fork");
    int threads = argc > 4 ? atoi(argv[4]) : 1;
    if (threads < 0 || threads > MAX_THREADS || count < 0) return 2;
    pthread_t t[MAX_THREADS];
    for (int i = 0; i < threads; ++i)
        if (pthread_create(&t[i], NULL, idle, NULL)) return 3;
    size_t size = mib << 20;
    unsigned char *m = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) {
        perror("mmap");
        return 4;
    }
    for (size_t at = 0; at < size; at += PAGE) m[at] = (unsigned char)(at / PAGE);
    double began = now_ms();
    int status = 0;
    for (int i = 0; i < count && !status; ++i) {
        pid_t child;
        if (use_fork) {
            child = fork();
            if (!child) {
                for (size_t at = 0; at < size; at += size / 7 + PAGE)
                    if (m[at - at % PAGE] != (unsigned char)(at / PAGE)) _exit(1);
                _exit(0);
            }
            if (child < 0) {
                perror("fork");
                status = 5;
                break;
            }
        } else {
            char *args[] = {"/bin/true", NULL};
            int error = posix_spawn(&child, "/bin/true", NULL, NULL, args, environ);
            if (error) {
                fprintf(stderr, "posix_spawn: %s\n", strerror(error));
                status = 5;
                break;
            }
        }
        int wstatus;
        if (waitpid(child, &wstatus, 0) != child || !WIFEXITED(wstatus) || WEXITSTATUS(wstatus)) status = 6;
        m[(size_t)i * PAGE % size] ^= 0xff; // the parent writes between children: its own copy
        m[(size_t)i * PAGE % size] ^= 0xff;
    }
    double took = now_ms() - began;
    stop = 1;
    for (int i = 0; i < threads; ++i) pthread_join(t[i], NULL);
    for (size_t at = 0; at < size && !status; at += PAGE)
        if (m[at] != (unsigned char)(at / PAGE)) status = 7;
    if (status) return status;
    fprintf(stderr, "spawn_big: %d %s in %.0f ms\n", count, use_fork ? "forks" : "spawns", took);
    printf("SPAWN_BIG_OK %zu %d\n", mib, count);
    return 0;
}
