// What a guest process sees of the memory a guest process that ended before it had: with guest
// windows (ELFRUN_WINDOW, refactor/22-single-process.md, section 15.8) a new process in the same host
// process gets the window an ended one had. Run natively first: every check passes there.
//
//   fork_file DIR [EXEC_PATH]   DIR: a writable directory for the test's files; EXEC_PATH: this
//                               program, run again as "fork_file - fill|check ADDRESS"
//
// Prints "PASSED" and exits 0 when every check passes; otherwise names the first that does not.

#define _GNU_SOURCE
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static long page;
static const char *dir, *self_path;

static void check(int ok, const char *what) {
    if (ok) return;
    printf("FAILED %s (errno %d)\n", what, errno);
    fflush(stdout);
    exit(1);
}

static int wait_status(pid_t pid) {
    int status = -1;
    pid_t got;
    while ((got = waitpid(pid, &status, 0)) < 0 && errno == EINTR) {}
    check(got == pid, "waitpid returns the child");
    return status;
}

// ---- What a process gets of one that ended before it -------------------------------------------------

enum { MARK = 0x5a };
static const unsigned char code_one[] = {0xb8, 0x01, 0x00, 0x00, 0x00, 0xc3}; // mov eax, 1; ret
static const unsigned char code_two[] = {0xb8, 0x02, 0x00, 0x00, 0x00, 0xc3}; // mov eax, 2; ret

// At `address`: memory of its own, `fill` marked and code that returns `value` (fill), or memory of
// its own that must read zero, whose code it writes now must return `value` (check). The exit status
// says which part failed (0: none, 2: the mapping is not there).
static sigjmp_buf probe_jump;
static void on_probe_fault(int signal) { siglongjmp(probe_jump, signal); }

// Whether reading `address` faults (SIGSEGV), as where nothing is mapped.
static int faults(volatile const unsigned char *address) {
    struct sigaction action = {.sa_handler = on_probe_fault}, old;
    sigaction(SIGSEGV, &action, &old);
    int fault = sigsetjmp(probe_jump, 1) != 0;
    if (!fault) (void)*address;
    sigaction(SIGSEGV, &old, NULL);
    return fault;
}

static int at_address(uintptr_t address, int fill, int value) {
    size_t size = (size_t)(16 * page);
    // Nothing there yet: what an ended process had there is gone.
    if (!faults((const unsigned char *)address) || !faults((const unsigned char *)address + size - 1)) return 7;
    unsigned char *at = mmap((void *)address, size, PROT_READ | PROT_WRITE | PROT_EXEC,
                             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (at == MAP_FAILED) return errno == ENOMEM ? 2 : 3; // a linear window ends below a high address
    if (at != (unsigned char *)address) return 4;
    if (!fill) {
        for (size_t i = 0; i < size; ++i)
            if (at[i]) return 5;
    }
    if (fill) memset(at, MARK, size);
    memcpy(at, value == 1 ? code_one : code_two, sizeof(code_one));
    int got = ((int (*)(void))at)();
    return got == value ? 0 : 6;
}

// Processes one after another at the same addresses: those that fill and those that check, forked
// and started with posix_spawn, low and high in the address space. None sees another's memory or
// runs another's code.
static void recycled(void) {
    const uintptr_t low = UINT64_C(0x200000000), high = UINT64_C(0x600000000000);
    for (int round = 0; round < 6; ++round) {
        for (int which = 0; which < 2; ++which) {
            uintptr_t address = which ? high : low;
            int fill = !(round & 1), value = fill ? 1 : 2;
            int status;
            if (round < 4) {
                pid_t pid = fork();
                check(pid >= 0, "fork");
                if (!pid) _exit(at_address(address, fill, value));
                status = wait_status(pid);
            } else {
                char text[32];
                snprintf(text, sizeof(text), "%#lx", (unsigned long)address);
                char *arguments[] = {(char *)self_path, "-", fill ? "fill" : "check", text, NULL};
                pid_t pid;
                check(!posix_spawn(&pid, self_path, NULL, NULL, arguments, environ), "posix_spawn");
                status = wait_status(pid);
            }
            check(WIFEXITED(status), "recycled: the process exits");
            if (WEXITSTATUS(status) == 2 && which) continue; // no room up there
            if (WEXITSTATUS(status)) printf("recycled: round %d at %#lx: status %d\n", round,
                                            (unsigned long)address, WEXITSTATUS(status));
            check(WEXITSTATUS(status) == 0, "recycled: a new process's memory is its own");
        }
    }
}

int main(int argc, char **argv) {
    page = sysconf(_SC_PAGESIZE);
    if (argc == 4 && !strcmp(argv[1], "-")) {
        int fill = !strcmp(argv[2], "fill");
        return at_address((uintptr_t)strtoull(argv[3], NULL, 0), fill, fill ? 1 : 2);
    }
    dir = argc > 1 ? argv[1] : "/tmp";
    self_path = argc > 2 ? argv[2] : "/proc/self/exe";
    setvbuf(stdout, NULL, _IONBF, 0);
    recycled();
    printf("PASSED\n");
    return 0;
}
