// Two processes read each other's /proc/PID/stat and /proc/PID/status, while other threads of both
// change their address spaces: the reader holds locks of its own process as it asks the other one, and
// neither may wait for the other's for good. ROUNDS reads in each (default 500). Prints "proc peers ok".
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

enum { MAPPERS = 2 };

static _Atomic int done;

static void *change_maps(void *unused) {
    (void)unused;
    while (!atomic_load(&done)) {
        void *page = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (page == MAP_FAILED) perror("mmap"), exit(1);
        *(volatile char *)page = 1;
        munmap(page, 65536);
    }
    return NULL;
}

static void read_of(pid_t pid, const char *file, const char *expected) {
    char path[64], text[4096];
    snprintf(path, sizeof(path), "/proc/%d/%s", pid, file);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t count = fd < 0 ? -1 : read(fd, text, sizeof(text) - 1);
    if (count <= 0) perror(path), exit(1);
    text[count] = 0;
    close(fd);
    if (!strstr(text, expected)) printf("%s: no \"%s\" in: %s\n", path, expected, text), exit(1);
}

static void look_at(pid_t pid, int rounds) {
    pthread_t threads[MAPPERS];
    for (int i = 0; i < MAPPERS; ++i)
        if (pthread_create(&threads[i], NULL, change_maps, NULL)) exit(1);
    char number[16], line[32];
    snprintf(number, sizeof(number), "%d (", pid);
    snprintf(line, sizeof(line), "Pid:\t%d\n", pid);
    for (int i = 0; i < rounds; ++i) read_of(pid, "stat", number), read_of(pid, "status", line);
    atomic_store(&done, 1);
    for (int i = 0; i < MAPPERS; ++i) pthread_join(threads[i], NULL);
}

int main(int argc, char **argv) {
    int rounds = argc > 1 ? atoi(argv[1]) : 500, ready[2], status;
    char byte = 0;
    pid_t parent = getpid();
    if (pipe(ready)) return 1;
    pid_t child = fork();
    if (child < 0) return 1;
    if (!child) {
        look_at(parent, rounds);
        close(ready[1]); // the parent has looked its fill too, once this end is closed and read
        pause();
    }
    close(ready[1]);
    look_at(child, rounds);
    if (read(ready[0], &byte, 1) != 0) return 1;
    kill(child, SIGKILL);
    if (waitpid(child, &status, 0) != child || !WIFSIGNALED(status) || WTERMSIG(status) != SIGKILL) return 1;
    puts("proc peers ok");
    return 0;
}
