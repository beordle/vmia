// /proc/PID/status and /proc/PID/maps as Linux's fs/proc/array.c and task_mmu.c show them.
//
// status: the fields in Linux's order, the signal lines (SigQ, SigPnd, ShdPnd, SigBlk, SigIgn,
// SigCgt) of the process itself, of another of its threads (task/TID/status) and of another
// process, its Umask and TracerPid. maps, statm: another process's, to whoever ptrace's
// PTRACE_MODE_READ_FSCREDS lets read it (its own user, root), the lines the process reads of itself;
// EACCES to another user. Run natively (as root) and under vmia; prints PASSED.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;

static void check(int ok, const char *what) {
    printf("%s %s\n", ok ? "ok" : "FAILED", what);
    if (!ok) ++failures;
}

// The file's bytes in `buffer` (NUL-terminated): their count, or -errno.
static long slurp(const char *path, char *buffer, size_t capacity) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -errno;
    size_t got = 0;
    for (;;) {
        ssize_t n = read(fd, buffer + got, capacity - 1 - got);
        if (n < 0) {
            int error = errno;
            close(fd);
            return -error;
        }
        if (n == 0 || got + (size_t)n >= capacity - 1) {
            got += (size_t)n;
            break;
        }
        got += (size_t)n;
    }
    close(fd);
    buffer[got] = 0;
    return (long)got;
}

// The value of line "NAME:\t..." of `text`, or NULL.
static const char *field(const char *text, const char *name, char *out, size_t size) {
    size_t length = strlen(name);
    for (const char *line = text; line && *line; line = strchr(line, '\n') ? strchr(line, '\n') + 1 : NULL) {
        if (!strncmp(line, name, length) && line[length] == ':') {
            const char *value = line + length + 1;
            while (*value == '\t' || *value == ' ') ++value;
            const char *end = strchr(value, '\n');
            size_t n = end ? (size_t)(end - value) : strlen(value);
            if (n >= size) n = size - 1;
            memcpy(out, value, n);
            out[n] = 0;
            return out;
        }
    }
    return NULL;
}

static int hex_is(const char *text, const char *name, uint64_t want) {
    char value[64];
    if (!field(text, name, value, sizeof(value))) {
        printf("  no %s\n", name);
        return 0;
    }
    uint64_t got = strtoull(value, NULL, 16);
    if (got != want || strlen(value) != 16)
        printf("  %s: %s, expected %016llx\n", name, value, (unsigned long long)want);
    return got == want && strlen(value) == 16;
}

static uint64_t bit(int signal) { return UINT64_C(1) << (signal - 1); }

enum { RT = 40 }; // a real-time signal no C library takes for itself

static void handler(int signal) { (void)signal; }

static void catch(int signal) {
    struct sigaction action = {.sa_handler = handler};
    sigaction(signal, &action, NULL);
}

// Fields every Linux since 4.1 shows, in its order (fs/proc/array.c, proc_pid_status); not all of them
// (vmia has no context switch counts).
static const char *const order[] = {
    "Name", "Umask", "State", "Tgid", "Ngid", "Pid", "PPid", "TracerPid", "Uid", "Gid", "FDSize", "Groups",
    "NStgid", "NSpid", "NSpgid", "NSsid", "VmSize", "VmRSS", "Threads", "SigQ", "SigPnd", "ShdPnd", "SigBlk",
    "SigIgn", "SigCgt", "CapInh", "CapPrm", "CapEff", "CapBnd", "CapAmb", "NoNewPrivs", "Seccomp",
    "Cpus_allowed", "Cpus_allowed_list", "Mems_allowed", "Mems_allowed_list",
};

static void check_order(const char *text) {
    const char *at = text;
    int ok = 1;
    for (size_t i = 0; i < sizeof(order) / sizeof(order[0]); ++i) {
        size_t length = strlen(order[i]);
        const char *line = at;
        while (line && *line && !(!strncmp(line, order[i], length) && line[length] == ':'))
            line = strchr(line, '\n') ? strchr(line, '\n') + 1 : NULL;
        if (!line || !*line) {
            printf("  %s missing or out of order\n", order[i]);
            ok = 0;
            continue;
        }
        at = line;
    }
    check(ok, "status: Linux's fields in Linux's order");
}

