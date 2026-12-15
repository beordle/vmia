// What a fork child sees of its parent's private file mappings, and of the memory a guest process that
// ended before it had: with guest windows (--debug window, refactor/22-single-process.md, section
// 15.8) a fork child in the same host process maps the pages its parent never wrote from the file
// again rather than copying them, and a new process gets the window an ended one had. Run natively
// first: every check passes there.
//
//   fork_file DIR [EXEC_PATH]   DIR: a writable directory for the test's files; EXEC_PATH: this
//                               program, run again as "fork_file - fill|check ADDRESS"
//
// Prints "PASSED" and exits 0 when every check passes; otherwise names the first that does not.

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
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

enum { PAGES = 4 };
static long page;
static const char *dir, *self_path;

static void check(int ok, const char *what) {
    if (ok) return;
    printf("FAILED %s (errno %d)\n", what, errno);
    fflush(stdout);
    exit(1);
}

// In a child: the check's failure ends the child with status 1, which the parent reports.
static void child_check(int ok, const char *what) {
    if (ok) return;
    printf("FAILED in the child: %s (errno %d)\n", what, errno);
    fflush(stdout);
    _exit(1);
}

static int wait_status(pid_t pid) {
    int status = -1;
    pid_t got;
    while ((got = waitpid(pid, &status, 0)) < 0 && errno == EINTR) {}
    check(got == pid, "waitpid returns the child");
    return status;
}

static void wait_ok(pid_t pid, const char *what) {
    int status = wait_status(pid);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, what);
}

// A new file of PAGES pages, page i all 'A' + i (`base` + i), open for reading and writing.
static int new_file(char base) {
    char path[4096];
    snprintf(path, sizeof(path), "%s/fork_file.XXXXXX", dir);
    int fd = mkstemp(path);
    check(fd >= 0, "mkstemp");
    unlink(path);
    char *bytes = malloc((size_t)(PAGES * page));
    for (int i = 0; i < PAGES; ++i) memset(bytes + i * page, base + i, (size_t)page);
    check(write(fd, bytes, (size_t)(PAGES * page)) == PAGES * page, "write the file");
    free(bytes);
    return fd;
}

// Whether every byte of page `index` of `at` is `value`.
static int page_is(const char *at, int index, char value) {
    for (long i = 0; i < page; ++i)
        if (at[index * page + i] != value) return 0;
    return 1;
}

static char *map_private(int fd, int protection, off_t offset, int pages) {
    char *at = mmap(NULL, (size_t)(pages * page), protection, MAP_PRIVATE, fd, offset);
    check(at != MAP_FAILED, "mmap of the file");
    return at;
}

// Pages the parent wrote are the child's copies; the others read the file; the descriptor can be gone.
// Each process's writes are its own.
static void written(void) {
    int fd = new_file('A');
    char *at = map_private(fd, PROT_READ | PROT_WRITE, 0, PAGES);
    char *offset = map_private(fd, PROT_READ, 2 * page, 1);
    close(fd);
    memset(at + page, 'X', (size_t)page);
    check(page_is(at, 0, 'A'), "a page read before the fork");
    pid_t pid = fork();
    check(pid >= 0, "fork");
    if (!pid) {
        child_check(page_is(at, 0, 'A'), "written: a page the parent read");
        child_check(page_is(at, 1, 'X'), "written: a page the parent wrote");
        child_check(page_is(at, 2, 'C') && page_is(at, 3, 'D'), "written: pages the parent never touched");
        child_check(page_is(offset, 0, 'C'), "written: a mapping from an offset in the file");
        memset(at + 3 * page, 'Z', (size_t)page);
        memset(at + page, 'Y', (size_t)page);
        child_check(page_is(at, 3, 'Z') && page_is(at, 1, 'Y'), "written: the child's own writes");
        _exit(0);
    }
    wait_ok(pid, "written: the child");
    check(page_is(at, 1, 'X') && page_is(at, 3, 'D'), "written: the child's writes are not the parent's");
    munmap(at, (size_t)(PAGES * page));
    munmap(offset, (size_t)page);
}

// A page the parent wrote and then dropped (MADV_DONTNEED) reads the file again, in the child too.
static void dontneed(void) {
    int fd = new_file('A');
    char *at = map_private(fd, PROT_READ | PROT_WRITE, 0, PAGES);
    close(fd);
    memset(at, 'X', (size_t)(2 * page));
    check(!madvise(at, (size_t)page, MADV_DONTNEED), "madvise(MADV_DONTNEED)");
    check(page_is(at, 0, 'A') && page_is(at, 1, 'X'), "dontneed: the parent's pages");
    pid_t pid = fork();
    check(pid >= 0, "fork");
    if (!pid) {
        child_check(page_is(at, 0, 'A'), "dontneed: a dropped page reads the file");
        child_check(page_is(at, 1, 'X'), "dontneed: a written page");
        _exit(0);
    }
    wait_ok(pid, "dontneed: the child");
    munmap(at, (size_t)(PAGES * page));
}

// Written pages made read-only, and parts of the mapping with other protections: the child has the
// bytes and the protections.
static void protect(void) {
    int fd = new_file('A');
    char *at = map_private(fd, PROT_READ | PROT_WRITE, 0, PAGES);
    close(fd);
    memset(at, 'X', (size_t)page);
    check(!mprotect(at, (size_t)(2 * page), PROT_READ), "mprotect read-only");
    pid_t pid = fork();
    check(pid >= 0, "fork");
    if (!pid) {
        child_check(page_is(at, 0, 'X') && page_is(at, 1, 'B'), "protect: the read-only pages");
        child_check(page_is(at, 2, 'C'), "protect: a writable page");
        child_check(!mprotect(at, (size_t)page, PROT_READ | PROT_WRITE), "protect: mprotect in the child");
        at[0] = 'W';
        child_check(at[0] == 'W' && at[1] == 'X', "protect: a write in the child");
        _exit(0);
    }
    wait_ok(pid, "protect: the child");
    check(page_is(at, 0, 'X'), "protect: the parent's page");
    munmap(at, (size_t)(PAGES * page));
}

