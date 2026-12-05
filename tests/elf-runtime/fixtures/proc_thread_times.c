#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

static atomic_int running_tid;
static atomic_int finish;

static void *busy_thread(void *argument)
{
    (void)argument;
    atomic_store(&running_tid, (int)syscall(SYS_gettid));
    while (!atomic_load(&finish))
        atomic_signal_fence(memory_order_seq_cst);
    return NULL;
}

static int read_ticks(const char *path, unsigned long long *ticks)
{
    FILE *file = fopen(path, "r");
    if (!file) return errno;
    char stat[1024];
    int read = fgets(stat, sizeof(stat), file) != NULL;
    fclose(file);
    char *field = read ? strrchr(stat, ')') : NULL;
    if (!field) return EINVAL;

    /* Skip state through cmajflt. Fields 14 and 15 are utime and stime. */
    for (int i = 0; i < 12; ++i) {
        field = strchr(field + 1, ' ');
        if (!field) return EINVAL;
    }
    unsigned long long user, system;
    if (sscanf(field, "%llu %llu", &user, &system) != 2) return EINVAL;
    *ticks = user + system;
    return 0;
}

int main(void)
{
    pthread_t thread;
    if (pthread_create(&thread, NULL, busy_thread, NULL)) return 1;
    int tid = 0;
    for (int i = 0; i < 500 && !(tid = atomic_load(&running_tid)); ++i)
        poll(NULL, 0, 10);
    if (!tid) return 2;

    char path[80];
    snprintf(path, sizeof(path), "/proc/%d/task/%d/stat", (int)getpid(), tid);
    unsigned long long before, after;
    int error = read_ticks(path, &before);
    if (error) {
        fprintf(stderr, "%s: %s\n", path, strerror(error));
        return 3;
    }
    after = before;
    for (int i = 0; i < 500 && after == before; ++i) {
        poll(NULL, 0, 10);
        if (read_ticks(path, &after)) return 4;
    }
    if (after <= before) return 5;
    unsigned long long process_ticks;
    if (read_ticks("/proc/self/stat", &process_ticks) || process_ticks < after) return 6;

    atomic_store(&finish, 1);
    if (pthread_join(thread, NULL)) return 7;
    if (read_ticks(path, &after) != ENOENT) return 8;
    puts("live thread CPU time advanced in /proc");
    return 0;
}
