// Translations shared by the processes of one host process (runtime/refactor/22-single-process.md,
// section 15.8; runtime/engine/shadow/x86_64.c, x86_shadow_fork_space): with guest windows a fork
// child runs in the host process of its parent, in an engine of its own that has a view of the
// instance's shared banks, and starts from what its parent shares. Whatever either process does to
// its code, neither may run the other's: each runs the code its own memory holds. Static, so that
// the program is an image the engine shares (core/task/image.h); built twice, with SHARE_FORK_VALUE
// 1 and 2, the same size at the same address (fixed-address), for `programs`.
//
//   share_fork patch     the parent calls share_fork_f (translated and shared), forks child A, then
//                        makes the page of share_fork_f writable and patches it to return another
//                        value; A checks that it still gets the old value, and child B, forked after
//                        the patch, that it gets the new one (B must not take the shared translation
//                        of the image as it was); both fork a grandchild that checks the same
//   share_fork jit       code the program writes into anonymous memory: the parent and a child each
//                        rewrite their copy of it many times, at once, and run each version
//   share_fork files     code in a file mapped privately (two files, the same size, different code):
//                        the parent maps the first, forks, and the parent and child then map the other
//                        over it in turns; each must run what it mapped
//   share_fork programs OTHER  runs this program and OTHER (the same build with the other value),
//                        fixed at the same address, in turns and at once, many times: each prints
//                        its own value
//   share_fork value     prints SHARE_FORK_VALUE
//
// Each prints PASSED, or why not, and exits 0 when it passed.

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef SHARE_FORK_VALUE
#define SHARE_FORK_VALUE 1
#endif

enum { PAGE = 4096 };

static int fail(const char *what) {
    printf("FAILED: %s (%s)\n", what, strerror(errno));
    fflush(stdout);
    return 1;
}

// Waits for `pid`: 0 when it exited 0.
static int reap(pid_t pid) {
    int status;
    return pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status) ? 0 : -1;
}

// ---- patch ----

// Alone on its page, which `patch` makes writable: the rest of the program's code is not on it.
__attribute__((noinline, aligned(PAGE), section(".text.share_fork_f"))) int share_fork_f(int x) {
    return x * 3 + 41;
}
__attribute__((used, aligned(PAGE), section(".text.share_fork_f"))) static void share_fork_after(void) {}

// Calls share_fork_f many times (through a pointer the compiler cannot see through, which it would
// otherwise answer itself): the result for x = 1, or -1 when the results disagree.
static int (*volatile f_pointer)(int) = share_fork_f;
__attribute__((noinline)) static int call_f(void) {
    int first = f_pointer(1);
    for (int i = 0; i < 1000; ++i)
        if (f_pointer(1) != first) return -1;
    return first;
}

// Child of `patch`: checks that share_fork_f gives `want`, and that a child of its own does too.
static int check_f(int want, const char *who) {
    if (call_f() != want) {
        printf("FAILED: %s ran share_fork_f as %d, not %d\n", who, call_f(), want);
        return 1;
    }
    pid_t grandchild = fork();
    if (!grandchild) _exit(call_f() == want ? 0 : 1);
    if (reap(grandchild)) {
        printf("FAILED: the child of %s did not run share_fork_f as %d\n", who, want);
        return 1;
    }
    return 0;
}

static int patch(void) {
    if (call_f() != 44) return fail("share_fork_f before the patch");
    int go[2];
    if (pipe(go)) return fail("pipe");
    pid_t a = fork();
    if (a < 0) return fail("fork");
    if (!a) {
        char c;
        close(go[1]);
        if (read(go[0], &c, 1) != 1) _exit(2);
        _exit(check_f(44, "child A (forked before the patch)"));
    }
    close(go[0]);
    // mov eax, 7; ret
    static const unsigned char code[] = {0xb8, 7, 0, 0, 0, 0xc3};
    unsigned char *page = (unsigned char *)((uintptr_t)share_fork_f & ~(uintptr_t)(PAGE - 1));
    if (mprotect(page, PAGE, PROT_READ | PROT_WRITE | PROT_EXEC)) return fail("mprotect");
    memcpy((void *)(uintptr_t)share_fork_f, code, sizeof(code));
    if (mprotect(page, PAGE, PROT_READ | PROT_EXEC)) return fail("mprotect back");
    if (call_f() != 7) return fail("share_fork_f after the patch, in the parent");
    if (write(go[1], "x", 1) != 1) return fail("write");
    close(go[1]);
    pid_t b = fork();
    if (!b) _exit(check_f(7, "child B (forked after the patch)"));
    if (reap(a) || reap(b)) return 1;
    printf("PASSED\n");
    return 0;
}

// ---- jit ----

// Writes `mov eax, value; ret` at `code`, through `writable` (the same memory) when the code is
// mapped twice, else making the page writable and executable again around the write.
static void emit(unsigned char *code, int value) {
    if (mprotect(code, PAGE, PROT_READ | PROT_WRITE)) _exit(3);
    code[0] = 0xb8;
    memcpy(code + 1, &value, 4);
    code[5] = 0xc3;
    if (mprotect(code, PAGE, PROT_READ | PROT_EXEC)) _exit(3);
}

static int run_jit(unsigned char *code, int base) {
    int (*f)(void) = (int (*)(void))(void *)code;
    for (int round = 0; round < 300; ++round) {
        int value = base + round;
        emit(code, value);
        for (int i = 0; i < 50; ++i)
            if (f() != value) {
                printf("FAILED: process %d ran version %d of its code as %d\n", (int)getpid(), value, f());
                return 1;
            }
    }
    return 0;
}