// A mapping moved (mremap) keeps its place in the file: its pages read the file there, and those
// written are the process's.
static void moved(void) {
    int fd = new_file('A');
    char *at = map_private(fd, PROT_READ | PROT_WRITE, 0, PAGES);
    close(fd);
    memset(at + page, 'X', (size_t)page);
    // Somewhere free of twice the size, then the last three pages there.
    char *room = mmap(NULL, (size_t)(2 * PAGES * page), PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(room != MAP_FAILED, "mmap room");
    char *to = mremap(at + page, (size_t)(3 * page), (size_t)(3 * page), MREMAP_MAYMOVE | MREMAP_FIXED, room + page);
    check(to == room + page, "mremap");
    check(page_is(to, 0, 'X') && page_is(to, 1, 'C'), "moved: the parent's pages");
    pid_t pid = fork();
    check(pid >= 0, "fork");
    if (!pid) {
        child_check(page_is(at, 0, 'A'), "moved: the page that stayed");
        child_check(page_is(to, 0, 'X'), "moved: a written page");
        child_check(page_is(to, 1, 'C') && page_is(to, 2, 'D'), "moved: pages that read the file");
        _exit(0);
    }
    wait_ok(pid, "moved: the child");
    munmap(at, (size_t)page);
    munmap(room, (size_t)(2 * PAGES * page));
}

// Two files next to each other with the same protection: each page is its own file's.
static void neighbours(void) {
    int first = new_file('A'), second = new_file('a');
    char *at = map_private(first, PROT_READ, 0, 2);
    check(mmap(at + page, (size_t)page, PROT_READ, MAP_PRIVATE | MAP_FIXED, second, page) == at + page,
          "mmap of the second file next to the first");
    close(first);
    close(second);
    pid_t pid = fork();
    check(pid >= 0, "fork");
    if (!pid) {
        child_check(page_is(at, 0, 'A') && page_is(at, 1, 'b'), "neighbours: each file's page");
        _exit(0);
    }
    wait_ok(pid, "neighbours: the child");
    munmap(at, (size_t)(2 * page));
}

// A page of a private mapping that neither process wrote shows what the file holds now (the page
// cache's), in the child as in the parent: a write to the file after the fork reaches both. A page
// written before the fork stays the process's.
static void file_changed(void) {
    int fd = new_file('A');
    char *at = map_private(fd, PROT_READ | PROT_WRITE, 0, PAGES);
    check(page_is(at, 0, 'A'), "changed: a page read before the fork");
    memset(at + 3 * page, 'X', (size_t)page);
    char *before = malloc((size_t)page);
    memset(before, 'P', (size_t)page);
    check(pwrite(fd, before, (size_t)page, page) == page, "pwrite before the fork");
    check(page_is(at, 1, 'P'), "changed: the parent sees the file's new bytes");
    int go[2], done[2];
    check(!pipe(go) && !pipe(done), "pipe");
    pid_t pid = fork();
    check(pid >= 0, "fork");
    if (!pid) {
        char byte;
        child_check(page_is(at, 1, 'P'), "changed: the file's bytes from before the fork");
        child_check(read(go[0], &byte, 1) == 1, "changed: wait for the parent");
        child_check(page_is(at, 0, 'Q') && page_is(at, 2, 'R'), "changed: the file's bytes from after the fork");
        child_check(page_is(at, 3, 'X'), "changed: a page written before the fork");
        _exit(0);
    }
    memset(before, 'Q', (size_t)page);
    check(pwrite(fd, before, (size_t)page, 0) == page, "pwrite after the fork");
    memset(before, 'R', (size_t)page);
    check(pwrite(fd, before, (size_t)page, 2 * page) == page, "pwrite after the fork");
    check(page_is(at, 0, 'Q') && page_is(at, 2, 'R'), "changed: the parent sees the file's new bytes");
    check(write(go[1], "g", 1) == 1, "changed: tell the child");
    wait_ok(pid, "changed: the child");
    check(page_is(at, 3, 'X'), "changed: the parent's written page");
    close(fd);
    free(before);
    munmap(at, (size_t)(PAGES * page));
}

// ---- What a process gets of one that ended before it -------------------------------------------------

enum { MARK = 0x5a };
#if defined(__aarch64__)
static const unsigned char code_one[] = {0x20, 0x00, 0x80, 0x52, 0xc0, 0x03, 0x5f, 0xd6}; // mov w0, #1; ret
static const unsigned char code_two[] = {0x40, 0x00, 0x80, 0x52, 0xc0, 0x03, 0x5f, 0xd6}; // mov w0, #2; ret
#else
static const unsigned char code_one[] = {0xb8, 0x01, 0x00, 0x00, 0x00, 0xc3}; // mov eax, 1; ret
static const unsigned char code_two[] = {0xb8, 0x02, 0x00, 0x00, 0x00, 0xc3}; // mov eax, 2; ret
#endif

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
    __builtin___clear_cache((char *)at, (char *)at + sizeof(code_one)); // nothing to do on x86-64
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
    written();
    dontneed();
    protect();
    moved();
    neighbours();
    file_changed();
    recycled();
    printf("PASSED\n");
    return 0;
}
