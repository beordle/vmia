// Guest program for tests/perf/bench.py (mem.forks-*): many processes running the same code, for
// measuring what each of them costs in memory. The parent forks N children; each child runs a
// little of the C library (formatting, sorting, string functions), so that its code is translated,
// and reports ready. Once all are ready the parent prints "ready" and waits until its standard
// input closes; then every child exits.
//
//   forks [N]   N children (default 16)

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int compare(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static unsigned work(unsigned seed) {
    char buffers[64][32];
    char *items[64];
    for (unsigned i = 0; i < 64; ++i) {
        snprintf(buffers[i], sizeof(buffers[i]), "%08x-%u-%g", seed * 2654435761u + i * 40503u, i, i / 3.0);
        items[i] = buffers[i];
    }
    qsort(items, 64, sizeof(items[0]), compare);
    unsigned sum = 0;
    for (unsigned i = 0; i < 64; ++i) sum = sum * 31 + (unsigned)strlen(items[i]) + (unsigned char)items[i][0];
    return sum;
}

int main(int argc, char **argv) {
    unsigned count = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 10) : 16;
    int ready[2], release[2];
    if (pipe(ready) || pipe(release)) return 1;
    work(0);
    for (unsigned i = 0; i < count; ++i) {
        pid_t pid = fork();
        if (pid < 0) return 1;
        if (!pid) {
            close(ready[0]);
            close(release[1]);
            unsigned sum = work(i + 1);
            char byte = (char)sum;
            if (write(ready[1], &byte, 1) != 1) _exit(1);
            // Blocks until the parent closes its end.
            while (read(release[0], &byte, 1) > 0) {}
            _exit(0);
        }
    }
    close(ready[1]);
    close(release[0]);
    char byte;
    for (unsigned i = 0; i < count; ++i)
        if (read(ready[0], &byte, 1) != 1) return 1;
    printf("ready %u\n", count);
    fflush(stdout);
    char line[16];
    while (fgets(line, sizeof(line), stdin)) {}
    close(release[1]);
    int status, failed = 0;
    while (wait(&status) > 0) failed |= !WIFEXITED(status) || WEXITSTATUS(status);
    return failed;
}