static int jit(void) {
    unsigned char *code = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (code == MAP_FAILED) return fail("mmap");
    emit(code, 1);
    if (((int (*)(void))(void *)code)() != 1) return fail("the first version");
    pid_t child = fork();
    if (child < 0) return fail("fork");
    if (!child) _exit(run_jit(code, 100000));
    int failed = run_jit(code, 200000);
    if (reap(child) || failed) return failed ? 1 : fail("the child's code");
    printf("PASSED\n");
    return 0;
}

// ---- files ----

// Writes a file of one page at `path` whose code returns `value`.
static int code_file(const char *path, int value) {
    unsigned char page[PAGE];
    memset(page, 0xcc, sizeof(page));
    page[0] = 0xb8;
    memcpy(page + 1, &value, 4);
    page[5] = 0xc3;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0700);
    if (fd < 0) return -1;
    int error = write(fd, page, sizeof(page)) != (ssize_t)sizeof(page);
    return close(fd) || error ? -1 : 0;
}

// Maps the file at `path` at `at` (NULL: anywhere): its address, or NULL.
static unsigned char *map_code(const char *path, unsigned char *at) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    void *code = mmap(at, PAGE, PROT_READ | PROT_EXEC, MAP_PRIVATE | (at ? MAP_FIXED : 0), fd, 0);
    close(fd);
    return code == MAP_FAILED ? NULL : code;
}

static int run_files(unsigned char *code, const char *paths[2], int values[2], int first) {
    int (*f)(void) = (int (*)(void))(void *)code;
    for (int round = 0; round < 200; ++round) {
        int which = (round + first) & 1;
        if (map_code(paths[which], code) != code) {
            printf("FAILED: mmap of %s\n", paths[which]);
            return 1;
        }
        for (int i = 0; i < 20; ++i)
            if (f() != values[which]) {
                printf("FAILED: process %d ran %s as %d\n", (int)getpid(), paths[which], f());
                return 1;
            }
    }
    return 0;
}

static int files(void) {
    char a[64], b[64];
    snprintf(a, sizeof(a), "/tmp/share_fork.%d.a", (int)getpid());
    snprintf(b, sizeof(b), "/tmp/share_fork.%d.b", (int)getpid());
    const char *paths[2] = {a, b};
    int values[2] = {1111, 2222};
    if (code_file(a, values[0]) || code_file(b, values[1])) return fail("the code files");
    unsigned char *code = map_code(a, NULL);
    if (!code || ((int (*)(void))(void *)code)() != values[0]) return fail("the first file's code");
    pid_t child = fork();
    if (child < 0) return fail("fork");
    if (!child) _exit(run_files(code, paths, values, 1));
    int failed = run_files(code, paths, values, 0);
    failed |= reap(child) != 0;
    unlink(a);
    unlink(b);
    if (failed) return 1;
    printf("PASSED\n");
    return 0;
}

// ---- programs ----

// Runs `path value` with its output on a pipe: its pid, the pipe's read end in *out.
static pid_t start(const char *path, int *out) {
    int pipes[2];
    if (pipe(pipes)) return -1;
    pid_t pid = fork();
    if (!pid) {
        dup2(pipes[1], 1);
        close(pipes[0]);
        close(pipes[1]);
        execl(path, path, "value", (char *)NULL);
        _exit(127);
    }
    close(pipes[1]);
    *out = pipes[0];
    return pid;
}

// The value the program `pid` printed on `out`, -1 when it did not end well.
static int value_of(pid_t pid, int out) {
    char text[32] = {0};
    ssize_t got = read(out, text, sizeof(text) - 1);
    close(out);
    return reap(pid) || got <= 0 ? -1 : atoi(text);
}

static int programs(const char *self, const char *other) {
    const char *paths[2] = {self, other};
    for (int round = 0; round < 40; ++round) {
        // In turns, then both at once.
        for (int i = 0; i < 2; ++i) {
            int out;
            pid_t pid = start(paths[i], &out);
            int value = value_of(pid, out);
            if (value != (i ? 3 - SHARE_FORK_VALUE : SHARE_FORK_VALUE)) {
                printf("FAILED: %s printed %d\n", paths[i], value);
                return 1;
            }
        }
        int outs[2];
        pid_t pids[2] = {start(paths[0], &outs[0]), start(paths[1], &outs[1])};
        int values[2] = {value_of(pids[0], outs[0]), value_of(pids[1], outs[1])};
        if (values[0] != SHARE_FORK_VALUE || values[1] != 3 - SHARE_FORK_VALUE) {
            printf("FAILED: at once, the two programs printed %d and %d\n", values[0], values[1]);
            return 1;
        }
    }
    printf("PASSED\n");
    return 0;
}

// Its value through a few calls, so that its code is several blocks that link to each other.
static int (*volatile step_pointer)(int);
__attribute__((noinline)) static int value_step(int x) { return x * 5 + SHARE_FORK_VALUE; }
__attribute__((noinline)) static int value(void) {
    step_pointer = value_step;
    return step_pointer(2) - 10;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    const char *mode = argc > 1 ? argv[1] : "";
    if (!strcmp(mode, "patch")) return patch();
    if (!strcmp(mode, "jit")) return jit();
    if (!strcmp(mode, "files")) return files();
    if (!strcmp(mode, "programs") && argc > 2) return programs(argv[0], argv[2]);
    if (!strcmp(mode, "value")) {
        printf("%d\n", value());
        return 0;
    }
    fprintf(stderr, "usage: share_fork patch | jit | files | programs OTHER | value\n");
    return 2;
}