static int sigq_ok(const char *text, unsigned least) {
    char value[64];
    if (!field(text, "SigQ", value, sizeof(value))) return 0;
    char *slash = strchr(value, '/');
    if (!slash) return 0;
    unsigned long queued = strtoul(value, NULL, 10);
    unsigned long limit = strtoul(slash + 1, NULL, 10);
    struct rlimit rlimit;
    getrlimit(RLIMIT_SIGPENDING, &rlimit);
    if (queued < least || limit != (unsigned long)rlimit.rlim_cur)
        printf("  SigQ: %s, expected at least %u/%lu\n", value, least, (unsigned long)rlimit.rlim_cur);
    return queued >= least && limit == (unsigned long)rlimit.rlim_cur;
}

// Field `index` (1-based) of a /proc/PID/stat line.
static unsigned long long stat_field(const char *line, int index) {
    const char *at = strrchr(line, ')'); // field 2 may hold spaces
    if (!at) return ~0ull;
    int field = 2;
    for (const char *p = at + 1; *p; ++p)
        if (*p == ' ' && ++field == index) return strtoull(p + 1, NULL, 10);
    return ~0ull;
}

static char text[1 << 16];
static char maps_self[1 << 20], maps_other[1 << 20];

// ---- Another thread ----

static int to_thread[2], from_thread[2];
static pid_t thread_tid;

