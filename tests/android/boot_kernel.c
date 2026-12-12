// Linux interfaces used during boot. The shared futex must survive closing
// both descriptions and remapping one inode read-only at another address.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "line %d %s errno=%d\n", __LINE__, #e, errno); return 1; } } while (0)

static int file_text(const char *name, char *out, size_t cap) {
    int fd = open(name, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, out, cap - 1);
    close(fd);
    if (n < 0) return -1;
    out[n] = 0;
    return 0;
}

static int put(const char *name, const char *text) {
    int fd = open(name, O_WRONLY);
    if (fd < 0) return -1;
    ssize_t n = write(fd, text, strlen(text));
    int err = errno;
    close(fd);
    errno = err;
    return n == (ssize_t)strlen(text) ? 0 : -1;
}

static int sharing(void) {
    const char *path = "/dev/shm/futex-file";
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0 && !ftruncate(fd, 8192));
    int *w = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(w != MAP_FAILED && !close(fd));
    int sync[2];
    CHECK(!pipe(sync));
    int pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        fd = open(path, O_RDONLY);
        int *r = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 4096);
        CHECK(r != MAP_FAILED && r != w + 1024);
        CHECK(!close(fd) && !unlink(path));
        CHECK(write(sync[1], "!", 1) == 1);
        struct timespec limit = {3, 0};
        CHECK(!syscall(SYS_futex, r, FUTEX_WAIT, 0, &limit, NULL, 0));
        _exit(0);
    }
    char byte;
    CHECK(read(sync[0], &byte, 1) == 1);
    long n = 0;
    for (int tries = 0; !n && tries < 200; ++tries) {
        usleep(1000);
        CHECK(!syscall(SYS_futex, w, FUTEX_WAKE, 1, NULL, NULL, 0));
        n = syscall(SYS_futex, w + 1024, FUTEX_WAKE, 1, NULL, NULL, 0);
    }
    CHECK(n == 1);
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && status == 0);
    return 0;
}

// Keep all the namespaces live at once. A sequence of short-lived children
// would exercise slot reuse without covering the application's fan-out.
static int namespaces(void) {
    int gate[2], ready[2], pids[20];
    CHECK(!pipe(gate) && !pipe(ready));
    for (unsigned i = 0; i < 20; ++i) {
        pids[i] = fork();
        CHECK(pids[i] >= 0);
        if (!pids[i]) {
            close(gate[1]);
            char ok = unshare(CLONE_NEWNS) == 0;
            CHECK(write(ready[1], &ok, 1) == 1);
            CHECK(read(gate[0], &ok, 1) == 0);
            _exit(0);
        }
    }
    close(ready[1]);
    for (unsigned i = 0; i < 20; ++i) {
        char ok;
        CHECK(read(ready[0], &ok, 1) == 1 && ok);
    }
    close(gate[1]);
    for (unsigned i = 0; i < 20; ++i) {
        int status;
        CHECK(waitpid(pids[i], &status, 0) == pids[i] && !status);
    }
    close(gate[0]);
    close(ready[0]);
    return 0;
}

int main(int argc, char **argv) {
    char buf[4096];
    if (argc > 1 && !strcmp(argv[1], "namespaces")) return namespaces();
    if (argc > 1 && !strcmp(argv[1], "psi")) {
        CHECK(!chmod("/proc/pressure/memory", 0666));
        CHECK(!setuid(1234));
        int ret = put("/proc/pressure/memory", "some 15000 1000000");
        if (argc == 2) CHECK(ret < 0 && errno == EINVAL);
        else CHECK(!ret);
        return 0;
    }
    CHECK(!sharing());
    struct sysinfo info;
    CHECK(!sysinfo(&info) && info.uptime >= 0 && info.uptime < 60);
    CHECK(!file_text("/proc/meminfo", buf, sizeof(buf)));
    unsigned long total;
    CHECK(sscanf(buf, "MemTotal: %lu", &total) == 1 && total == info.totalram / 1024);
    CHECK(!file_text("/proc/self/statm", buf, sizeof(buf)));
    unsigned long total_pages, pages;
    CHECK(sscanf(buf, "%lu %lu", &total_pages, &pages) == 2 && pages && total_pages >= pages);
    CHECK(!file_text("/proc/self/status", buf, sizeof(buf)));
    CHECK(strstr(buf, "VmRSS:") && strstr(buf, "VmSize:"));
    const char *adj = "/proc/self/oom_score_adj";
    CHECK(put(adj, "-1001") && errno == EINVAL);
    CHECK(!put(adj, "-900\n") && !file_text(adj, buf, sizeof(buf)) && !strcmp(buf, "-900\n"));
    int child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(!file_text(adj, buf, sizeof(buf)) && !strcmp(buf, "-900\n"));
        CHECK(!put(adj, "400"));
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    CHECK(!file_text(adj, buf, sizeof(buf)) && !strcmp(buf, "-900\n"));

    const char *lock = "/sys/power/wake_lock", *unlock = "/sys/power/wake_unlock";
    CHECK(!mount("debugfs", "/sys/kernel/debug", "debugfs", 0, "mode=755"));
    CHECK(put(unlock, "unknown") && errno == EINVAL);
    CHECK(!put(lock, "vmia\n") && !put(lock, "vmia"));
    CHECK(!file_text(lock, buf, sizeof(buf)) && !strcmp(buf, "vmia\n"));
    CHECK(!put(unlock, "vmia"));
    CHECK(!put(lock, "vmia 2000000\n"));
    usleep(20000);
    CHECK(!file_text(unlock, buf, sizeof(buf)) && !strcmp(buf, "vmia\n"));
    CHECK(!file_text("/sys/kernel/debug/wakeup_sources", buf, sizeof(buf)));
    const char *row = strstr(buf, "\nvmia");
    unsigned active, events, expired;
    CHECK(row && sscanf(row, " vmia %u %u %*u %u", &active, &events, &expired) == 3);
    CHECK(active == 2 && events == 3 && expired == 1);
    CHECK(!umount("/sys/kernel/debug"));
    for (unsigned n = 0; n < 127; ++n) {
        snprintf(buf, sizeof(buf), "source-%u", n);
        CHECK(!put(lock, buf));
    }
    CHECK(put(lock, "overflow") && errno == ENOSPC);
    CHECK(!put(unlock, "source-1") && !put(lock, "source-1"));
    puts("shared tmpfs futex, boot clock, OOM adjustment and wakeup sources passed");
    return 0;
}