static void *thread_main(void *unused) {
    (void)unused;
    sigset_t extra;
    sigemptyset(&extra);
    sigaddset(&extra, RT + 1);
    pthread_sigmask(SIG_BLOCK, &extra, NULL);
    thread_tid = (pid_t)syscall(SYS_gettid);
    char byte = 1;
    if (write(from_thread[1], &byte, 1) != 1) return NULL;
    if (read(to_thread[0], &byte, 1) != 1) return NULL;
    return NULL;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    pid_t self = getpid();

    // What it inherited (a shell ignores SIGINT and SIGQUIT for a background job) goes first.
    for (int number = 1; number < 32; ++number)
        if (number != SIGKILL && number != SIGSTOP) signal(number, SIG_DFL);
    // Dispositions and the mask; a signal pending for the thread, two queued for the process.
    sigset_t blocked;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGUSR1);
    sigaddset(&blocked, RT);
    sigprocmask(SIG_SETMASK, &blocked, NULL);
    signal(SIGUSR2, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);
    catch(SIGHUP);
    catch(SIGTERM);
    umask(022);
    syscall(SYS_tgkill, self, (pid_t)syscall(SYS_gettid), SIGUSR1);
    union sigval value = {0};
    sigqueue(self, RT, value);
    sigqueue(self, RT, value);
    const uint64_t mask = bit(SIGUSR1) | bit(RT), ignored = bit(SIGUSR2) | bit(SIGPIPE);

    long got = slurp("/proc/self/status", text, sizeof(text));
    check(got > 0, "status: read");
    check_order(text);
    check(hex_is(text, "SigPnd", bit(SIGUSR1)), "status: SigPnd, the thread's own pending signals");
    check(hex_is(text, "ShdPnd", bit(RT)), "status: ShdPnd, the process's");
    check(hex_is(text, "SigBlk", mask), "status: SigBlk");
    check(hex_is(text, "SigIgn", ignored), "status: SigIgn");
    check(hex_is(text, "SigCgt", bit(SIGHUP) | bit(SIGTERM)), "status: SigCgt");
    check(sigq_ok(text, 3), "status: SigQ, queued/RLIMIT_SIGPENDING");
    char line[64];
    check(field(text, "Umask", line, sizeof(line)) && !strcmp(line, "0022"), "status: Umask");
    check(field(text, "TracerPid", line, sizeof(line)) && !strcmp(line, "0"), "status: TracerPid 0");
    // A process inherits its parent's filters, and a CI runner's service may run under one: a mode.
    check(field(text, "Seccomp", line, sizeof(line)) && line[0] >= '0' && line[0] <= '2' && !line[1],
          "status: Seccomp, a mode");
    // stat's fields 31 to 34: the first 31 signals of the same masks, the thread's pending.
    got = slurp("/proc/self/stat", text, sizeof(text));
    const unsigned long long low = 0x7fffffff;
    check(got > 0 && stat_field(text, 31) == (bit(SIGUSR1) & low) && stat_field(text, 32) == (mask & low) &&
              stat_field(text, 33) == (ignored & low) && stat_field(text, 34) == ((bit(SIGHUP) | bit(SIGTERM)) & low),
          "stat: signal, blocked, sigignore, sigcatch");
    // A program started as its user is dumpable (and may be read by that user's other processes).
    check(prctl(PR_GET_DUMPABLE, 0, 0, 0, 0) == 1, "dumpable");

    // Another thread of the process: its own mask and pending signals, the process's shared.
    if (pipe(to_thread) || pipe(from_thread)) return 125;
    pthread_t thread;
    pthread_create(&thread, NULL, thread_main, NULL);
    char byte;
    if (read(from_thread[0], &byte, 1) != 1) return 125;
    syscall(SYS_tgkill, self, thread_tid, SIGUSR1);
    char path[64];
    snprintf(path, sizeof(path), "/proc/self/task/%d/status", (int)thread_tid);
    got = slurp(path, text, sizeof(text));
    check(got > 0, "task/TID/status: read");
    check(hex_is(text, "SigPnd", bit(SIGUSR1)), "task/TID/status: SigPnd, that thread's");
    check(hex_is(text, "ShdPnd", bit(RT)), "task/TID/status: ShdPnd");
    check(hex_is(text, "SigBlk", mask | bit(RT + 1)), "task/TID/status: SigBlk, that thread's");
    snprintf(path, sizeof(path), "/proc/%d/status", (int)thread_tid);
    got = slurp(path, text, sizeof(text));
    check(got > 0 && hex_is(text, "SigBlk", mask | bit(RT + 1)), "/proc/TID/status: SigBlk, that thread's");
    // The process's own, from another thread.
    got = slurp("/proc/self/status", text, sizeof(text));
    check(got > 0 && hex_is(text, "SigBlk", mask) && hex_is(text, "SigPnd", bit(SIGUSR1)),
          "status: the first thread's, read while another runs");
    byte = 0;
    if (write(to_thread[1], &byte, 1) != 1) return 125;
    pthread_join(thread, NULL);

    // Another process: its signals, umask and memory map, as it reads them itself.
    int ready[2], go[2];
    if (pipe(ready) || pipe(go)) return 125;
    pid_t child = fork();
    if (child == 0) {
        umask(027);
        signal(SIGTERM, SIG_DFL);
        sigset_t more;
        sigemptyset(&more);
        sigaddset(&more, RT + 1);
        sigprocmask(SIG_BLOCK, &more, NULL);
        syscall(SYS_tgkill, getpid(), getpid(), SIGUSR1);
        sigqueue(getpid(), RT, value);
        int exe = open("/proc/self/exe", O_RDONLY);
        void *file = exe < 0 ? MAP_FAILED : mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, exe, 0);
        void *none = mmap(NULL, 3 * 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (file == MAP_FAILED || none == MAP_FAILED) _exit(3);
        // Enough mappings that another process's read takes more than one request of it.
        char *many = mmap(NULL, 1000 * 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (many == MAP_FAILED) _exit(3);
        for (int page = 0; page < 1000; page += 2) mprotect(many + page * 4096, 4096, PROT_NONE);
        long n = slurp("/proc/self/maps", maps_self, sizeof(maps_self));
        if (n <= 0) _exit(4);
        // What it read, then nothing that maps or unmaps until it is told to end.
        size_t sent = 0;
        while (sent < (size_t)n) {
            ssize_t w = write(ready[1], maps_self + sent, (size_t)n - sent);
            if (w <= 0) _exit(5);
            sent += (size_t)w;
        }
        close(ready[1]);
        if (read(go[0], &byte, 1) < 0) _exit(6);
        _exit(0);
    }
    close(ready[1]);
    close(go[0]);
    size_t have = 0;
    for (;;) {
        ssize_t r = read(ready[0], maps_self + have, sizeof(maps_self) - 1 - have);
        if (r <= 0) break;
        have += (size_t)r;
    }
    maps_self[have] = 0;
    check(have > 0, "child: read its own maps");
    snprintf(path, sizeof(path), "/proc/%d/maps", (int)child);
    got = slurp(path, maps_other, sizeof(maps_other));
    check(got > 0, "maps of another process of the same user: readable");
    check(got > 0 && (size_t)got == have && !memcmp(maps_self, maps_other, have),
          "maps of another process: what it reads of itself");
    if (got > 0 && ((size_t)got != have || memcmp(maps_self, maps_other, have)))
        printf("--- its own:\n%s--- read by another:\n%s---\n", maps_self, maps_other);
    char exe[512];
    ssize_t exe_length = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    exe[exe_length > 0 ? exe_length : 0] = 0;
    check(exe_length > 0 && strstr(maps_other, exe) != NULL, "maps of another process: its file mappings named");
    check(strstr(maps_other, "---p 00000000 00:00 0") != NULL, "maps of another process: its PROT_NONE mapping");

    snprintf(path, sizeof(path), "/proc/%d/status", (int)child);
    got = slurp(path, text, sizeof(text));
    check(got > 0, "status of another process: read");
    check_order(text);
    check(hex_is(text, "SigPnd", bit(SIGUSR1)), "status of another process: SigPnd");
    check(hex_is(text, "ShdPnd", bit(RT)), "status of another process: ShdPnd");
    check(hex_is(text, "SigBlk", mask | bit(RT + 1)), "status of another process: SigBlk");
    check(hex_is(text, "SigIgn", ignored), "status of another process: SigIgn");
    check(hex_is(text, "SigCgt", bit(SIGHUP)), "status of another process: SigCgt");
    check(field(text, "Umask", line, sizeof(line)) && !strcmp(line, "0027"), "status of another process: Umask");
    char vmsize[64];
    check(field(text, "VmSize", vmsize, sizeof(vmsize)) && strtoul(vmsize, NULL, 10) > 0,
          "status of another process: VmSize");
    snprintf(path, sizeof(path), "/proc/%d/statm", (int)child);
    got = slurp(path, line, sizeof(line));
    check(got > 0 && strtoul(line, NULL, 10) * 4 == strtoul(vmsize, NULL, 10),
          "statm of another process: its size, as status's VmSize");
    if (write(go[1], &byte, 1) != 1) return 125;
    int status;
    waitpid(child, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "child: ended well");

    // TracerPid of a traced process.
    child = fork();
    if (child == 0) {
        ptrace(PTRACE_TRACEME, 0, NULL, NULL);
        raise(SIGSTOP);
        _exit(0);
    }
    waitpid(child, &status, WUNTRACED);
    snprintf(path, sizeof(path), "/proc/%d/status", (int)child);
    got = slurp(path, text, sizeof(text));
    snprintf(vmsize, sizeof(vmsize), "%d", (int)self);
    check(got > 0 && field(text, "TracerPid", line, sizeof(line)) && !strcmp(line, vmsize),
          "status: TracerPid of a traced process");
    kill(child, SIGKILL);
    waitpid(child, &status, 0);

    // Another user may not read this process's map, but its status.
    if (getuid() == 0) {
        child = fork();
        if (child == 0) {
            if (setresgid(1000, 1000, 1000) || setresuid(1000, 1000, 1000)) _exit(10);
            char p[64];
            snprintf(p, sizeof(p), "/proc/%d/maps", (int)self);
            int fd = open(p, O_RDONLY);
            if (fd >= 0) _exit(11);
            if (errno != EACCES) _exit(12);
            snprintf(p, sizeof(p), "/proc/%d/status", (int)self);
            fd = open(p, O_RDONLY);
            _exit(fd < 0 ? 13 : 0);
        }
        waitpid(child, &status, 0);
        check(WIFEXITED(status) && WEXITSTATUS(status) == 0,
              "another user: maps EACCES, status readable");
        if (!WIFEXITED(status) || WEXITSTATUS(status)) printf("  child status %#x\n", status);
    }

    printf(failures ? "FAILED (%d)\n" : "PASSED\n", failures);
    return failures ? 1 : 0;
}
