// Guest program for tests/linux/run.sh: exercises the system calls the Linux worker answers and,
// for the engines that translate, code the guest writes at run time. Built as a static musl
// x86-64 executable, both ET_EXEC and static PIE, and as a dynamically linked host program. The
// file system checks work in a new directory below /tmp, which the guest's root must have.
//
//   smoke            run every check, print "ok NAME" or "FAIL NAME: ...", exit 0 if all pass
//   smoke exit N     exit with status N
//   smoke stdio      fstat the standard streams (a host file's under wine), print "stdio ok"
//   smoke fault      dereference a null pointer
//   smoke isa        run one instruction of each of AVX2, BMI2, MOVBE, AVX-512 and AVX512-FP16,
//                    and LZCNT, and print what came of each, for tests/linux/run.sh to compare;
//                    then AVX2 again under a SIGILL handler that returns past it (isa skip)
//   smoke xstate     check the signal frame's fpstate against CPUID and XGETBV, AT_MINSIGSTKSZ,
//                    vector registers coming back from the frame, and a small alternate stack;
//                    print what it found, exit 0 if it is as Linux has it on this CPU
//   smoke stack-pointer
//                    RSP's own arithmetic (LEA, AND, XCHG, CMOV, LEAVE, CALL and RET) and reads
//                    of it as a value, checked against what the CPU gives; exit 0 if all are so
//   smoke insn       run the instructions an instruction policy covers (CPUID, RDTSC, RDTSCP,
//                    RDRAND) and print what they return, for tests/linux/run.sh to compare
//   smoke child X    print "child X" and exit with status 3 when the thread is the process's first
//                    (4 when not): what the process checks execute
//   smoke pause      wait for a signal: a program other processes look at in /proc
//   smoke sigchld N  N rounds of fork, _exit and waitpid; print how many SIGCHLDs arrived only
//                    after the wait returned (a stress test of their order), exit 1 if any did
//   smoke overlay    run the checks of a root file system that is an overlay (core/fs/overlayfs.h)
//                    over the lower layer "smoke overlay-lower" makes; they change the overlay
//   smoke overlay-lower DIR
//                    make that lower layer in DIR, which must not exist (run on the host)
//   smoke statwalk DIR
//                    print every entry below DIR (DIR's mount only) in name order: what lstat
//                    says of it but its access time, a link's target and what stat says through
//                    it, whether a regular file opens, a directory's listing; for comparing a
//                    root with and without the index of an immutable root (core/fs/indexfs.h)
//   smoke immutable  run the checks of an immutable root that is the overlay lower layer
//                    ("smoke overlay-lower") with nothing above it: read-only, names from memory
//   smoke immutable-changed
//                    with that layer below an overlay: write /ready, then expect /etc/issue,
//                    which the host changes once /ready appears, to fail to open with ESTALE
//   smoke mount-fork as root, in a mount namespace of its own: mount a proc file system at run
//                    time, open /dev/null and that mount's version file, and hand both to a fork
//                    child and to a vfork child's execve (smoke mount-fork-child FD FD NS), which
//                    each check them: /dev/null writes, version reads "Linux version", and the
//                    exec'd child's ns/mnt is NS, the parent's. A
//                    descriptor of a mount the process started with keeps its mount when the later
//                    one comes before it in the process's table, and one of the later mount
//                    finds it in the child. The fork child is in the parent's namespace: it opens
//                    the version file by name, its ns/mnt is the parent's, and a tmpfs it mounts
//                    is the parent's (ok mount-fork-shared)

#define _GNU_SOURCE
#include <dirent.h>
#include <sys/un.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/filter.h>
#include <linux/futex.h>
#include <linux/seccomp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <sys/statfs.h>
#include <sys/sysinfo.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

static int failures;
// The names of the checks that failed, for the end of the output: what a log that keeps only its
// last lines shows (the flaky runner's summary, tests/flaky).
static char failed_names[512];

static void report(const char *name, int ok, const char *detail) {
    if (ok) printf("ok %s\n", name);
    else {
        printf("FAIL %s: %s (errno %d)\n", name, detail, errno);
        ++failures;
        size_t at = strlen(failed_names);
        if (at < sizeof failed_names - 1) snprintf(failed_names + at, sizeof failed_names - at, " %s", name);
    }
}

// The end line of a run: PASSED, or FAILED after a line that names the checks that failed.
static void print_verdict(void) {
    if (failures) printf("failed checks:%s\n", failed_names);
    printf("%s\n", failures ? "FAILED" : "PASSED");
}

// Where Linux's user address space ends on this machine (TASK_SIZE_MAX): 2^47 less a page with
// four levels of page tables, 2^56 less a page with five (LA57, Intel's since Ice Lake server: Linux
// lets a mapping there be named, by MAP_FIXED or a hint, and takes an FS or GS base there). Learned
// from the kernel that runs the program rather than assumed: under vmia it is the guest's (four
// levels: GuestAbi.task_size, runtime/abi/x86_64/signal_frame.c) whatever the host has; natively
// the host's. The page below 2^56 less a page can be mapped only with five levels.
static uint64_t user_space_end(void) {
    const uint64_t five_levels = (UINT64_C(1) << 56) - 4096;
    void *last = (void *)(uintptr_t)(five_levels - 4096);
    void *at = mmap(last, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (at != MAP_FAILED) munmap(at, 4096); // a kernel without MAP_FIXED_NOREPLACE takes it as a hint
    return at == last ? five_levels : (UINT64_C(1) << 47) - 4096;
}

static __thread int thread_local_value = 7;

static void check_startup(int argc, char **argv) {
    report("argv", argc == 1 && argv[0] && strstr(argv[0], "smoke"), argv[0] ? argv[0] : "null");
    const char *env = getenv("SMOKE_ENV");
    report("environment", env && !strcmp(env, "yes"), "SMOKE_ENV missing");
    report("auxv", getauxval(AT_PAGESZ) == 4096 && getauxval(AT_RANDOM) && getauxval(AT_SYSINFO_EHDR) &&
                   getauxval(AT_ENTRY), "page size, random, vDSO or entry missing");
    thread_local_value += 1;
    report("tls", thread_local_value == 8, "thread-local variable");
}

// Addresses the program names high in the address space, below the end of Linux's x86-64 user
// space (2^47 less a page with four levels of page tables): a hint is taken where nothing is
// mapped, and MAP_FIXED_NOREPLACE maps there. 64-bit Wine puts its DLLs just below 0x700000000000
// and reserves the top of the space.
static void check_memory_high(void) {
    size_t size = 1 << 16;
    void *want = (void *)(uintptr_t)0x6ffff0000000;
    unsigned char *hinted = mmap(want, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    report("mmap-high-hint", hinted == want, "a free hint high in the address space was not taken");
    if (hinted == want) { // what follows is of the mapping at the hint: where it was not taken, nothing
        hinted[size - 1] = 7;
        report("mmap-high-hint-write", hinted[size - 1] == 7, "memory at the hint");
    }
    if (hinted != MAP_FAILED) munmap(hinted, size);
    void *fixed_at = (void *)(uintptr_t)0x6fffe0000000;
    unsigned char *fixed = mmap(fixed_at, size, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    report("mmap-high-noreplace", fixed == fixed_at, "MAP_FIXED_NOREPLACE high in the address space");
    if (fixed != MAP_FAILED) {
        fixed[0] = 1;
        // Replacing its own mapping there, and unmapping it, act on it alone.
        unsigned char *again = mmap(fixed_at, size, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        report("mmap-high-fixed", again == fixed_at && again[0] == 0, "MAP_FIXED over its own high mapping");
        report("munmap-high", munmap(fixed_at, size) == 0 && mincore(fixed_at, size, (unsigned char[16]){0}) == -1 &&
                                  errno == ENOMEM, "the high mapping is gone");
    }
    // At the end of the user address space (user_space_end): 2^56 less a page natively on a host
    // with five levels of page tables, where the end of four levels can be mapped.
    errno = 0;
    report("mmap-past-user-space",
           mmap((void *)(uintptr_t)user_space_end(), size, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) ==
                   MAP_FAILED && errno == ENOMEM,
           "MAP_FIXED past the end of the user address space");
}

// Addresses the program names low in the address space, below where the kernel places what it
// is left to place: Linux takes a hint wherever its range is free, there too. ART maps its boot
// image at the address the image was linked for (0x70000000 on Android's x86-64), a file mapping
// with a hint, and falls back to running without one when the hint is not taken.
static void check_memory_low(const char *self) {
    size_t size = 1 << 16;
    void *want = (void *)(uintptr_t)0x6ff00000;
    unsigned char *hinted = mmap(want, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    report("mmap-low-hint", hinted == want, "a free hint low in the address space was not taken");
    if (hinted != MAP_FAILED) munmap(hinted, size);
    int fd = open(self, O_RDONLY | O_CLOEXEC);
    void *file_at = (void *)(uintptr_t)0x6fe00000;
    unsigned char *file = fd < 0 ? MAP_FAILED : mmap(file_at, 4096, PROT_READ, MAP_PRIVATE, fd, 0);
    report("mmap-low-hint-file", file == file_at && !memcmp(file, "\177ELF", 4),
           "a free hint low in the address space was not taken for a file");
    if (file != MAP_FAILED) munmap(file, 4096);
    if (fd >= 0) close(fd);
}

// A private file mapping at any page of a range the program reserved, MAP_FIXED from offset 0: ART
// maps its boot image so, at the address the image names (0x70dfa000 in ReDroid's), which need not
// be on a 64 KiB boundary (a Windows view's). The mapping reads the file, and the program's writes
// stay its own.
static int private_fixed_reads(const char *path) {
    enum { PAGE = 4096, SIZE = 3 * PAGE };
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    unsigned char want[SIZE];
    if (fd < 0 || pread(fd, want, SIZE, 0) != SIZE) {
        if (fd >= 0) close(fd);
        return 0;
    }
    unsigned char *reserved = mmap(NULL, 1 << 20, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    unsigned char *at = reserved == MAP_FAILED ? MAP_FAILED : reserved + 0x13000;
    int ok = at != MAP_FAILED &&
             mmap(at, SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, fd, 0) == at && !memcmp(at, want, SIZE);
    unsigned char before = want[PAGE];
    if (ok) at[PAGE] = (unsigned char)(before + 1);
    unsigned char now = 0;
    ok = ok && at[PAGE] == (unsigned char)(before + 1) && pread(fd, &now, 1, PAGE) == 1 && now == before;
    if (reserved != MAP_FAILED) munmap(reserved, 1 << 20);
    close(fd);
    return ok;
}

static void check_memory_private_fixed(const char *self) {
    report("mmap-private-fixed-file", private_fixed_reads(self), "a private MAP_FIXED mapping of the program's file");
    char path[] = "/tmp/smoke-private-XXXXXX";
    int fd = mkstemp(path);
    unsigned char bytes[3 * 4096];
    for (size_t i = 0; i < sizeof(bytes); ++i) bytes[i] = (unsigned char)(i * 13 + 1);
    int written = fd >= 0 && write(fd, bytes, sizeof(bytes)) == (ssize_t)sizeof(bytes);
    if (fd >= 0) close(fd);
    report("mmap-private-fixed-tmp", written && private_fixed_reads(path), "a private MAP_FIXED mapping of a /tmp file");
    if (fd >= 0) unlink(path);
}

static void check_memory(void) {
    char *small = malloc(100);
    char *large = malloc(1 << 20);
    report("malloc", small && large, "malloc failed");
    if (large) memset(large, 0x5a, 1 << 20);
    free(small);
    free(large);

    // musl's sbrk only answers sbrk(0), so grow the heap with the system call itself.
    uintptr_t before = (uintptr_t)syscall(SYS_brk, 0);
    int grown_heap = before && (uintptr_t)syscall(SYS_brk, before + 8192) == before + 8192;
    report("brk", grown_heap, "brk did not grow the heap");
    if (grown_heap) *((volatile char *)before + 8191) = 1;
    report("brk-shrink", (uintptr_t)syscall(SYS_brk, before) == before, "brk did not shrink");

    size_t page = 4096;
    unsigned char *map = mmap(NULL, 4 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    report("mmap", map != MAP_FAILED, "anonymous mmap");
    if (map == MAP_FAILED) return;
    for (size_t i = 0; i < 4 * page; ++i) map[i] = (unsigned char)i;
    report("mprotect", mprotect(map + page, page, PROT_READ) == 0, "mprotect read-only");
    unsigned char *fixed = mmap(map + 2 * page, page, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    report("mmap-fixed", fixed == map + 2 * page && fixed[0] == 0 && map[3 * page] == (unsigned char)(3 * page),
           "MAP_FIXED did not replace exactly one page");
    // mremap needs one mapping with uniform protection: after the mprotect above, `map` is three.
    errno = 0;
    report("mremap-span", mremap(map, 4 * page, 8 * page, MREMAP_MAYMOVE) == MAP_FAILED && errno == EFAULT,
           "expected EFAULT across mappings");
    munmap(map, 4 * page);
    unsigned char *block = mmap(NULL, 4 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    for (size_t i = 0; block != MAP_FAILED && i < 4 * page; ++i) block[i] = (unsigned char)i;
    unsigned char *grown = block == MAP_FAILED ? MAP_FAILED : mremap(block, 4 * page, 64 * page, MREMAP_MAYMOVE);
    report("mremap", grown != MAP_FAILED && grown[page + 5] == (unsigned char)(page + 5) &&
                     grown[4 * page - 1] == (unsigned char)(4 * page - 1), "contents lost");
    if (grown != MAP_FAILED) {
        grown[63 * page] = 1;
        unsigned char *shrunk = mremap(grown, 64 * page, page, 0);
        report("mremap-shrink", shrunk == grown && shrunk[5] == 5, "in-place shrink");
        report("munmap", munmap(grown, page) == 0, "munmap");
    }
    errno = 0;
    report("munmap-unaligned", munmap((char *)map + 1, page) == -1 && errno == EINVAL, "expected EINVAL");
}

// Code the program writes and then runs, as a JIT does: once in a read-write-execute page that it
// rewrites in place, once switching a page between writable and executable. An engine that
// translates guest code must notice both changes.
typedef int (*Generated)(void);

static void emit_return(unsigned char *code, int value) { // mov eax, value; ret
    code[0] = 0xb8;
    memcpy(code + 1, &value, sizeof(value));
    code[5] = 0xc3;
}

// Every call to generated code goes through this one call site, and each version of the code is
// called a few times, so that a translator that remembers where a site last went has done so
// before the code changes. Returns what the code returned, or -1 when the calls disagree.
__attribute__((noinline)) static int call_site(Generated run) { return run(); }

static int call_generated(Generated run) {
    int first = call_site(run);
    for (int i = 0; i < 3; ++i)
        if (call_site(run) != first) return -1;
    return first;
}

static void check_code(void) {
    size_t page = 4096;
    unsigned char *rwx = mmap(NULL, page, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    report("code-rwx-map", rwx != MAP_FAILED, "mmap read-write-execute");
    if (rwx != MAP_FAILED) {
        Generated run = (Generated)(uintptr_t)rwx;
        emit_return(rwx, 11);
        int first = call_generated(run);
        emit_return(rwx, 22);
        int second = call_generated(run);
        report("code-rwx", first == 11 && second == 22, "a rewritten page ran its old code");
        munmap(rwx, page);
    }
    unsigned char *flip = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    report("code-wx-map", flip != MAP_FAILED, "mmap read-write");
    if (flip == MAP_FAILED) return;
    Generated run = (Generated)(uintptr_t)flip;
    emit_return(flip, 33);
    int ok = mprotect(flip, page, PROT_READ | PROT_EXEC) == 0 && call_generated(run) == 33;
    ok = ok && mprotect(flip, page, PROT_READ | PROT_WRITE) == 0;
    if (ok) emit_return(flip, 44);
    ok = ok && mprotect(flip, page, PROT_READ | PROT_EXEC) == 0 && call_generated(run) == 44;
    report("code-wx", ok, "a page made executable again ran its old code");
    munmap(flip, page);

    // A dual-mapped JIT: one file mapped twice, written through the read-write view and run
    // through the read-execute one. The writable view is made after the code first ran, then
    // written again once more code ran. The file is below SMOKE_SHARED_DIR, as for the other
    // shared file mappings (check_shared_mappings): a runtime may share only the pages of host
    // files (the Windows worker's /tmp is a tmpfs of its own, which it cannot map MAP_SHARED).
    const char *shared = getenv("SMOKE_SHARED_DIR");
    char name[PATH_MAX];
    snprintf(name, sizeof(name), "%s/smoke-dual.XXXXXX", shared && *shared ? shared : "/tmp");
    int fd = mkstemp(name);
    ok = fd >= 0 && unlink(name) == 0 && ftruncate(fd, (off_t)page) == 0;
    unsigned char *rx = ok ? mmap(NULL, page, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0) : MAP_FAILED;
    unsigned char *rw = MAP_FAILED;
    int values[3] = {0};
    if (rx != MAP_FAILED) {
        Generated dual = (Generated)(uintptr_t)rx;
        unsigned char code[16] = {0};
        emit_return(code, 41);
        ok = pwrite(fd, code, sizeof(code), 0) == (ssize_t)sizeof(code);
        values[0] = ok ? call_generated(dual) : 0;
        rw = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (rw != MAP_FAILED) {
            emit_return(rw, 42);
            values[1] = call_generated(dual);
            emit_return(rw, 43);
            values[2] = call_generated(dual);
        }
    }
    report("code-dual-mapped", values[0] == 41 && values[1] == 42 && values[2] == 43,
           "code written through one view ran old code through the other");
    if (rw != MAP_FAILED) munmap(rw, page);
    if (rx != MAP_FAILED) munmap(rx, page);
    if (fd >= 0) close(fd);

    // HotSpot's test for a 486: RFLAGS.AC toggled with POPF reads back with PUSHF, then the old
    // flags come back. With AC set the CPU checks alignment, for the engine's code as well.
    uint64_t toggled = 0;
    for (int round = 0; round < 100; ++round) {
        uint64_t before, after;
        __asm__ volatile("pushfq\n\tpop %%rcx\n\tmov %%rcx, %%rax\n\txor $0x40000, %%rax\n\t"
                         "push %%rax\n\tpopfq\n\tpushfq\n\tpop %%rax\n\tcmp %%rax, %%rcx\n\tjne 1f\n\tnop\n"
                         "1:\n\tmov %%rcx, %0\n\tmov %%rax, %1\n\tpush %%rcx\n\tpopfq"
                         : "=r"(before), "=r"(after)
                         :
                         : "rax", "rcx", "cc", "memory");
        toggled |= before ^ after;
    }
    report("code-alignment-flag", (toggled & 0x40000) != 0, "RFLAGS.AC did not toggle");
    // AC stays the guest's through a system call, whose engine code may not run with it: set it,
    // call getpid, read it back, put the old flags back. Only aligned accesses meanwhile, which a
    // CPU that checks alignment lets through.
    uint64_t kept = 0;
    __asm__ volatile("pushfq\n\tpop %%rcx\n\tmov %%rcx, %%rax\n\tor $0x40000, %%rax\n\tpush %%rax\n\tpopfq\n\t"
                     "mov $39, %%eax\n\tpush %%rcx\n\tsyscall\n\tpop %%rcx\n\t"
                     "pushfq\n\tpop %0\n\tpush %%rcx\n\tpopfq"
                     : "=r"(kept)
                     :
                     : "rax", "rcx", "r11", "cc", "memory");
    report("code-alignment-flag-kept", (kept & 0x40000) != 0, "RFLAGS.AC was lost across a system call");
}

// A transaction (RTM) that aborts goes on at XBEGIN's fallback, relative to XBEGIN as a branch is,
// with the abort's status in eax: for an XABORT, its code in bits 31:24 and bit 0 set. A
// transaction may abort for other reasons too (the translation of code it reaches for the first
// time aborts it), but it never goes anywhere else. Without RTM in the CPU the guest is shown,
// there is nothing to check.
static void check_transaction(void) {
    unsigned a, b, c, d;
    __asm__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0), "c"(0));
    int rtm = 0;
    if (a >= 7) {
        __asm__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(7), "c"(0));
        rtm = (b >> 11) & 1;
    }
    if (!rtm) {
        printf("ok code-xbegin-abort (no RTM)\n");
        return;
    }
    int ok = 1;
    for (int attempt = 0; attempt < 100 && ok; ++attempt) {
        unsigned status, fell_back;
        // The fallback is past a branch, in another block of the translation.
        __asm__ volatile("xor %%ecx, %%ecx\n\t"
                         "mov $0xffffffff, %%eax\n\t"
                         ".byte 0xc7, 0xf8\n\t.long 1f - 2f\n" // xbegin 1f
                         "2:\n\t.byte 0xc6, 0xf8, 0x5a\n\t"    // xabort $0x5a
                         ".byte 0x0f, 0x01, 0xd5\n\t"         // xend
                         "jmp 3f\n"
                         "1:\n\tmov $1, %%ecx\n"
                         "3:\n\tmov %%eax, %0\n\tmov %%ecx, %1"
                         : "=r"(status), "=r"(fell_back) : : "rax", "rcx", "memory");
        ok = fell_back && (!(status & 1) || status >> 24 == 0x5a);
    }
    report("code-xbegin-abort", ok, "an aborted transaction did not go on at its fallback");
}

// chmod of a directory through its O_PATH descriptor, as bionic's fchmodat(AT_SYMLINK_NOFOLLOW) does
// it (Android's libprocessgroup on /acct): fchmod itself is EBADF, chmod of /proc/self/fd/N changes
// the directory. Leaves its mode as it was.
static int path_chmod_works(const char *dir) {
    struct stat before, after;
    int fd = open(dir, O_PATH | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0 || stat(dir, &before)) return 0;
    char link[40];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    errno = 0;
    int ok = syscall(SYS_fchmod, fd, 0700) == -1 && errno == EBADF && chmod(link, 0700) == 0 && stat(dir, &after) == 0 &&
             (after.st_mode & 07777) == 0700 && chmod(link, before.st_mode & 07777) == 0;
    close(fd);
    return ok;
}

static void check_files(void) {
    // A name of its own: instances that share the host's /tmp (--root /) each see their first
    // process as pid 1, so a name made from the pid is the same in all of them.
    char opath[] = "/tmp/smoke-opath-XXXXXX";
    int made = mkdtemp(opath) != NULL;
    int changed = made && path_chmod_works(opath);
    report("path-chmod", made && changed && rmdir(opath) == 0, "chmod /proc/self/fd/N of an O_PATH directory");
    if (made && !changed) rmdir(opath);
    int fds[2];
    report("pipe", pipe(fds) == 0, "pipe");
    char buffer[16] = {0};
    report("pipe-io", write(fds[1], "through", 7) == 7 && read(fds[0], buffer, sizeof(buffer)) == 7 &&
                      !memcmp(buffer, "through", 7), "data did not come back");
    report("pipe-close", close(fds[1]) == 0 && read(fds[0], buffer, 1) == 0 && close(fds[0]) == 0,
           "end of file after the writer closed");
    int nonblocking[2];
    report("pipe2-nonblock", pipe2(nonblocking, O_NONBLOCK | O_CLOEXEC) == 0 &&
                             read(nonblocking[0], buffer, 1) == -1 && errno == EAGAIN, "expected EAGAIN");
    report("fcntl-getfl", (fcntl(nonblocking[0], F_GETFL) & O_NONBLOCK) && (fcntl(nonblocking[0], F_GETFD) & FD_CLOEXEC),
           "flags lost");
    int copy = dup(nonblocking[1]);
    report("dup", copy > 2 && write(copy, "x", 1) == 1 && read(nonblocking[0], buffer, 1) == 1, "dup");
    close(copy);
    close(nonblocking[0]);
    close(nonblocking[1]);
    struct stat status;
    report("fstat", fstat(1, &status) == 0, "fstat on standard output");
    errno = 0;
    report("open-missing", open("/definitely/missing", O_RDONLY) == -1 && errno == ENOENT, "expected ENOENT");
    report("write-stderr", write(2, "smoke stderr\n", 13) == 13, "write to standard error");

    // A sparse memfd: a byte a MiB before the end of a GiB holds one page, which SEEK_DATA,
    // SEEK_HOLE and st_blocks say, and the rest reads as zero. On Windows the object's section commits
    // that page alone (st_blocks is what the host says it holds; core/host_memory.h).
    int sparse = (int)syscall(SYS_memfd_create, "smoke-sparse", 0);
    off_t at = (1 << 30) - (1 << 20) + 100, page = at & ~(off_t)4095;
    char byte = 0, hole[4096];
    memset(hole, 0xEE, sizeof(hole));
    int written = sparse >= 0 && ftruncate(sparse, 1 << 30) == 0 && pwrite(sparse, "h", 1, at) == 1;
    report("memfd-sparse-seek", written && lseek(sparse, 0, SEEK_DATA) == page && lseek(sparse, 0, SEEK_HOLE) == 0 &&
                                lseek(sparse, at, SEEK_HOLE) == page + 4096 &&
                                lseek(sparse, page + 4096, SEEK_DATA) == -1 && errno == ENXIO,
           "SEEK_DATA and SEEK_HOLE do not find the one page");
    report("memfd-sparse-blocks", written && fstat(sparse, &status) == 0 && status.st_blocks == 8,
           "st_blocks is not one page's");
    int zero = pread(sparse, hole, sizeof(hole), page - 4096) == (ssize_t)sizeof(hole);
    for (size_t i = 0; i < sizeof(hole); ++i) zero = zero && !hole[i];
    report("memfd-sparse-read", written && zero && pread(sparse, &byte, 1, at) == 1 && byte == 'h',
           "the byte or the zeros before it do not read back");
    if (sparse >= 0) close(sparse);
}

static int count_entries(const char *path) {
    DIR *directory = opendir(path);
    if (!directory) return -1;
    int count = 0;
    while (readdir(directory)) ++count;
    closedir(directory);
    return count;
}

// Whether directory `path` lists `name`.
static int lists(const char *path, const char *name) {
    DIR *directory = opendir(path);
    if (!directory) return -1;
    int found = 0;
    for (struct dirent *entry; (entry = readdir(directory));) found |= !strcmp(entry->d_name, name);
    closedir(directory);
    return found;
}

// What the file at `path` holds, at most 63 bytes ("" when it does not open).
static const char *contents(const char *path) {
    static char text[64];
    int fd = open(path, O_RDONLY);
    ssize_t length = fd >= 0 ? read(fd, text, sizeof(text) - 1) : 0;
    text[length > 0 ? length : 0] = 0;
    if (fd >= 0) close(fd);
    return text;
}

static int write_file(const char *path, int flags, const char *text) {
    int fd = open(path, O_WRONLY | flags, 0644);
    int written = fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text);
    if (fd >= 0) close(fd);
    return written;
}

// The lower layer check_overlay expects.
static int make_overlay_lower(const char *top) {
    static const char *const directories[] = {"", "/bin", "/etc", "/etc/dir", "/tmp", "/usr", "/usr/lib",
                                             "/opt", "/opt/deep", "/var", "/var/tmp"};
    static const char *const files[][2] = {{"/etc/issue", "lower\n"}, {"/etc/dir/x", "x"}, {"/bin/ls", "ls"},
                                           {"/usr/lib/a", "a"},         {"/opt/deep/f", "f"}, {"/opt/g", "g"}};
    char path[4096];
    for (size_t i = 0; i < sizeof(directories) / sizeof(directories[0]); ++i) {
        snprintf(path, sizeof(path), "%s%s", top, directories[i]);
        if (mkdir(path, 0755)) return 1;
    }
    // Sticky and writable by all, as Alpine's.
    snprintf(path, sizeof(path), "%s/var/tmp", top);
    if (chmod(path, 01777)) return 1;
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); ++i) {
        snprintf(path, sizeof(path), "%s%s", top, files[i][0]);
        if (!write_file(path, O_CREAT | O_EXCL, files[i][1])) return 1;
    }
    return 0;
}

// statwalk: entry `name` of directory `dir`, at `path`, and everything below it in mount `device`.
// The ".." of the top is not shown: of a root it is the host's directory above it, except where the
// root's names come from an index, which shows the root itself, as Linux does for its own "/".
static int by_name(const void *left, const void *right) {
    return strcmp(*(char *const *)left, *(char *const *)right);
}

static void walk_entry(int dir, const char *name, const char *path, dev_t device, int top) {
    struct stat status;
    if (fstatat(dir, name, &status, AT_SYMLINK_NOFOLLOW)) {
        printf("%s lstat errno %d\n", path, errno);
        return;
    }
    if (status.st_dev != device) {
        printf("%s another mount\n", path);
        return;
    }
    printf("%s dev=%llx ino=%llu mode=%o nlink=%llu uid=%u gid=%u rdev=%llx size=%lld blksize=%lld blocks=%lld "
           "mtime=%lld.%09ld ctime=%lld.%09ld\n",
           path, (unsigned long long)status.st_dev, (unsigned long long)status.st_ino, (unsigned)status.st_mode,
           (unsigned long long)status.st_nlink, (unsigned)status.st_uid, (unsigned)status.st_gid,
           (unsigned long long)status.st_rdev, (long long)status.st_size, (long long)status.st_blksize,
           (long long)status.st_blocks, (long long)status.st_mtim.tv_sec, status.st_mtim.tv_nsec,
           (long long)status.st_ctim.tv_sec, status.st_ctim.tv_nsec);
    if (S_ISLNK(status.st_mode)) {
        char target[4096];
        ssize_t length = readlinkat(dir, name, target, sizeof(target) - 1);
        target[length > 0 ? length : 0] = 0;
        struct stat through;
        int error = fstatat(dir, name, &through, 0) ? errno : 0;
        printf("  -> %s (%zd) => %s mode=%o ino=%llu\n", target, length, error ? strerror(error) : "ok",
               error ? 0 : (unsigned)through.st_mode, error ? 0 : (unsigned long long)through.st_ino);
    } else if (S_ISREG(status.st_mode)) {
        int fd = openat(dir, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        struct stat opened;
        int same = fd >= 0 && !fstat(fd, &opened) && opened.st_ino == status.st_ino && opened.st_size == status.st_size;
        printf("  open %s\n", fd < 0 ? strerror(errno) : same ? "same" : "different");
        if (fd >= 0) close(fd);
    } else if (S_ISDIR(status.st_mode)) {
        int fd = openat(dir, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        DIR *listing = fd >= 0 ? fdopendir(fd) : NULL;
        if (!listing) {
            printf("  opendir errno %d\n", errno);
            if (fd >= 0) close(fd);
            return;
        }
        char **names = NULL;
        size_t count = 0;
        struct dirent *entry;
        while ((entry = readdir(listing))) {
            char line[600];
            if (top && !strcmp(entry->d_name, "..")) continue;
            snprintf(line, sizeof(line), "%s ino=%llu type=%u", entry->d_name, (unsigned long long)entry->d_ino,
                     (unsigned)entry->d_type);
            names = realloc(names, (count + 1) * sizeof(*names));
            names[count++] = strdup(line);
        }
        qsort(names, count, sizeof(*names), by_name);
        for (size_t i = 0; i < count; ++i) printf("  entry %s\n", names[i]);
        for (size_t i = 0; i < count; ++i) {
            char *child = names[i];
            *strchr(child, ' ') = 0;
            if (strcmp(child, ".") && strcmp(child, "..")) {
                char below[4096];
                snprintf(below, sizeof(below), "%s/%s", strcmp(path, "/") ? path : "", child);
                walk_entry(dirfd(listing), child, below, device, 0);
            }
            free(child);
        }
        free(names);
        closedir(listing);
    }
}

static int statwalk(const char *top) {
    struct stat status;
    if (lstat(top, &status)) return 1;
    walk_entry(AT_FDCWD, top, top, status.st_dev, 1);
    return 0;
}

static int exists(const char *path);

// An immutable root with nothing above it (core/fs/indexfs.h): it cannot change, names that do not
// exist are known not to, and directories open, list and serve as working directories.
static void check_immutable(void) {
    report("immutable-write", open("/etc/issue", O_WRONLY) < 0 && errno == EROFS, "open /etc/issue for writing");
    report("immutable-create", open("/etc/new", O_WRONLY | O_CREAT, 0644) < 0 && errno == EROFS, "creating /etc/new");
    report("immutable-mkdir", mkdir("/new", 0755) && errno == EROFS, "mkdir /new");
    report("immutable-unlink", unlink("/etc/issue") && errno == EROFS, "unlink /etc/issue");
    report("immutable-missing", open("/etc/nope", O_RDONLY) < 0 && errno == ENOENT, "open of a missing name");
    report("immutable-missing-dir", !exists("/nope/x") && errno == ENOENT, "stat below a missing directory");
    report("immutable-notdir", !exists("/etc/issue/x") && errno == ENOTDIR, "stat below a file");
    report("immutable-read", !strcmp(contents("/etc/issue"), "lower\n"), "cat /etc/issue");
    report("immutable-link", !strcmp(contents("/etc/lib/a"), "a"), "cat through a link to a directory");
    char target[64];
    ssize_t length = readlink("/bin/sh", target, sizeof(target));
    report("immutable-readlink", length == 2 && !memcmp(target, "ls", 2), "readlink /bin/sh");
    report("immutable-dangling", !exists("/etc/dangling") && errno == ENOENT, "stat of a dangling link");
    report("immutable-access", !access("/bin/ls", R_OK) && access("/bin/ls", W_OK) && errno == EROFS,
           "access(R_OK) and access(W_OK) of /bin/ls");
    struct statfs info;
    report("immutable-statfs", !statfs("/", &info) && (info.f_flags & 1 /* ST_RDONLY */), "statfs / says read-only");
    report("immutable-listing", lists("/etc/dir", "x") == 1 && lists("/etc", "issue") == 1 && lists("/", "opt") == 1,
           "listing /etc/dir, /etc and /");
    int etc = open("/etc", O_RDONLY | O_DIRECTORY);
    int fd = etc >= 0 ? openat(etc, "dir/x", O_RDONLY) : -1;
    report("immutable-openat", fd >= 0, "openat(/etc, dir/x)");
    if (fd >= 0) close(fd);
    char link[64], where[256];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", etc);
    length = etc >= 0 ? readlink(link, where, sizeof(where) - 1) : -1;
    where[length > 0 ? length : 0] = 0;
    report("immutable-describe", !strcmp(where, "/etc"), "readlink /proc/self/fd of /etc");
    report("immutable-fchdir", etc >= 0 && !fchdir(etc) && !strcmp(contents("dir/x"), "x") &&
                                   getcwd(where, sizeof(where)) && !strcmp(where, "/etc"),
           "fchdir to /etc, then a relative path and getcwd");
    report("immutable-dotdot", !chdir("dir/../../opt") && exists("deep/f") && exists("../etc/issue"),
           "chdir through .. and relative paths");
    if (etc >= 0) close(etc);
    // A child sees the same, and a program of the layer runs (its pages mapped from the host file).
    pid_t child = fork();
    if (child == 0) _exit(!exists("/opt/deep/f") || exists("/opt/nope"));
    int status = 0;
    report("immutable-child", child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) &&
                                  WEXITSTATUS(status) == 0, "the same names in a child");
}

// The contract broken: a file of the immutable layer changes on the host after the index has it.
static void check_immutable_changed(void) {
    report("changed-before", !strcmp(contents("/etc/issue"), "lower\n"), "cat /etc/issue");
    report("changed-ready", write_file("/ready", O_CREAT, "1"), "echo 1 > /ready (the upper layer)");
    int refused = 0;
    for (int i = 0; i < 2000 && !refused; ++i) {
        int fd = open("/etc/issue", O_RDONLY);
        refused = fd < 0 && errno == ESTALE;
        if (fd >= 0) close(fd);
        if (!refused) usleep(5000);
    }
    report("changed-refused", refused, "open of /etc/issue after the host changed it: ESTALE");
}

// Path resolution through the directory entry cache (runtime/refactor/18-path-resolution.md): what
// this process and its children change is seen at once, by both, whatever was resolved before.
static int exists(const char *path) {
    struct stat status;
    return stat(path, &status) == 0;
}

static int in_child_does(int (*change)(void)) {
    pid_t child = fork();
    if (child == 0) _exit(change());
    int status = 0;
    return child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static int child_renames(void) { return rename("/p/a", "/p/b"); }
static int child_removes(void) { return unlink("/p/b/sub/f") || rmdir("/p/b/sub") || rmdir("/p/b"); }
static int child_creates(void) { return mkdir("/p/later", 0755) || !write_file("/p/later/f", O_CREAT, "f"); }

static void check_paths(void) {
    mkdir("/p", 0755);
    int made = !mkdir("/p/a", 0755) && !mkdir("/p/a/sub", 0755) && write_file("/p/a/sub/f", O_CREAT, "f");
    report("paths-make", made, "mkdir -p /p/a/sub");
    for (int i = 0; i < 3; ++i) exists("/p/a/sub/f"); // every directory on the way is cached now
    report("paths-negative", !exists("/p/later/f") && errno == ENOENT, "stat of a missing directory");
    report("paths-rename-child", in_child_does(child_renames) && !exists("/p/a/sub/f") && exists("/p/b/sub/f"),
           "a child renames a directory the parent resolved");
    int dir = open("/p/b/sub", O_RDONLY | O_DIRECTORY);
    report("paths-remove-child", in_child_does(child_removes) && !exists("/p/b/sub/f") && !exists("/p/b"),
           "a child removes what the parent resolved");
    report("paths-removed-cwd", dir >= 0 && faccessat(dir, "f", F_OK, 0) && errno == ENOENT, "the removed directory");
    if (dir >= 0) close(dir);
    report("paths-create-child", in_child_does(child_creates) && !strcmp(contents("/p/later/f"), "f"),
           "a child creates what the parent found missing");
    report("paths-dotdot", chdir("/p/later") == 0 && exists("../../../../p/later/f") && chdir("/") == 0,
           ".. above the root stays at the root");
    report("paths-loop", !symlink("loop2", "/p/loop1") && !symlink("loop1", "/p/loop2") && !exists("/p/loop1/x") &&
                             errno == ELOOP,
           "a symbolic link loop");
    report("paths-link-retarget",
           !symlink("later", "/p/to") && exists("/p/to/f") && !unlink("/p/to") && !mkdir("/p/other", 0755) &&
               !symlink("other", "/p/to") && !exists("/p/to/f") && errno == ENOENT,
           "a symbolic link replaced by another");
    report("paths-mount-crossing", exists("/dev/null") && exists("/dev/../p/later/f"), "into /dev and out");
}

// Changes made outside the instance, under a root with cache=revalidate: the host renames /ext/a to
// /ext/b once /ext/ready exists. The renamed directory is seen gone, and its new name appears.
static void check_external(void) {
    report("external-before", exists("/ext/a/f") && exists("/ext/a/f"), "stat /ext/a/f");
    report("external-ready", write_file("/ext/ready", O_CREAT, "1"), "echo 1 > /ext/ready");
    int seen = 0;
    for (int i = 0; i < 2000 && !(seen = exists("/ext/b/f")); ++i) usleep(5000);
    report("external-appears", seen, "/ext/b/f after the host renamed /ext/a");
    report("external-gone", !exists("/ext/a/f") && errno == ENOENT, "/ext/a/f after the host renamed it");
}

// Threads of one process use the overlay at once (core/fs/overlayfs.h, "Threads"): each opens the
// same file of the lower layer for writing, which copies it and its directory up, makes files of its
// own and one they share in a directory only the lower layer has, and walks and lists beside it.
enum { OVERLAY_THREADS = 4, OVERLAY_ROUNDS = 25 };

// The step a thread failed at, as it saw it: "" while none did.
static char overlay_failed[OVERLAY_THREADS][160];

#define OVERLAY_STEP(ok)                                                                                       \
    do {                                                                                                       \
        errno = 0;                                                                                             \
        if (!(ok)) {                                                                                           \
            snprintf(overlay_failed[self], sizeof overlay_failed[self], "thread %d round %d: %s: errno %d",    \
                     (int)self, round, #ok, errno);                                                            \
            return NULL;                                                                                       \
        }                                                                                                      \
    } while (0)

static void *overlay_worker(void *argument) {
    intptr_t self = (intptr_t)argument;
    char path[64], text[8];
    for (int round = 0; round < OVERLAY_ROUNDS; ++round) {
        int fd;
        OVERLAY_STEP((fd = open("/opt/g", O_RDWR)) >= 0);
        ssize_t got = pread(fd, text, sizeof(text), 0);
        close(fd);
        OVERLAY_STEP(got == 1 && text[0] == 'g');
        snprintf(path, sizeof(path), "/var/t%d-%d", (int)self, round);
        OVERLAY_STEP(write_file(path, O_CREAT | O_EXCL, "t"));
        OVERLAY_STEP((fd = open("/var/shared", O_WRONLY | O_CREAT, 0644)) >= 0);
        close(fd);
        struct stat status;
        OVERLAY_STEP(!stat("/usr/lib/a", &status));
        OVERLAY_STEP(!stat("/opt/deep/f", &status));
        OVERLAY_STEP(!stat(path, &status));
        OVERLAY_STEP(count_entries("/var") >= 4);
        OVERLAY_STEP(count_entries("/opt") >= 4);
    }
    return NULL;
}

static void check_overlay_threads(void) {
    pthread_t threads[OVERLAY_THREADS];
    int started = 0;
    const char *failed = "";
    for (intptr_t i = 0; i < OVERLAY_THREADS; ++i)
        started += !pthread_create(&threads[i], NULL, overlay_worker, (void *)i);
    for (int i = 0; i < started; ++i) {
        pthread_join(threads[i], NULL);
        if (!*failed) failed = overlay_failed[i];
    }
    // Every thread's files, and the shared one once; then the directory as it was.
    int count = count_entries("/var"), removed = 0;
    for (int self = 0; self < OVERLAY_THREADS; ++self)
        for (int round = 0; round < OVERLAY_ROUNDS; ++round) {
            char path[64];
            snprintf(path, sizeof(path), "/var/t%d-%d", self, round);
            removed += !unlink(path);
        }
    removed += !unlink("/var/shared");
    int same = !strcmp(contents("/opt/g"), "g"), left = count_entries("/var");
    char detail[320];
    snprintf(detail, sizeof detail,
             "threads copy up, create, walk and list at once: %d started, %s; then %d entries, %d removed, %d left, /opt/g %s",
             started, *failed ? failed : "no step failed", count, removed, left, same ? "as it was" : "changed");
    report("overlay-threads", started == OVERLAY_THREADS && !*failed && same &&
                                  count == 2 + 1 + 1 + OVERLAY_THREADS * OVERLAY_ROUNDS &&
                                  removed == 1 + OVERLAY_THREADS * OVERLAY_ROUNDS && left == 3, detail);
}

// What a child changes in the overlay, the parent sees at once, though it resolved the same paths
// before, stands in a directory only the lower layer had, and holds that directory open.
static int child_copies_up(void) { return !write_file("/opt/deep/new", O_CREAT | O_EXCL, "new"); }
static int child_moves(void) { return rename("/opt/deep/f", "/usr/lib/f") || unlink("/opt/g"); }

static void check_overlay_children(void) {
    for (int i = 0; i < 2; ++i) exists("/opt/deep/f"), exists("/opt/deep/new"), exists("/usr/lib/f");
    int dir = open("/opt/deep", O_RDONLY | O_DIRECTORY);
    report("overlay-cwd-lower", chdir("/opt/deep") == 0 && exists("f") && !exists("new"), "cd into a lower directory");
    report("overlay-child-copy-up", in_child_does(child_copies_up) && exists("/opt/deep/new") && exists("new") &&
                                        dir >= 0 && faccessat(dir, "new", F_OK, 0) == 0 && lists("/opt/deep", "new"),
           "a child creates a file in a directory the parent resolved in the lower layer");
    report("overlay-child-rename", in_child_does(child_moves) && !exists("f") && errno == ENOENT &&
                                       !exists("/opt/deep/f") && exists("/usr/lib/f") && !exists("/opt/g"),
           "a child moves and removes files of the lower layer");
    report("overlay-cwd-after", exists("new") && !exists("f") && chdir("/") == 0, "the working directory");
    if (dir >= 0) close(dir);
}

static int child_reads_bind(void) { return strcmp(contents("/overlay-bind/a"), "a") != 0; }

// A bind mount of a directory the lower layer has (Android's apexd binds /system/apex/NAME on
// /apex/NAME): it shows the directory, in this process and in a child, and goes with umount.
static void check_overlay_bind(void) {
    report("overlay-bind", mkdir("/overlay-bind", 0755) == 0 &&
                               mount("/usr/lib", "/overlay-bind", NULL, MS_BIND, NULL) == 0 &&
                               !strcmp(contents("/overlay-bind/a"), "a"),
           strerror(errno));
    report("overlay-bind-child", in_child_does(child_reads_bind), "a child reads the bound directory");
    // A bind of that bind, as apexd binds /apex/NAME@VERSION on /apex/NAME.
    report("overlay-bind-again", mkdir("/overlay-bind2", 0755) == 0 &&
                                     mount("/overlay-bind", "/overlay-bind2", NULL, MS_BIND, NULL) == 0 &&
                                     !strcmp(contents("/overlay-bind2/a"), "a") && umount("/overlay-bind2") == 0 &&
                                     rmdir("/overlay-bind2") == 0,
           strerror(errno));
    report("overlay-bind-umount", umount("/overlay-bind") == 0 && !exists("/overlay-bind/a") &&
                                      rmdir("/overlay-bind") == 0,
           strerror(errno));
}

// A root that is an overlay: writes copy files of the lower layer up, removals leave whiteouts.
static void check_overlay(void) {
    struct statfs root;
    report("overlay-statfs", statfs("/", &root) == 0 && root.f_type == 0x794c7630, "statfs of /");
    check_overlay_bind();
    report("overlay-path-chmod", path_chmod_works("/usr"), "chmod /proc/self/fd/N of an O_PATH lower directory");
    struct stat before, after;
    int have_etc = stat("/etc", &before) == 0;
    // Open before the copy-up, it goes on reading the lower file.
    int reader = open("/etc/issue", O_RDONLY);
    report("overlay-write", write_file("/etc/issue", O_TRUNC, "x\n") && !strcmp(contents("/etc/issue"), "x\n"),
           "echo x > /etc/issue");
    report("overlay-append", write_file("/etc/issue", O_APPEND, "y\n") && !strcmp(contents("/etc/issue"), "x\ny\n"),
           "echo y >> /etc/issue");
    char buffer[16] = {0};
    report("overlay-open-file", reader >= 0 && read(reader, buffer, sizeof(buffer) - 1) == 6 &&
                                !strcmp(buffer, "lower\n"), "a file opened before the copy-up");
    if (reader >= 0) close(reader);
    report("overlay-dir-inode", have_etc && stat("/etc", &after) == 0 && after.st_ino == before.st_ino &&
                                after.st_dev == before.st_dev, "/etc copied up keeps its inode number");
    errno = 0;
    report("overlay-rm", unlink("/bin/ls") == 0 && stat("/bin/ls", &after) == -1 && errno == ENOENT &&
                         lists("/bin", "ls") == 0 && lists("/bin", ".wh.ls") == 0, "rm /bin/ls");
    report("overlay-recreate", write_file("/bin/ls", O_CREAT | O_EXCL, "new") && !strcmp(contents("/bin/ls"), "new"),
           "a new /bin/ls");
    errno = 0;
    report("overlay-rename-dir", rename("/usr", "/usr2") == -1 && errno == EXDEV, "expected EXDEV");
    errno = 0;
    report("overlay-rmdir", rmdir("/etc/dir") == -1 && errno == ENOTEMPTY && unlink("/etc/dir/x") == 0 &&
                            rmdir("/etc/dir") == 0 && access("/etc/dir", F_OK) == -1, "rm -r /etc/dir");
    report("overlay-opaque", mkdir("/etc/dir", 0755) == 0 && count_entries("/etc/dir") == 2, "a new /etc/dir is empty");
    // Package installation changes directory permissions without following the final name.
    report("overlay-chmod-nofollow", fchmodat(AT_FDCWD, "/etc/dir", 0751, AT_SYMLINK_NOFOLLOW) == 0 &&
                                        stat("/etc/dir", &after) == 0 && (after.st_mode & 0777) == 0751,
           "set the mode of a directory in the writable layer");
    errno = 0;
    report("overlay-chmod-link", symlink("dir", "/etc/dir-link") == 0 &&
                                   fchmodat(AT_FDCWD, "/etc/dir-link", 0700, AT_SYMLINK_NOFOLLOW) == -1 &&
                                   errno == EOPNOTSUPP && stat("/etc/dir", &after) == 0 &&
                                   (after.st_mode & 0777) == 0751 && unlink("/etc/dir-link") == 0,
           "leave the target of a symbolic link unchanged");
    // A file of the lower layer, open and mapped while chmod copies it up.
    int fd = open("/usr/lib/a", O_RDONLY);
    char *map = fd >= 0 ? mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0) : MAP_FAILED;
    report("overlay-chmod", chmod("/usr/lib/a", 0600) == 0 && stat("/usr/lib/a", &after) == 0 &&
                            (after.st_mode & 0777) == 0600, "chmod copies up");
    report("overlay-fd-after-copy-up", fd >= 0 && pread(fd, buffer, 1, 0) == 1 && buffer[0] == 'a' &&
                                       map != MAP_FAILED && map[0] == 'a', "read and mmap after the copy-up");
    if (map != MAP_FAILED) munmap(map, 4096);
    if (fd >= 0) close(fd);
    report("overlay-link", link("/usr/lib/a", "/usr/lib/b") == 0 && stat("/usr/lib/b", &after) == 0 &&
                           after.st_nlink == 2, "a hard link of a lower file");
    report("overlay-rename-file", rename("/usr/lib/b", "/etc/b") == 0 && !strcmp(contents("/etc/b"), "a"),
           "rename of a file");
    fd = open("/etc/mapped", O_RDWR | O_CREAT, 0644);
    map = fd >= 0 && write(fd, "mapped", 6) == 6 ? mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0) : MAP_FAILED;
    report("overlay-mmap-new", map != MAP_FAILED && !memcmp(map, "mapped", 6), "mmap of a new file");
    if (map != MAP_FAILED) munmap(map, 4096);
    if (fd >= 0) close(fd);
    // The first file made in a sticky directory of the lower layer copies the directory up, without
    // the sticky bit where the upper layer cannot keep it (a Windows directory under wine): sqlite
    // makes its temporary files in /var/tmp.
    report("overlay-sticky-copy-up",
           write_file("/var/tmp/f", O_CREAT | O_EXCL, "f") && !strcmp(contents("/var/tmp/f"), "f"),
           "the first file in /var/tmp (01777)");
    check_overlay_threads();
    check_overlay_children();
    // The network identity's /etc/hostname is mounted over the overlay, read-only.
    errno = 0;
    report("overlay-identity", !strcmp(contents("/etc/hostname"), "vmia\n") &&
                               open("/etc/hostname", O_WRONLY) == -1 && errno == EROFS, "/etc/hostname");
    print_verdict();
}

static void check_proc_filesystems(void) {
    char filesystem_types[512] = {0};
    int types_fd = open("/proc/filesystems", O_RDONLY);
    ssize_t types_read = types_fd < 0 ? -1 : read(types_fd, filesystem_types, sizeof(filesystem_types) - 1);
    if (types_fd >= 0) close(types_fd);
    report("proc-filesystems", types_read > 0 && strstr(filesystem_types, "nodev\ttmpfs\n") != NULL,
           "/proc/filesystems lists tmpfs");
}

// The root file system: paths, directories, links, metadata and the kernel's own file systems.
static void check_filesystem(void) {
    char base[] = "/tmp/smoke.XXXXXX", cwd[4096], fd_path[64];
    report("mkdtemp", mkdtemp(base) != NULL, "mkdtemp below /tmp");
    report("chdir", chdir(base) == 0 && getcwd(cwd, sizeof(cwd)) && !strcmp(cwd, base), "getcwd after chdir");

    int fd = open("file", O_RDWR | O_CREAT | O_EXCL, 0640);
    report("create", fd >= 0 && write(fd, "hello world", 11) == 11, "create and write");
    char buffer[32] = {0};
    report("pread", pread(fd, buffer, 5, 6) == 5 && !memcmp(buffer, "world", 5), "pread");
    report("pwrite", pwrite(fd, "W", 1, 6) == 1 && lseek(fd, 0, SEEK_SET) == 0 &&
                     read(fd, buffer, 11) == 11 && !memcmp(buffer, "hello World", 11), "pwrite");
    struct stat status;
    report("ftruncate", ftruncate(fd, 5) == 0 && fstat(fd, &status) == 0 && status.st_size == 5, "ftruncate");
    // The mode asked for less the umask, whatever umask the caller gave (a CI service's is 0077).
    mode_t mask = umask(0);
    umask(mask);
    report("create-mode", (status.st_mode & 0777) == (0640 & ~mask) && S_ISREG(status.st_mode), "mode of a new file");
    // SEEK_DATA and SEEK_HOLE of a file with no holes: data where asked, the hole at the end.
    errno = 0;
    report("seek-data-hole",
           lseek(fd, 2, SEEK_DATA) == 2 && lseek(fd, 0, SEEK_HOLE) == 5 && lseek(fd, 0, SEEK_CUR) == 5 &&
               lseek(fd, 5, SEEK_DATA) == -1 && errno == ENXIO,
           "lseek SEEK_DATA, SEEK_HOLE");
    // A regular file takes and gives a whole large transfer in one call, which callers count on
    // (Python's importlib writes a resource it extracts with one os.write).
    enum { LARGE = 300000 };
    unsigned char *large = malloc(LARGE), *back = calloc(1, LARGE);
    for (size_t i = 0; large && i < LARGE; ++i) large[i] = (unsigned char)(i * 7);
    int large_fd = open("large", O_RDWR | O_CREAT | O_TRUNC, 0600);
    struct iovec halves[2] = {{back, LARGE / 3}, {back + LARGE / 3, LARGE - LARGE / 3}};
    report("file-large-transfer",
           large && back && large_fd >= 0 && write(large_fd, large, LARGE) == LARGE && lseek(large_fd, 0, SEEK_SET) == 0 &&
               read(large_fd, back, LARGE) == LARGE && !memcmp(large, back, LARGE) && lseek(large_fd, 0, SEEK_SET) == 0 &&
               memset(back, 0, LARGE) && readv(large_fd, halves, 2) == LARGE && !memcmp(large, back, LARGE),
           "a write or read of 300000 bytes came short");
    if (large_fd >= 0) close(large_fd);
    unlink("large");
    free(large);
    free(back);
    report("fchmod", fchmod(fd, 0600) == 0 && stat("file", &status) == 0 && (status.st_mode & 0777) == 0600,
           "fchmod");
    snprintf(fd_path, sizeof(fd_path), "/proc/self/fd/%d", fd);
    char target[4096] = {0}, expected[4096];
    snprintf(expected, sizeof(expected), "%s/file", base);
    report("proc-fd", readlink(fd_path, target, sizeof(target) - 1) > 0 && !strcmp(target, expected), target);
    errno = 0;
    report("create-exclusive", open("file", O_RDWR | O_CREAT | O_EXCL, 0600) == -1 && errno == EEXIST,
           "expected EEXIST");

    report("mkdir", mkdir("dir", 0755) == 0 && stat("dir", &status) == 0 && S_ISDIR(status.st_mode), "mkdir");
    report("symlink", symlink("../file", "dir/link") == 0 && readlink("dir/link", target, sizeof(target)) == 7 &&
                      !memcmp(target, "../file", 7), "symlink and readlink");
    report("follow", stat("dir/link", &status) == 0 && S_ISREG(status.st_mode) && status.st_size == 5 &&
                     lstat("dir/link", &status) == 0 && S_ISLNK(status.st_mode), "stat follows, lstat does not");
    int directory = open("dir", O_RDONLY | O_DIRECTORY);
    int inside = directory >= 0 ? openat(directory, "link", O_RDONLY) : -1;
    report("openat", inside >= 0 && read(inside, buffer, 5) == 5 && !memcmp(buffer, "hello", 5), "openat(dirfd)");
    if (inside >= 0) close(inside);
    report("fchdir", directory >= 0 && fchdir(directory) == 0 && getcwd(cwd, sizeof(cwd)) &&
                     !strcmp(cwd + strlen(base), "/dir") && chdir("..") == 0, "fchdir");
    if (directory >= 0) close(directory);
    report("link", link("file", "hard") == 0 && stat("hard", &status) == 0 && status.st_nlink == 2, "link");
    report("rename", rename("hard", "dir/moved") == 0 && access("dir/moved", F_OK) == 0 &&
                     access("hard", F_OK) == -1 && errno == ENOENT, "rename");
    report("readdir", count_entries(".") == 4 && count_entries("dir") == 4, "entries of the directories");
    struct timespec times[2] = {{1000000000, 0}, {1234567890, 500}};
    report("utimensat", utimensat(AT_FDCWD, "file", times, 0) == 0 && stat("file", &status) == 0 &&
                        status.st_mtim.tv_sec == 1234567890 && status.st_mtim.tv_nsec == 500, "times");
    report("access", access("file", R_OK | W_OK) == 0 && access(".", X_OK) == 0, "access");
    errno = 0;
    report("rmdir-nonempty", rmdir("dir") == -1 && (errno == ENOTEMPTY || errno == EEXIST), "expected ENOTEMPTY");
    errno = 0;
    report("unlink-directory", unlink("dir") == -1 && errno == EISDIR, "expected EISDIR");
    errno = 0;
    report("trailing-slash", open("file/", O_RDONLY) == -1 && errno == ENOTDIR, "expected ENOTDIR");
    report("cleanup", unlink("dir/link") == 0 && unlink("dir/moved") == 0 && rmdir("dir") == 0 &&
                      unlink("file") == 0 && chdir("/") == 0 && rmdir(base) == 0, "removing the files");
    if (fd >= 0) close(fd);

    struct statfs proc;
    report("proc-exe", readlink("/proc/self/exe", target, sizeof(target)) > 0 && target[0] == '/', "/proc/self/exe");
    report("proc-statfs", statfs("/proc", &proc) == 0 && proc.f_type == 0x9fa0, "statfs of /proc");
    check_proc_filesystems();
    int null = open("/dev/null", O_WRONLY);
    report("dev-null", null >= 0 && write(null, "x", 1) == 1, "/dev/null");
    if (null >= 0) close(null);
    report("dotdot-root", chdir("/../..") == 0 && getcwd(cwd, sizeof(cwd)) && !strcmp(cwd, "/"), ".. above /");
}

// A directory's listing (runtime/core/fs/listing.h): getdents64 into a buffer that holds two
// records, d_off and lseek(SEEK_CUR) agreeing, telldir and seekdir, rewinddir, and a directory
// that changes while it is read (POSIX: every name neither made nor removed meanwhile comes
// exactly once).
enum { LISTED = 300 };

// Names "eNNN" seen in getdents64 records: counts per number in seen[], the others in *other.
static int count_records(const char *buffer, long length, int seen[LISTED + 100], int *other, int64_t *last_off) {
    for (long at = 0; at < length;) {
        struct linux_dirent64 {
            uint64_t ino;
            int64_t off;
            unsigned short reclen;
            unsigned char type;
            char name[];
        } const *record = (const void *)(buffer + at);
        if (record->reclen < 20 || at + record->reclen > length) return 0;
        int number;
        if (sscanf(record->name, "e%d", &number) == 1 && number >= 0 && number < LISTED + 100) ++seen[number];
        else ++*other;
        *last_off = record->off;
        at += record->reclen;
    }
    return 1;
}

static void check_listing(void) {
    char base[] = "/tmp/smoke-list.XXXXXX", path[64];
    report("list-mkdtemp", mkdtemp(base) != NULL, "mkdtemp below /tmp");
    int made = 1;
    for (int number = 0; number < LISTED && made; ++number) {
        snprintf(path, sizeof(path), "%s/e%03d", base, number);
        int fd = open(path, O_WRONLY | O_CREAT, 0600);
        made = fd >= 0 && close(fd) == 0;
    }
    report("list-make", made, "making the files");

    // getdents64 two records at a time; d_off of the last record is where lseek says it is.
    int directory = open(base, O_RDONLY | O_DIRECTORY);
    int seen[LISTED + 100] = {0}, other = 0, calls = 0, positions = 1;
    char small[64];
    long length;
    int64_t last = 0;
    while ((length = syscall(SYS_getdents64, directory, small, sizeof(small))) > 0 && calls < 10000) {
        ++calls;
        if (!count_records(small, length, seen, &other, &last)) break;
        positions &= lseek(directory, 0, SEEK_CUR) == last;
    }
    int once = 1;
    for (int number = 0; number < LISTED; ++number) once &= seen[number] == 1;
    report("list-small-buffer", length == 0 && once && other == 2, "every name once, with . and ..");
    report("list-position", positions && calls > LISTED / 3, "lseek(SEEK_CUR) is the last record's d_off");
    errno = 0;
    report("list-too-small", lseek(directory, 0, SEEK_SET) == 0 &&
                                 syscall(SYS_getdents64, directory, small, 8) == -1 && errno == EINVAL,
           "expected EINVAL for a buffer without room for a record");
    close(directory);

    // telldir and seekdir: the entry after a position comes again after seeking back to it.
    DIR *stream = opendir(base);
    struct dirent *entry = NULL;
    for (int index = 0; stream && index < 150 && (entry = readdir(stream)); ++index) {
    }
    long middle = stream ? telldir(stream) : -1;
    char after[256] = "";
    if (stream && (entry = readdir(stream))) snprintf(after, sizeof(after), "%s", entry->d_name);
    int rest = 0;
    while (stream && readdir(stream)) ++rest;
    if (stream) seekdir(stream, middle);
    entry = stream ? readdir(stream) : NULL;
    report("list-seekdir", *after && entry && !strcmp(entry->d_name, after) && rest == LISTED + 2 - 151,
           "the entry after telldir's position");
    int again = 0;
    if (stream) rewinddir(stream);
    while (stream && readdir(stream)) ++again;
    report("list-rewinddir", again == LISTED + 2, "everything again after rewinddir");

    // Changes while the listing is read: 20 names made, the 10 last-numbered removed (which may
    // or may not come), and every other name exactly once.
    if (stream) rewinddir(stream);
    memset(seen, 0, sizeof(seen));
    for (int index = 0; stream && index < 50 && (entry = readdir(stream)); ++index) {
        int number;
        if (sscanf(entry->d_name, "e%d", &number) == 1 && number >= 0 && number < LISTED + 100) ++seen[number];
    }
    for (int number = LISTED; number < LISTED + 20; ++number) {
        snprintf(path, sizeof(path), "%s/e%03d", base, number);
        int fd = open(path, O_WRONLY | O_CREAT, 0600);
        if (fd >= 0) close(fd);
    }
    for (int number = LISTED - 10; number < LISTED; ++number) {
        snprintf(path, sizeof(path), "%s/e%03d", base, number);
        unlink(path);
    }
    while (stream && (entry = readdir(stream))) {
        int number;
        if (sscanf(entry->d_name, "e%d", &number) == 1 && number >= 0 && number < LISTED + 100) ++seen[number];
    }
    once = 1;
    for (int number = 0; number < LISTED + 20; ++number)
        once &= number < LISTED - 10 ? seen[number] == 1 : seen[number] <= 1;
    report("list-changing", once, "a name neither made nor removed came twice or not at all");
    again = 0;
    if (stream) rewinddir(stream);
    while (stream && readdir(stream)) ++again;
    report("list-rewind-new", again == LISTED + 2 + 20 - 10, "rewinddir shows the names made since");
    if (stream) closedir(stream);

    for (int number = 0; number < LISTED + 20; ++number) {
        snprintf(path, sizeof(path), "%s/e%03d", base, number);
        unlink(path);
    }
    report("list-cleanup", rmdir(base) == 0, "removing the directory");
}

// The older and vectored file calls, made directly: utime, utimes, futimesat, the old getdents, preadv,
// pwritev, preadv2, pwritev2 and fchmodat2.
#ifndef SYS_fchmodat2
#define SYS_fchmodat2 452
#endif
#ifndef RWF_HIPRI
#define RWF_HIPRI 1
#define RWF_DSYNC 2
#endif

// The old getdents's records in `buffer`: whether it lists `name` with type `type`, and how many.
static int old_dirents_list(const char *buffer, long length, const char *name, unsigned char type, int *count) {
    int found = 0;
    *count = 0;
    for (long at = 0; at < length;) {
        unsigned short size;
        memcpy(&size, buffer + at + 16, sizeof(size));
        if (size < 20 || at + size > length) return 0;
        found |= !strcmp(buffer + at + 18, name) && (unsigned char)buffer[at + size - 1] == type;
        ++*count;
        at += size;
    }
    return found;
}

static void check_old_file_calls(void) {
    char base[] = "/tmp/smoke-calls.XXXXXX", path[64], link_path[64];
    report("calls-mkdtemp", mkdtemp(base) != NULL, "mkdtemp below /tmp");
    snprintf(path, sizeof(path), "%s/file", base);
    snprintf(link_path, sizeof(link_path), "%s/link", base);
    int fd = open(path, O_RDWR | O_CREAT, 0644);
    report("calls-create", fd >= 0 && write(fd, "hello world", 11) == 11 && symlink("file", link_path) == 0,
           "the file and a link to it");
    struct stat status;

    long times[2] = {100, 200};
    report("utime", syscall(SYS_utime, path, times) == 0 && stat(path, &status) == 0 && status.st_atime == 100 &&
                    status.st_mtim.tv_sec == 200 && status.st_mtim.tv_nsec == 0, "utime");
    time_t now = time(NULL);
    report("utime-now", syscall(SYS_utime, path, NULL) == 0 && stat(path, &status) == 0 &&
                        status.st_mtime >= now - 5, "utime with no times");
    errno = 0;
    report("utime-missing", syscall(SYS_utime, "/definitely/missing", times) == -1 && errno == ENOENT,
           "expected ENOENT");
    struct timeval values[2] = {{300, 5}, {400, 999999}};
    report("utimes", syscall(SYS_utimes, path, values) == 0 && stat(path, &status) == 0 &&
                     status.st_atim.tv_nsec == 5000 && status.st_mtim.tv_sec == 400 &&
                     status.st_mtim.tv_nsec == 999999000, "utimes");
    int directory = open(base, O_RDONLY | O_DIRECTORY);
    values[0].tv_sec = 500;
    report("futimesat", syscall(SYS_futimesat, directory, "file", values) == 0 && stat(path, &status) == 0 &&
                        status.st_atime == 500 && status.st_mtime == 400, "futimesat relative to a directory");
    values[1].tv_usec = 1000000;
    errno = 0;
    report("utimes-invalid", syscall(SYS_utimes, path, values) == -1 && errno == EINVAL, "expected EINVAL");
    errno = 0;
    report("utimes-fault", syscall(SYS_utimes, path, (void *)16) == -1 && errno == EFAULT, "expected EFAULT");

    char entries[1024];
    long length = directory >= 0 ? syscall(SYS_getdents, directory, entries, sizeof(entries)) : -1;
    int count = 0;
    report("getdents-old", length > 0 && old_dirents_list(entries, length, "file", DT_REG, &count) &&
                           old_dirents_list(entries, length, ".", DT_DIR, &count) &&
                           old_dirents_list(entries, length, "link", DT_LNK, &count) && count == 4,
           "the old getdents's records");
    report("getdents-old-end", directory >= 0 && syscall(SYS_getdents, directory, entries, sizeof(entries)) == 0,
           "end of the directory");
    errno = 0;
    report("getdents-old-notdir", syscall(SYS_getdents, fd, entries, sizeof(entries)) == -1 && errno == ENOTDIR,
           "expected ENOTDIR");
    errno = 0;
    report("getdents-old-badf", syscall(SYS_getdents, 999, entries, sizeof(entries)) == -1 && errno == EBADF,
           "expected EBADF");
    if (directory >= 0) close(directory);

    char first[5] = {0}, second[7] = {0};
    struct iovec parts[2] = {{first, 5}, {second, 6}};
    lseek(fd, 3, SEEK_SET);
    report("preadv", syscall(SYS_preadv, fd, parts, 2, 0L, 0L) == 11 && !memcmp(first, "hello", 5) &&
                     !strcmp(second, " world") && lseek(fd, 0, SEEK_CUR) == 3, "preadv, the offset untouched");
    struct iovec patch[2] = {{"W", 1}, {"ORLD", 4}};
    char text[16] = {0};
    report("pwritev", syscall(SYS_pwritev, fd, patch, 2, 6L, 0L) == 5 && pread(fd, text, 11, 0) == 11 &&
                      !strcmp(text, "hello WORLD") && lseek(fd, 0, SEEK_CUR) == 3, "pwritev");
    errno = 0;
    report("preadv-negative", syscall(SYS_preadv, fd, parts, 2, -1L, 0L) == -1 && errno == EINVAL, "expected EINVAL");
    int ends[2];
    errno = 0;
    report("preadv-pipe", pipe(ends) == 0 && syscall(SYS_preadv, ends[0], parts, 1, 0L, 0L) == -1 && errno == ESPIPE,
           "expected ESPIPE");
    close(ends[0]);
    close(ends[1]);
    errno = 0;
    report("preadv-badf", syscall(SYS_preadv, 999, parts, 1, 0L, 0L) == -1 && errno == EBADF, "expected EBADF");
    errno = 0;
    report("preadv-count", syscall(SYS_preadv, fd, parts, 1025, 0L, 0L) == -1 && errno == EINVAL, "expected EINVAL");
    // The v2 forms: offset -1 is the file's own, which moves; RWF_* flags.
    memset(first, 0, sizeof(first));
    struct iovec one = {first, 3};
    report("preadv2", syscall(SYS_preadv2, fd, &one, 1, -1L, 0L, 0) == 3 && !memcmp(first, "lo ", 3) &&
                      lseek(fd, 0, SEEK_CUR) == 6, "preadv2 at the file's offset");
    report("preadv2-offset", syscall(SYS_preadv2, fd, &one, 1, 0L, 0L, RWF_HIPRI) == 3 && !memcmp(first, "hel", 3) &&
                             lseek(fd, 0, SEEK_CUR) == 6, "preadv2 at an offset, RWF_HIPRI");
    struct iovec tail = {"!", 1};
    report("pwritev2", syscall(SYS_pwritev2, fd, &tail, 1, 11L, 0L, RWF_DSYNC) == 1 && pread(fd, text, 12, 0) == 12 &&
                       !memcmp(text, "hello WORLD!", 12), "pwritev2 with RWF_DSYNC");
    errno = 0;
    report("preadv2-flags", syscall(SYS_preadv2, fd, &one, 1, 0L, 0L, 0x40000000) == -1 && errno == EOPNOTSUPP,
           "expected EOPNOTSUPP");

    report("fchmodat2", syscall(SYS_fchmodat2, AT_FDCWD, path, 0604, 0) == 0 && stat(path, &status) == 0 &&
                        (status.st_mode & 07777) == 0604, "fchmodat2");
    report("fchmodat2-nofollow", syscall(SYS_fchmodat2, AT_FDCWD, path, 0600, AT_SYMLINK_NOFOLLOW) == 0 &&
                                 stat(path, &status) == 0 && (status.st_mode & 07777) == 0600,
           "fchmodat2 of a file with AT_SYMLINK_NOFOLLOW");
    errno = 0;
    report("fchmodat2-link", syscall(SYS_fchmodat2, AT_FDCWD, link_path, 0600, AT_SYMLINK_NOFOLLOW) == -1 &&
                             errno == EOPNOTSUPP, "expected EOPNOTSUPP for a link");
    report("fchmodat2-empty", syscall(SYS_fchmodat2, fd, "", 0640, AT_EMPTY_PATH) == 0 && stat(path, &status) == 0 &&
                              (status.st_mode & 07777) == 0640, "fchmodat2 of the open file");
    errno = 0;
    report("fchmodat2-flags", syscall(SYS_fchmodat2, AT_FDCWD, path, 0600, 1) == -1 && errno == EINVAL,
           "expected EINVAL");
    errno = 0;
    report("fchmodat2-missing", syscall(SYS_fchmodat2, AT_FDCWD, "/definitely/missing", 0600, 0) == -1 &&
                                errno == ENOENT, "expected ENOENT");
    // fchmodat has no flags: whatever its fourth register holds does not count.
    report("fchmodat-noflags", syscall(SYS_fchmodat, AT_FDCWD, path, 0644, 0x5a5a) == 0 && stat(path, &status) == 0 &&
                               (status.st_mode & 07777) == 0644, "fchmodat with junk after its arguments");

    if (fd >= 0) close(fd);
    report("calls-cleanup", unlink(link_path) == 0 && unlink(path) == 0 && rmdir(base) == 0, "removing the files");
}

static void check_time(void) {
    struct timespec start, end, rest = {0, 10 * 1000 * 1000};
    report("clock-gettime", clock_gettime(CLOCK_MONOTONIC, &start) == 0, "vDSO clock_gettime");
    report("nanosleep", nanosleep(&rest, NULL) == 0, "nanosleep");
    clock_gettime(CLOCK_MONOTONIC, &end);
    int64_t elapsed = (end.tv_sec - start.tv_sec) * 1000000000LL + (end.tv_nsec - start.tv_nsec);
    report("clock-advances", elapsed >= 10 * 1000 * 1000, "monotonic clock did not advance across the sleep");
    report("time", time(NULL) > 1600000000, "wall clock");
    // getrusage (x86-64's 98): the process's CPU time grows with its work, in normalized timevals.
    struct rusage before, after;
    int got = getrusage(RUSAGE_SELF, &before) == 0;
    volatile uint64_t spin = 0;
    for (uint64_t i = 0; i < 50 * 1000 * 1000; ++i) spin += i;
    got = got && getrusage(RUSAGE_SELF, &after) == 0;
    int64_t used_us = (after.ru_utime.tv_sec + after.ru_stime.tv_sec) * 1000000LL + after.ru_utime.tv_usec +
                      after.ru_stime.tv_usec;
    int64_t before_us = (before.ru_utime.tv_sec + before.ru_stime.tv_sec) * 1000000LL + before.ru_utime.tv_usec +
                        before.ru_stime.tv_usec;
    struct rusage thread, children;
    report("getrusage", got && after.ru_utime.tv_usec < 1000000 && before_us >= 0 && used_us > before_us &&
                        used_us < 3600LL * 1000000 && getrusage(RUSAGE_THREAD, &thread) == 0 &&
                        getrusage(RUSAGE_CHILDREN, &children) == 0 && getrusage(7, &thread) == -1 && errno == EINVAL,
           "getrusage");
}

static void check_process(void) {
    unsigned char random[16] = {0}, zero[16] = {0};
    report("getrandom", getrandom(random, sizeof(random), 0) == sizeof(random) && memcmp(random, zero, 16),
           "getrandom");
    struct utsname name;
    report("uname", uname(&name) == 0 && !strcmp(name.machine, "x86_64"), name.machine);
    report("pid", getpid() > 0 && getpid() == getpid(), "getpid");
    sigset_t set, old;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    report("sigprocmask", sigprocmask(SIG_BLOCK, &set, &old) == 0 && sigprocmask(SIG_SETMASK, &old, &set) == 0 &&
                          sigismember(&set, SIGUSR1), "mask did not round-trip");
    struct sigaction action = {.sa_handler = SIG_IGN}, previous;
    report("sigaction", sigaction(SIGUSR2, &action, NULL) == 0 && sigaction(SIGUSR2, NULL, &previous) == 0 &&
                        previous.sa_handler == SIG_IGN, "disposition did not round-trip");
    char cwd[4096];
    report("getcwd", getcwd(cwd, sizeof(cwd)) && cwd[0] == '/', "getcwd");
    // chdir(".") keeps the working directory (Go's exec.Cmd with Dir "." does it in the child).
    struct stat here;
    char again[4096];
    report("chdir-dot", chdir(".") == 0 && stat(".", &here) == 0 && S_ISDIR(here.st_mode) && chdir("/tmp") == 0 &&
                        chdir(".") == 0 && stat(".", &here) == 0 && S_ISDIR(here.st_mode) &&
                        getcwd(again, sizeof(again)) && !strcmp(again, "/tmp") && chdir(cwd) == 0,
           "the working directory after chdir(\".\")");
    // What runtimes size themselves by (Go's GOMAXPROCS, HotSpot's threads and heap): the CPUs the
    // process may run on, the one it runs on, its nice value and the machine's memory.
    cpu_set_t cpus;
    CPU_ZERO(&cpus);
    unsigned cpu = ~0u, node = ~0u;
    errno = 0;
    int nice_value = getpriority(PRIO_PROCESS, 0);
    int nice_errno = errno;
    struct sched_param param = {.sched_priority = -1};
    report("sched", sched_getaffinity(0, sizeof(cpus), &cpus) == 0 && CPU_COUNT(&cpus) >= 1 &&
                    syscall(SYS_getcpu, &cpu, &node, NULL) == 0 && CPU_ISSET(cpu, &cpus) && sched_getcpu() == (int)cpu &&
                    nice_value >= -20 && nice_value <= 19 && nice_errno == 0 && syscall(SYS_sched_getparam, 0, &param) == 0 &&
                    param.sched_priority == 0 && syscall(SYS_sched_getscheduler, 0) == SCHED_OTHER,
           "affinity, getcpu, getpriority or the scheduling policy");
    struct sysinfo info = {0};
    report("sysinfo", sysinfo(&info) == 0 && info.totalram > 0 && info.mem_unit > 0 && info.freeram <= info.totalram,
           "sysinfo");
}

// ---- Threads and processes ------------------------------------------------------------------------

extern char **environ;

enum { THREADS = 4, ROUNDS = 20000 };
static pthread_mutex_t counter_lock = PTHREAD_MUTEX_INITIALIZER;
static long counter;

static void *count_up(void *argument) {
    thread_local_value += (int)(intptr_t)argument; // each thread has its own
    for (int i = 0; i < ROUNDS; ++i) {
        pthread_mutex_lock(&counter_lock);
        ++counter;
        pthread_mutex_unlock(&counter_lock);
    }
    long own_tid = syscall(SYS_gettid) != getpid();
    return (void *)(intptr_t)(thread_local_value * 2 + own_tid);
}

// Detached threads end through musl's __unmapself: munmap of their own stack, then exit, with
// nothing on the stack in between. Signals to the process meanwhile stop threads at safe points,
// also between the two (HotSpot's threads ending at JVM exit).
static int detached_done;
static void count_signal(int signal) { (void)signal; }
static void *end_detached(void *argument) {
    (void)argument;
    __atomic_fetch_add(&detached_done, 1, __ATOMIC_RELAXED);
    return NULL;
}

static void check_detached_threads(void) {
    enum { DETACHED = 500 };
    struct sigaction action = {.sa_handler = count_signal}, previous;
    sigaction(SIGUSR1, &action, &previous);
    pthread_attr_t detached;
    pthread_attr_init(&detached);
    pthread_attr_setdetachstate(&detached, PTHREAD_CREATE_DETACHED);
    int created = 0;
    for (; created < DETACHED; ++created) {
        pthread_t thread;
        if (pthread_create(&thread, &detached, end_detached, NULL)) break;
        for (int k = 0; k < 3; ++k) kill(getpid(), SIGUSR1);
    }
    pthread_attr_destroy(&detached);
    for (int wait = 0; wait < 5000 && __atomic_load_n(&detached_done, __ATOMIC_RELAXED) < created; ++wait)
        usleep(1000);
    sigaction(SIGUSR1, &previous, NULL);
    report("thread-detached-exit", created == DETACHED && __atomic_load_n(&detached_done, __ATOMIC_RELAXED) == DETACHED,
           "detached threads did not all end");
}

static void check_threads(void) {
    pthread_t threads[THREADS];
    int created = 0;
    for (intptr_t i = 0; i < THREADS; ++i) created += !pthread_create(&threads[i], NULL, count_up, (void *)i);
    report("pthread-create", created == THREADS, "pthread_create");
    long results = 0;
    for (int i = 0; i < created; ++i) {
        void *result;
        if (!pthread_join(threads[i], &result)) results += (intptr_t)result;
    }
    // (7 + i) * 2 + 1 for i = 0..3
    report("pthread-join", results == 2 * (4 * 7 + 6) + THREADS, "thread results");
    report("pthread-mutex", counter == THREADS * ROUNDS, "lost increments");
    report("thread-local", thread_local_value == 8, "the main thread's TLS changed");
}

// What a child process exits with, or -1.
static int exit_status(pid_t pid) {
    int status;
    if (pid < 0 || waitpid(pid, &status, 0) != pid) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

// ---- Futexes whose words hold tids -------------------------------------------------------------
//
// A PI futex's word and a robust mutex's word hold their owner's tid as gettid gives it: the
// kernel must read them as the process's own ids, whatever they are to the host.

enum { NO_SUCH_TID = 0x3ffffff0 }; // above any pid_max

static void sleep_ms(int ms);

static long futex_call(uint32_t *word, int op, uint32_t value) {
    return syscall(SYS_futex, word, op, value, NULL, NULL, 0);
}

static uint32_t pi_word;
static volatile long pi_contender;

static void *take_pi_word(void *argument) {
    (void)argument;
    pi_contender = syscall(SYS_gettid);
    long taken = futex_call(&pi_word, FUTEX_LOCK_PI_PRIVATE, 0);
    uint32_t owner = __atomic_load_n(&pi_word, __ATOMIC_SEQ_CST) & FUTEX_TID_MASK;
    long freed = futex_call(&pi_word, FUTEX_UNLOCK_PI_PRIVATE, 0);
    return (void *)(intptr_t)(!taken && owner == (uint32_t)pi_contender && !freed);
}

static pthread_mutex_t pi_lock;
static long pi_counter;

static void *count_under_pi(void *argument) {
    (void)argument;
    for (int i = 0; i < ROUNDS; ++i) {
        pthread_mutex_lock(&pi_lock);
        ++pi_counter;
        pthread_mutex_unlock(&pi_lock);
    }
    return NULL;
}

static pthread_mutex_t robust_lock;

static void *lock_and_end(void *mutex) { return (void *)(intptr_t)pthread_mutex_lock(mutex); }

// Whether a robust mutex reports its owner's death, and is usable again once made consistent.
// `taken` is what taking it answered already (0: take it now).
static int owner_died_taken(pthread_mutex_t *mutex, int taken) {
    if (!taken) taken = pthread_mutex_lock(mutex);
    if (taken != EOWNERDEAD || pthread_mutex_consistent(mutex)) return 0;
    if (pthread_mutex_unlock(mutex) || pthread_mutex_lock(mutex)) return 0;
    return !pthread_mutex_unlock(mutex);
}

static int owner_died(pthread_mutex_t *mutex) { return owner_died_taken(mutex, 0); }

// A process-shared robust mutex in memory a fork child shares: anonymous, or, where the runtime has
// no shared anonymous memory (the Windows worker), a file below SMOKE_SHARED_DIR, which every
// process of the test sees. MAP_FAILED when neither works.
static pthread_mutex_t *shared_robust_mutex(void) {
    pthread_mutex_t *mutex = mmap(NULL, sizeof(*mutex), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (mutex == MAP_FAILED) {
        const char *shared = getenv("SMOKE_SHARED_DIR");
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/smoke-robust.XXXXXX", shared && *shared ? shared : "/tmp");
        int fd = mkstemp(path);
        if (fd < 0) return MAP_FAILED;
        if (!ftruncate(fd, sizeof(*mutex)))
            mutex = mmap(NULL, sizeof(*mutex), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        close(fd);
        unlink(path);
        if (mutex == MAP_FAILED) return MAP_FAILED;
    }
    pthread_mutexattr_t attributes;
    pthread_mutexattr_init(&attributes);
    pthread_mutexattr_setpshared(&attributes, PTHREAD_PROCESS_SHARED);
    pthread_mutexattr_setrobust(&attributes, PTHREAD_MUTEX_ROBUST);
    if (pthread_mutex_init(mutex, &attributes)) {
        munmap(mutex, sizeof(*mutex));
        return MAP_FAILED;
    }
    return mutex;
}

// A child that takes `mutex` and waits to be killed, and the pipe end it says so on. Its pid, or -1.
static pid_t lock_in_child(pthread_mutex_t *mutex, int *told) {
    int ends[2];
    if (pipe(ends)) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        close(ends[0]);
        char locked = pthread_mutex_lock(mutex) == 0;
        if (write(ends[1], &locked, 1) != 1) _exit(1);
        for (;;) pause();
    }
    close(ends[1]);
    char locked = 0;
    if (pid > 0 && (read(ends[0], &locked, 1) != 1 || !locked)) {
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        pid = -1;
    }
    *told = ends[0];
    return pid;
}

// The owner of a process-shared robust mutex is killed by `signal`. SIGKILL runs no code of the
// owner's: the kernel walks its robust list all the same, before the parent's wait returns, so a
// trylock right after the wait finds the mutex free with its owner dead. NULL, or what failed.
static const char *owner_killed(pthread_mutex_t *mutex, int signal) {
    int told;
    pid_t pid = lock_in_child(mutex, &told);
    if (pid < 0) return "the child did not take the mutex";
    close(told);
    kill(pid, signal);
    if (exit_status(pid) != 128 + signal) return "the child did not die of the signal";
    return owner_died_taken(mutex, pthread_mutex_trylock(mutex)) ? NULL : "no EOWNERDEAD right after the wait";
}

// The waiter, which owns the mutex once it has it: NULL, or what failed.
static void *wait_for_mutex(void *mutex) {
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 3;
    int taken = pthread_mutex_timedlock(mutex, &deadline);
    if (taken == ETIMEDOUT) return "the waiter was not woken";
    return owner_died_taken(mutex, taken) ? NULL : "the waiter did not get EOWNERDEAD";
}

// A thread of this process sleeps on the mutex when its owner, another process, is killed by
// SIGKILL: the walk wakes it, and it takes the mutex with EOWNERDEAD.
static const char *waiter_woken(pthread_mutex_t *mutex) {
    int told;
    pid_t pid = lock_in_child(mutex, &told);
    if (pid < 0) return "the child did not take the mutex";
    close(told);
    pthread_t thread;
    void *failed = "no waiter thread";
    int waiting = !pthread_create(&thread, NULL, wait_for_mutex, mutex);
    sleep_ms(200); // long enough for the thread to sleep on the word
    kill(pid, SIGKILL);
    int status = exit_status(pid);
    if (waiting) pthread_join(thread, &failed);
    return status != 128 + SIGKILL ? "the child did not die of SIGKILL" : failed;
}

static void *read_robust_head(void *head) {
    void *other = NULL;
    size_t size = 0;
    long got = syscall(SYS_get_robust_list, getpid(), &other, &size);
    return (void *)(intptr_t)(!got && other == *(void **)head && size == 24);
}

static volatile sig_atomic_t futex_alarms;
static void count_futex_alarm(int number) {
    (void)number;
    ++futex_alarms;
}

// FUTEX_WAKE and FUTEX_CMP_REQUEUE do not sleep, so a signal whose handler was set without
// SA_RESTART never makes them fail with EINTR: who woke somebody would not know that nobody was.
static void check_futex_wake_signalled(void) {
    enum { ALARMS = 1000, CALLS = 20000000 };
    struct sigaction action = {.sa_handler = count_futex_alarm}, old;
    struct itimerval every = {{0, 100}, {0, 100}}, stop = {{0, 0}, {0, 0}};
    static uint32_t words[2];
    int interrupted = 0;
    sigaction(SIGALRM, &action, &old);
    setitimer(ITIMER_REAL, &every, NULL);
    for (int i = 0; i < CALLS && futex_alarms < ALARMS; ++i) {
        interrupted += futex_call(&words[0], FUTEX_WAKE_PRIVATE, 1) != 0;
        interrupted += syscall(SYS_futex, &words[0], FUTEX_CMP_REQUEUE_PRIVATE, 1, 1L, &words[1], 0) != 0;
    }
    setitimer(ITIMER_REAL, &stop, NULL);
    sigaction(SIGALRM, &old, NULL);
    report("futex-wake-signalled", !interrupted && futex_alarms > 0, "a wake was interrupted");
}

static void check_futexes(void) {
    uint32_t self = (uint32_t)syscall(SYS_gettid);
    void *head;
    size_t size;
    // The owner's tid decides: our own (EDEADLK), no thread at all (ESRCH), not ours to free (EPERM).
    pi_word = self;
    report("pi-futex-deadlock", futex_call(&pi_word, FUTEX_LOCK_PI_PRIVATE, 0) == -1 && errno == EDEADLK, "EDEADLK");
    pi_word = NO_SUCH_TID;
    report("pi-futex-no-owner", futex_call(&pi_word, FUTEX_LOCK_PI_PRIVATE, 0) == -1 && errno == ESRCH, "ESRCH");
    report("pi-futex-not-owner", futex_call(&pi_word, FUTEX_UNLOCK_PI_PRIVATE, 0) == -1 && errno == EPERM, "EPERM");
    // Contended: the waiter marks the word, and the unlock hands it over.
    pi_word = self;
    pthread_t thread;
    void *result = NULL;
    int waited = !pthread_create(&thread, NULL, take_pi_word, NULL);
    for (int i = 0; waited && i < 5000 && !(__atomic_load_n(&pi_word, __ATOMIC_SEQ_CST) & FUTEX_WAITERS); ++i)
        sleep_ms(1);
    waited = waited && (pi_word & FUTEX_WAITERS) && (pi_word & FUTEX_TID_MASK) == self;
    long freed = futex_call(&pi_word, FUTEX_UNLOCK_PI_PRIVATE, 0);
    if (waited) pthread_join(thread, &result);
    report("pi-futex-handoff", waited && !freed && result && !pi_word, "the waiter did not take the word");

    // A priority-inheritance mutex that four threads contend for.
    pthread_mutexattr_t attributes;
    pthread_mutexattr_init(&attributes);
    int made = !pthread_mutexattr_setprotocol(&attributes, PTHREAD_PRIO_INHERIT) &&
               !pthread_mutex_init(&pi_lock, &attributes);
    pthread_t threads[THREADS];
    int created = 0;
    for (int i = 0; made && i < THREADS; ++i) created += !pthread_create(&threads[i], NULL, count_under_pi, NULL);
    for (int i = 0; i < created; ++i) pthread_join(threads[i], NULL);
    report("pi-mutex", made && created == THREADS && pi_counter == THREADS * ROUNDS, "lost increments");

    // A robust mutex whose owner thread ends.
    pthread_mutexattr_init(&attributes);
    made = !pthread_mutexattr_setrobust(&attributes, PTHREAD_MUTEX_ROBUST) &&
           !pthread_mutex_init(&robust_lock, &attributes);
    result = (void *)(intptr_t)-1;
    if (made && !pthread_create(&thread, NULL, lock_and_end, &robust_lock)) pthread_join(thread, &result);
    report("robust-mutex-thread", made && !result && owner_died(&robust_lock), "no EOWNERDEAD");

    // A process-shared robust mutex in shared memory, whose owner process a signal ends: one it
    // could catch (SIGTERM's default action), and SIGKILL, which runs nothing of it.
    pthread_mutex_t *shared = shared_robust_mutex();
    char detail[128] = "no shared memory";
    const char *failed = shared == MAP_FAILED ? detail : NULL;
    if (!failed && (failed = owner_killed(shared, SIGTERM)))
        snprintf(detail, sizeof(detail), "SIGTERM: %s", failed);
    if (!failed && (failed = owner_killed(shared, SIGKILL)))
        snprintf(detail, sizeof(detail), "SIGKILL: %s", failed);
    report("robust-mutex-process", !failed, detail);
    failed = shared == MAP_FAILED ? "no shared memory" : waiter_woken(shared);
    report("robust-mutex-process-waiter", !failed, failed ? failed : "");
    if (shared != MAP_FAILED) munmap(shared, sizeof(*shared));

    // get_robust_list: the calling thread's, and another thread's by its tid. (musl registers the
    // list once the thread takes a process-shared robust mutex.)
    static pthread_mutex_t registering;
    pthread_mutexattr_init(&attributes);
    pthread_mutexattr_setpshared(&attributes, PTHREAD_PROCESS_SHARED);
    pthread_mutexattr_setrobust(&attributes, PTHREAD_MUTEX_ROBUST);
    if (!pthread_mutex_init(&registering, &attributes) && !pthread_mutex_lock(&registering))
        pthread_mutex_unlock(&registering);
    head = NULL;
    size = 0;
    int listed = !syscall(SYS_get_robust_list, 0, &head, &size) && head && size == 24;
    result = NULL;
    if (listed && !pthread_create(&thread, NULL, read_robust_head, &head)) pthread_join(thread, &result);
    int missing = syscall(SYS_get_robust_list, NO_SUCH_TID, &head, &size) == -1 && errno == ESRCH;
    report("get-robust-list", listed && result && missing, "get_robust_list");
}

// ---- Terminal job control ----------------------------------------------------------------------

// In a new session on the pseudo-terminal's replica `name`, as its controlling terminal: the
// foreground group moves to another group and back, which only the session's groups may be, and a
// background read fails. Tells the parent (`to`) the other group while it is the foreground one,
// and waits for its word (`from`) to go on. Exits with 0 when every check held.
static _Noreturn void terminal_session(const char *name, int to, int from) {
    int ok = setsid() == getpid();
    int replica = open(name, O_RDWR | O_NOCTTY);
    ok = ok && replica >= 0 && !ioctl(replica, TIOCSCTTY, 0);
    ok = ok && tcgetpgrp(replica) == getpid() && tcgetsid(replica) == getpid();
    pid_t other = fork();
    if (other == 0) {
        setpgid(0, 0);
        for (;;) pause();
    }
    setpgid(other, other);
    ok = ok && other > 0 && !tcsetpgrp(replica, other) && tcgetpgrp(replica) == other;
    int32_t group = (int32_t)other;
    char go;
    ok = ok && write(to, &group, sizeof(group)) == sizeof(group) && read(from, &go, 1) == 1;
    // In the background now: a read with SIGTTIN ignored fails; a change with SIGTTOU blocked is
    // allowed, to a group of the session only.
    signal(SIGTTIN, SIG_IGN);
    char byte;
    ok = ok && read(replica, &byte, 1) == -1 && errno == EIO;
    sigset_t ttou;
    sigemptyset(&ttou);
    sigaddset(&ttou, SIGTTOU);
    sigprocmask(SIG_BLOCK, &ttou, NULL);
    ok = ok && tcsetpgrp(replica, NO_SUCH_TID) == -1 && errno == ESRCH;
    ok = ok && !tcsetpgrp(replica, getpid()) && tcgetpgrp(replica) == getpid();
    kill(other, SIGKILL);
    waitpid(other, NULL, 0);
    _exit(ok ? 0 : 1);
}

static void check_terminal(void) {
    int controller = posix_openpt(O_RDWR | O_NOCTTY);
    const char *name = controller >= 0 && !grantpt(controller) && !unlockpt(controller) ? ptsname(controller) : NULL;
    if (!name) {
        printf("skip terminal-job-control: no pseudo-terminals (errno %d)\n", errno);
        if (controller >= 0) close(controller);
        return;
    }
    int up[2], down[2];
    if (pipe(up) || pipe(down)) {
        report("terminal-job-control", 0, "pipe");
        return;
    }
    pid_t pid = fork();
    if (pid == 0) terminal_session(name, up[1], down[0]);
    // From the master: the replica's foreground group, as the session's own ids give it.
    int32_t group = 0;
    int seen = read(up[0], &group, sizeof(group)) == sizeof(group) && tcgetpgrp(controller) == group;
    pid_t session = seen ? tcgetsid(controller) : -1;
    int status = write(down[1], "g", 1) == 1 ? exit_status(pid) : -1;
    report("terminal-job-control", seen && session == pid && status == 0, "tcsetpgrp, tcgetpgrp or a background read");
    close(up[0]), close(up[1]), close(down[0]), close(down[1]);
    close(controller);
}

// Go's forkExec (os/exec, its TestConcurrentExec): threads vfork and execve at once, each waiting
// for the end of an O_CLOEXEC pipe that the exec closes. A child that execs and stays ("smoke
// pause") must not keep another thread's pipe open. Returns how many pipes stayed open.
enum { VFORK_EXEC_ROUNDS = 20, VFORK_EXEC_THREADS = 8 };

static void *vfork_exec_rounds(void *argument) {
    int stays = (int)(intptr_t)argument;
    pid_t children[VFORK_EXEC_ROUNDS];
    intptr_t open_pipes = 0;
    for (int round = 0; round < VFORK_EXEC_ROUNDS; ++round) {
        children[round] = -1;
        int status[2];
        if (pipe2(status, O_CLOEXEC)) return (void *)(intptr_t)VFORK_EXEC_ROUNDS;
        char *pause_argv[] = {"smoke", "pause", NULL};
        char *exit_argv[] = {"smoke", "exit", "0", NULL};
        pid_t pid = vfork();
        if (pid == 0) {
            execve("/proc/self/exe", stays ? pause_argv : exit_argv, environ);
            _exit(127);
        }
        close(status[1]);
        struct pollfd end = {.fd = status[0], .events = POLLIN};
        char byte;
        if (poll(&end, 1, 2000) != 1 || read(status[0], &byte, 1) != 0) ++open_pipes;
        close(status[0]);
        children[round] = pid;
        if (!stays && pid > 0) waitpid(pid, NULL, 0);
    }
    for (int round = 0; stays && round < VFORK_EXEC_ROUNDS; ++round) {
        if (children[round] <= 0) continue;
        kill(children[round], SIGKILL);
        waitpid(children[round], NULL, 0);
    }
    return (void *)open_pipes;
}

static void check_concurrent_vfork_exec(void) {
    pthread_t threads[VFORK_EXEC_THREADS];
    int started = 0;
    for (; started < VFORK_EXEC_THREADS; ++started)
        if (pthread_create(&threads[started], NULL, vfork_exec_rounds, (void *)(intptr_t)(started & 1))) break;
    intptr_t open_pipes = 0;
    for (int i = 0; i < started; ++i) {
        void *result;
        pthread_join(threads[i], &result);
        open_pipes += (intptr_t)result;
    }
    report("vfork-exec-cloexec", started == VFORK_EXEC_THREADS && open_pipes == 0,
           "a child kept another thread's close-on-exec pipe open");
}

// A thread forks while another's vfork child runs: the fork's child has neither that thread nor
// its vfork child, and lets go of what the worker kept for the child (check K: tests/leak/run.sh
// finds the record and its parent's saved state otherwise). The vfork child waits, sharing the
// parent's memory, until the fork's child is gone.
static volatile int vfork_waiting, vfork_release;

static void *vfork_and_wait(void *argument) {
    (void)argument;
    pid_t pid = vfork();
    if (pid == 0) {
        vfork_waiting = 1;
        for (int waited = 0; !vfork_release && waited < 500; ++waited) {
            struct timespec tick = {0, 10 * 1000 * 1000};
            nanosleep(&tick, NULL);
        }
        _exit(vfork_release ? 6 : 1);
    }
    return (void *)(intptr_t)exit_status(pid);
}

static void check_fork_beside_vfork(void) {
    vfork_waiting = vfork_release = 0;
    pthread_t thread;
    int started = !pthread_create(&thread, NULL, vfork_and_wait, NULL);
    for (int waited = 0; started && !vfork_waiting && waited < 500; ++waited) sleep_ms(10);
    pid_t pid = started && vfork_waiting ? fork() : -1;
    if (pid == 0) _exit(vfork_waiting ? 5 : 1);
    int forked = exit_status(pid);
    vfork_release = 1;
    void *vforked = NULL;
    if (started) pthread_join(thread, &vforked);
    report("fork-beside-vfork", forked == 5 && (intptr_t)vforked == 6,
           "a fork while another thread's vfork child runs");
}

// A fork copies every private page, also one the guest may not read (PROT_NONE): the child sees what
// was there once it makes the page readable. (The Windows worker's fork left such regions out.)
static void check_fork_prot_none(void) {
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    unsigned char *hidden = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (hidden == MAP_FAILED) {
        report("fork-prot-none", 0, "mmap");
        return;
    }
    hidden[0] = 0x5a;
    hidden[page + 7] = 0xa5;
    mprotect(hidden, 2 * page, PROT_NONE);
    pid_t pid = fork();
    if (pid == 0) _exit(!mprotect(hidden, 2 * page, PROT_READ) && hidden[0] == 0x5a && hidden[page + 7] == 0xa5 &&
                                !hidden[1] ? 5 : 1);
    report("fork-prot-none", exit_status(pid) == 5, "a fork child's PROT_NONE page did not hold its parent's bytes");
    munmap(hidden, 2 * page);
}

// A thread asleep in epoll_wait on a pipe's write end while another starts children: they must
// not keep the write end open once the parent closes its own, or the reader sees no EOF. (The
// vmia worker's sleeping wait held the end's description, which the host fork copied.)
static int sleeping_epoll;

static void *epoll_sleeper(void *argument) {
    (void)argument;
    struct epoll_event event;
    return (void *)(intptr_t)epoll_wait(sleeping_epoll, &event, 1, 1500);
}

static void check_epoll_sleep_fork(void) {
    int ends[2];
    int ok = 0;
    sleeping_epoll = epoll_create1(EPOLL_CLOEXEC);
    if (sleeping_epoll >= 0 && !pipe2(ends, O_CLOEXEC)) {
        // A write end never becomes readable: the wait sleeps with it.
        struct epoll_event event = {.events = EPOLLIN, .data.fd = ends[1]};
        epoll_ctl(sleeping_epoll, EPOLL_CTL_ADD, ends[1], &event);
        pthread_t sleeper;
        int started = !pthread_create(&sleeper, NULL, epoll_sleeper, NULL);
        usleep(200000);
        char *pause_argv[] = {"smoke", "pause", NULL};
        pid_t exec_child = vfork();
        if (exec_child == 0) {
            execve("/proc/self/exe", pause_argv, environ);
            _exit(127);
        }
        pid_t fork_child = fork();
        if (fork_child == 0) {
            close(ends[1]);
            pause();
            _exit(0);
        }
        epoll_ctl(sleeping_epoll, EPOLL_CTL_DEL, ends[1], NULL);
        close(ends[1]);
        if (started) pthread_join(sleeper, NULL);
        struct pollfd end = {.fd = ends[0], .events = POLLIN};
        char byte;
        ok = started && exec_child > 0 && fork_child > 0 && poll(&end, 1, 2000) == 1 && read(ends[0], &byte, 1) == 0;
        close(ends[0]);
        for (int i = 0; i < 2; ++i) {
            pid_t child = i ? fork_child : exec_child;
            if (child <= 0) continue;
            kill(child, SIGKILL);
            waitpid(child, NULL, 0);
        }
    }
    if (sleeping_epoll >= 0) close(sleeping_epoll);
    report("epoll-sleep-fork", ok, "a child kept a pipe end that a sleeping epoll_wait watched");
}

static void check_processes(void) {
    int ends[2];
    char text[8] = {0};
    if (pipe(ends)) ends[0] = ends[1] = -1;
    pid_t pid = fork();
    if (pid == 0) {
        _exit(write(ends[1], "fork", 4) == 4 ? 7 : 1);
    }
    int status = exit_status(pid);
    report("fork", status == 7 && read(ends[0], text, sizeof(text) - 1) == 4 && !strcmp(text, "fork"), "fork child");
    close(ends[0]);
    close(ends[1]);

    // Process groups and sessions, in children that start in their parent's: a group of its
    // own; a session of its own, after which it may not change its group.
    pid = fork();
    if (pid == 0) _exit(setpgid(0, 0) == 0 && getpgid(0) == getpid() && getpgrp() == getpid() && getsid(0) > 0 ? 0 : 1);
    report("setpgid", exit_status(pid) == 0, "a child's own process group");
    pid = fork();
    if (pid == 0) {
        int led = setsid() == getpid() && getsid(0) == getpid() && getpgid(0) == getpid();
        _exit(led && setpgid(0, 0) == -1 && errno == EPERM ? 0 : 1);
    }
    report("setsid", exit_status(pid) == 0, "a child's own session");

    struct pollfd watched[1];
    if (pipe(ends)) ends[0] = ends[1] = -1;
    watched[0] = (struct pollfd){.fd = ends[0], .events = POLLIN};
    int idle = poll(watched, 1, 10);
    int written = write(ends[1], "x", 1) == 1;
    int ready = poll(watched, 1, 1000);
    report("poll", idle == 0 && written && ready == 1 && (watched[0].revents & POLLIN), "pipe readiness");
    close(ends[0]);
    close(ends[1]);

    // A vfork child shares memory with its waiting parent until it exits or calls execve.
    volatile int shared = 0;
    pid = vfork();
    if (pid == 0) {
        shared = 5;
        _exit(4);
    }
    status = exit_status(pid);
    report("vfork", status == 4 && shared == 5, "the parent does not see the child's write");

    // execve of this program again, through the magic link /proc/self/exe.
    char *child[] = {"smoke", "child", "exec", NULL};
    pid = fork();
    if (pid == 0) {
        execve("/proc/self/exe", child, environ);
        _exit(1);
    }
    report("execve", exit_status(pid) == 3, "the program did not run again");

    int spawned = posix_spawn(&pid, "/proc/self/exe", NULL, NULL, child, environ);
    report("posix-spawn", !spawned && exit_status(pid) == 3, "posix_spawn");
    char *missing[] = {"missing", NULL};
    spawned = posix_spawn(&pid, "/does/not/exist", NULL, NULL, missing, environ);
    if (!spawned) exit_status(pid);
    report("posix-spawn-missing", spawned == ENOENT, "posix_spawn did not report ENOENT");
    check_concurrent_vfork_exec();
    check_fork_beside_vfork();
    check_fork_prot_none();
    check_epoll_sleep_fork();

    // sigqueue names its sender by the pid the receiver knows it by. (SIGUSR2 is ignored here.)
    // The child says when it waits, so that the signal does not race its start.
    sigset_t usr1, previous;
    sigemptyset(&usr1);
    sigaddset(&usr1, SIGUSR1);
    sigprocmask(SIG_BLOCK, &usr1, &previous);
    int started[2];
    if (pipe(started)) started[0] = started[1] = -1;
    pid = fork();
    if (pid == 0) {
        siginfo_t info;
        int taken = write(started[1], "w", 1) == 1 && sigwaitinfo(&usr1, &info) == SIGUSR1;
        _exit(taken && info.si_code == SI_QUEUE && info.si_pid == getppid() && info.si_value.sival_int == 42 ? 0 : 1);
    }
    char started_byte;
    int queued = pid > 0 && read(started[0], &started_byte, 1) == 1 &&
                 !sigqueue(pid, SIGUSR1, (union sigval){.sival_int = 42});
    report("sigqueue-sender", queued && exit_status(pid) == 0, "si_pid of sigqueue");
    close(started[0]);
    close(started[1]);
    sigprocmask(SIG_SETMASK, &previous, NULL);
}

// ---- Other processes in /proc --------------------------------------------------------------------

// The bytes of the file at `path`, NULs included; -1 when it does not open or read.
static ssize_t read_all(const char *path, char *buffer, size_t size) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t total = 0, length = 0;
    while (total < (ssize_t)size && (length = read(fd, buffer + total, size - total)) > 0) total += length;
    close(fd);
    return length < 0 ? -1 : total;
}

typedef struct {
    int pid, ppid, pgrp, session;
    char state, comm[32];
} ProcStat;

// /proc/`pid`[/task/`tid`]/stat's leading fields; 0 when it does not read.
static int proc_stat(pid_t pid, pid_t tid, ProcStat *stat) {
    char path[64], text[1024];
    if (tid) snprintf(path, sizeof(path), "/proc/%d/task/%d/stat", pid, tid);
    else snprintf(path, sizeof(path), "/proc/%d/stat", pid);
    ssize_t length = read_all(path, text, sizeof(text) - 1);
    if (length <= 0) return 0;
    text[length] = 0;
    char *open = strchr(text, '('), *close = strrchr(text, ')');
    if (!open || !close || close - open - 1 >= (long)sizeof(stat->comm)) return 0;
    memcpy(stat->comm, open + 1, close - open - 1);
    stat->comm[close - open - 1] = 0;
    stat->pid = atoi(text);
    return sscanf(close + 1, " %c %d %d %d", &stat->state, &stat->ppid, &stat->pgrp, &stat->session) == 4;
}

// Waits a while for /proc/`pid`/stat to show `state`.
static int proc_state_becomes(pid_t pid, char state) {
    ProcStat stat;
    for (int tries = 0; tries < 200; ++tries) {
        if (proc_stat(pid, 0, &stat) && stat.state == state) return 1;
        struct timespec nap = {0, 10 * 1000000L};
        nanosleep(&nap, NULL);
    }
    return 0;
}

static void *block_on(void *fd) {
    char byte;
    return (void *)(intptr_t)read(*(int *)fd, &byte, 1);
}

static void check_proc_processes(void) {
    char own_comm[32] = {0}, own_exe[PATH_MAX] = {0}, path[64], text[256];
    snprintf(own_comm, sizeof(own_comm), "%s", contents("/proc/self/comm"));
    own_comm[strcspn(own_comm, "\n")] = 0;
    report("proc-own-exe", readlink("/proc/self/exe", own_exe, sizeof(own_exe) - 1) > 0, "/proc/self/exe");

    // A child blocked reading a pipe: its own entry in the listing, sleeping, with this process
    // as its parent and its group and session.
    int ends[2];
    if (pipe(ends)) ends[0] = ends[1] = -1;
    pid_t pid = fork();
    if (pid == 0) {
        char byte;
        _exit(read(ends[0], &byte, 1) == 1 ? 0 : 1);
    }
    snprintf(path, sizeof(path), "%d", pid);
    report("proc-list-child", lists("/proc", path) == 1, "/proc does not list the child");
    ProcStat stat = {0};
    report("proc-child-sleeping", proc_state_becomes(pid, 'S'), "the child's state is not S");
    report("proc-child-stat", proc_stat(pid, 0, &stat) && stat.pid == pid && stat.ppid == getpid() &&
                              stat.pgrp == getpgrp() && stat.session == getsid(0) && !strcmp(stat.comm, own_comm),
           "the child's pid, parent, group, session or name");
    snprintf(path, sizeof(path), "/proc/%d/status", pid);
    ssize_t length = read_all(path, text, sizeof(text) - 1);
    if (length < 0) length = 0;
    text[length] = 0;
    char expected[64];
    snprintf(expected, sizeof(expected), "\nPPid:\t%d\n", getpid());
    report("proc-child-status", strstr(text, expected) != NULL, "the child's status has no PPid line");
    kill(pid, SIGSTOP);
    report("proc-child-stopped", proc_state_becomes(pid, 'T'), "a stopped child's state is not T");
    kill(pid, SIGCONT);
    report("proc-child-continued", proc_state_becomes(pid, 'S'), "a continued child's state is not S");
    int written = write(ends[1], "x", 1) == 1;
    report("proc-child-exit", written && exit_status(pid) == 0, "the child did not read its byte");
    close(ends[0]);
    close(ends[1]);

    // A child that runs this program again: the program it runs now.
    pid = fork();
    if (pid == 0) {
        char *pause_argv[] = {"smoke", "pause", NULL};
        execve("/proc/self/exe", pause_argv, environ);
        _exit(1);
    }
    snprintf(path, sizeof(path), "/proc/%d/cmdline", pid);
    int shown = 0;
    for (int tries = 0; tries < 200 && !shown; ++tries) {
        shown = read_all(path, text, sizeof(text)) == 12 && !memcmp(text, "smoke\0pause\0", 12);
        if (!shown) nanosleep(&(struct timespec){0, 10 * 1000000L}, NULL);
    }
    report("proc-child-cmdline", shown, "the child's command line");
    // Its name is the last part of the path execve was given; its program, the file that runs.
    snprintf(path, sizeof(path), "/proc/%d/comm", pid);
    report("proc-child-comm", !strcmp(contents(path), "exe\n"), "the child's name");
    char exe[PATH_MAX] = {0};
    snprintf(path, sizeof(path), "/proc/%d/exe", pid);
    report("proc-child-exe", readlink(path, exe, sizeof(exe) - 1) > 0 && !strcmp(exe, own_exe),
           "the child's program");
    kill(pid, SIGTERM);
    report("proc-child-term", exit_status(pid) == 128 + SIGTERM, "the child did not end on SIGTERM");

    // A zombie: state Z, no command line; gone once reaped.
    pid = fork();
    if (pid == 0) _exit(5);
    siginfo_t info;
    int waited = waitid(P_PID, pid, &info, WEXITED | WNOWAIT) == 0;
    report("proc-zombie", waited && proc_stat(pid, 0, &stat) && stat.state == 'Z' && stat.ppid == getpid(),
           "a zombie's state is not Z");
    snprintf(path, sizeof(path), "/proc/%d/cmdline", pid);
    report("proc-zombie-cmdline", read_all(path, text, sizeof(text)) == 0, "a zombie's command line is not empty");
    // A signal to a zombie succeeds and does nothing, as it does to a child that is still ending
    // (LTP sigwait01, gVisor ExitTest.SigkillZombieGroup).
    report("proc-zombie-kill", !kill(pid, SIGKILL) && !kill(pid, 0),
           "a signal to a zombie failed");
    int ending = 1;
    for (int round = 0; round < 50 && ending; ++round) {
        int gone[2];
        if (pipe(gone)) break;
        pid_t child = fork();
        if (child == 0) _exit(0);
        close(gone[1]);
        char byte;
        // Its end of the pipe closes as it ends: the signal comes somewhere in its ending.
        ending = child > 0 && read(gone[0], &byte, 1) == 0 && !kill(child, SIGKILL) &&
                 waitpid(child, NULL, 0) == child;
        close(gone[0]);
    }
    report("proc-ending-kill", ending, "a signal to a child that is ending failed");
    exit_status(pid);
    snprintf(path, sizeof(path), "/proc/%d/stat", pid);
    errno = 0;
    report("proc-reaped", open(path, O_RDONLY) == -1 && errno == ENOENT, "a reaped child's entry remains");

    // This process's threads: each under task/, with the process's count in status.
    if (pipe(ends)) ends[0] = ends[1] = -1;
    pthread_t thread;
    int created = !pthread_create(&thread, NULL, block_on, &ends[0]);
    int listed = 0, counted = 0;
    for (int tries = 0; created && tries < 200 && !(listed && counted); ++tries) {
        DIR *directory = opendir("/proc/self/task");
        int threads = 0;
        listed = 0;
        for (struct dirent *entry; directory && (entry = readdir(directory));) {
            if (entry->d_name[0] == '.') continue;
            ++threads;
            int tid = atoi(entry->d_name);
            listed |= tid != getpid() && proc_stat(getpid(), tid, &stat) && stat.pid == tid;
        }
        if (directory) closedir(directory);
        char status[2048];
        length = read_all("/proc/self/status", status, sizeof(status) - 1);
        status[length > 0 ? length : 0] = 0;
        counted = threads == 2 && strstr(status, "\nThreads:\t2\n") != NULL;
        if (!(listed && counted)) nanosleep(&(struct timespec){0, 10 * 1000000L}, NULL);
    }
    report("proc-task-list", listed, "/proc/self/task does not list the thread");
    report("proc-task-count", counted, "status does not count two threads");
    if (created) {
        written = write(ends[1], "x", 1) == 1;
        pthread_join(thread, NULL);
    }
    close(ends[0]);
    close(ends[1]);
}

// ---- Readiness and locks -------------------------------------------------------------------------

// Writes one byte to a descriptor after a while, from another thread.
static void *write_later(void *fd) {
    struct timespec time = {0, 30 * 1000000L};
    nanosleep(&time, NULL);
    uint64_t one = 1; // eight bytes, for an eventfd
    return (void *)(intptr_t)write(*(int *)fd, &one, sizeof(one));
}

static int64_t cpu_time_ns(void) {
    struct timespec time;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &time);
    return time.tv_sec * 1000000000LL + time.tv_nsec;
}

// Edge-triggered epoll on a TCP connection, as Go's and nginx's event loops use it: a writable
// socket reports EPOLLOUT once, then an idle wait sleeps (it does not spin on the readiness that
// was reported); data reports EPOLLIN; once drained to EAGAIN, data from another thread is a new
// edge, also while the socket stayed writable throughout.
static void check_edge_triggered_tcp(void) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t length = sizeof(address);
    int bound = bind(listener, (struct sockaddr *)&address, sizeof(address)) == 0 && listen(listener, 1) == 0 &&
                getsockname(listener, (struct sockaddr *)&address, &length) == 0;
    int client = socket(AF_INET, SOCK_STREAM, 0);
    int connected = bound && connect(client, (struct sockaddr *)&address, sizeof(address)) == 0;
    int server = connected ? accept(listener, NULL, NULL) : -1;
    fcntl(server, F_SETFL, O_NONBLOCK);
    int epoll = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event event = {.events = EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET, .data.u64 = 9}, got[2];
    int added = server >= 0 && epoll_ctl(epoll, EPOLL_CTL_ADD, server, &event) == 0;
    int writable = epoll_wait(epoll, got, 2, 0) == 1 && got[0].events == EPOLLOUT;
    int64_t cpu = cpu_time_ns();
    int idle = epoll_wait(epoll, got, 2, 200) == 0;
    cpu = cpu_time_ns() - cpu;
    int readable = write(client, "x", 1) == 1 && epoll_wait(epoll, got, 2, 2000) == 1 &&
                   (got[0].events & EPOLLIN);
    char bytes[8];
    errno = 0;
    int drained = read(server, bytes, sizeof(bytes)) == 1 && read(server, bytes, sizeof(bytes)) == -1 &&
                  errno == EAGAIN;
    pthread_t thread;
    pthread_create(&thread, NULL, write_later, &client);
    int woken = epoll_wait(epoll, got, 2, 2000) == 1 && (got[0].events & EPOLLIN);
    pthread_join(thread, NULL);
    // Drained and readable again between two waits: no wait saw it not ready, the EAGAIN did.
    errno = 0;
    int again = read(server, bytes, sizeof(bytes)) >= 1 && read(server, bytes, sizeof(bytes)) == -1 &&
                errno == EAGAIN && write(client, "z", 1) == 1 && epoll_wait(epoll, got, 2, 2000) == 1 &&
                (got[0].events & EPOLLIN);
    report("epoll-edge-tcp", added && writable && idle && readable && drained && woken && again,
           "edge-triggered epoll on a TCP connection");
    report("epoll-edge-idle", cpu < 100 * 1000000LL, "an idle edge-triggered wait used the CPU");
    close(epoll);
    close(server);
    close(client);
    close(listener);
}

// splice either moves the bytes or says EINVAL, Linux's answer for descriptors it cannot splice,
// on which callers copy by read and write (Go's io.Copy between sockets). ENOSYS is neither.
static void check_splice_answer(void) {
    int pipe_ends[2], sockets[2];
    int ok = 0;
    if (!pipe(pipe_ends) && !socketpair(AF_UNIX, SOCK_STREAM, 0, sockets)) {
        int bad = splice(-1, NULL, sockets[0], NULL, 1, 0) == -1 && errno == EBADF;
        ssize_t moved = write(pipe_ends[1], "s", 1) == 1 ? splice(pipe_ends[0], NULL, sockets[0], NULL, 1, 0) : -2;
        int answered = moved == 1 || (moved == -1 && errno == EINVAL);
        char byte = 0;
        int copied = moved == 1 ? read(sockets[1], &byte, 1) == 1 && byte == 's'
                                : read(pipe_ends[0], &byte, 1) == 1 && byte == 's';
        ok = bad && answered && copied;
        close(pipe_ends[0]);
        close(pipe_ends[1]);
        close(sockets[0]);
        close(sockets[1]);
    }
    report("splice-answer", ok, "splice neither moved the bytes nor said EINVAL");
}

// The epoll_ctl flags Linux takes besides IN, OUT, RDHUP, ET and ONESHOT: EPOLLPRI, EPOLLWAKEUP
// and EPOLLEXCLUSIVE (nginx's workers on their listening sockets), which only ADD takes.
static void check_epoll_flags(void) {
    int ends[2];
    if (pipe(ends)) ends[0] = ends[1] = -1;
    int epoll = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event event = {.events = EPOLLIN | EPOLLEXCLUSIVE, .data.u64 = 3}, got;
    int exclusive = epoll_ctl(epoll, EPOLL_CTL_ADD, ends[0], &event) == 0;
    int no_mod = epoll_ctl(epoll, EPOLL_CTL_MOD, ends[0], &event) == -1 && errno == EINVAL;
    int woken = write(ends[1], "x", 1) == 1 && epoll_wait(epoll, &got, 1, 1000) == 1 && got.data.u64 == 3 &&
                (got.events & EPOLLIN);
    int no_change = epoll_ctl(epoll, EPOLL_CTL_MOD, ends[0], &(struct epoll_event){.events = EPOLLIN}) == -1 &&
                    errno == EINVAL;
    event.events = EPOLLIN | EPOLLPRI | EPOLLWAKEUP;
    int other = epoll_ctl(epoll, EPOLL_CTL_ADD, ends[1], &event) == 0 &&
                epoll_ctl(epoll, EPOLL_CTL_MOD, ends[1], &(struct epoll_event){.events = EPOLLOUT}) == 0;
    report("epoll-flags", exclusive && no_mod && woken && no_change && other,
           "EPOLLEXCLUSIVE, EPOLLPRI or EPOLLWAKEUP");
    close(epoll);
    close(ends[0]);
    close(ends[1]);
}

static void check_events(void) {
    int ends[2];
    if (pipe(ends)) ends[0] = ends[1] = -1;
    // select through the C library and through the system call itself (x86-64's select, 23).
    fd_set readable;
    FD_ZERO(&readable);
    FD_SET(ends[0], &readable);
    struct timeval wait = {0, 10000};
    int idle = select(ends[0] + 1, &readable, NULL, NULL, &wait);
    int written = write(ends[1], "x", 1) == 1;
    FD_ZERO(&readable);
    FD_SET(ends[0], &readable);
    fd_set writable;
    FD_ZERO(&writable);
    FD_SET(ends[1], &writable);
    wait = (struct timeval){1, 0};
    long ready = syscall(SYS_select, ends[1] + 1, &readable, &writable, NULL, &wait);
    report("select", idle == 0 && written && ready == 2 && FD_ISSET(ends[0], &readable) && FD_ISSET(ends[1], &writable) &&
                     wait.tv_sec <= 1, "pipe readiness through select");
    char byte;
    if (read(ends[0], &byte, 1) != 1) report("select-read", 0, "the byte select saw");

    // epoll: an idle pipe has no event, a byte written from another thread wakes a blocked wait.
    int epoll = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event event = {.events = EPOLLIN, .data.u64 = 77}, got[2];
    int added = epoll >= 0 && epoll_ctl(epoll, EPOLL_CTL_ADD, ends[0], &event) == 0;
    int none = epoll_wait(epoll, got, 2, 0) == 0;
    pthread_t thread;
    pthread_create(&thread, NULL, write_later, &ends[1]);
    int woken = epoll_wait(epoll, got, 2, 2000) == 1 && got[0].data.u64 == 77 && (got[0].events & EPOLLIN);
    pthread_join(thread, NULL);
    char drained[8];
    ssize_t taken = read(ends[0], drained, sizeof(drained));
    errno = 0;
    int deleted = epoll_ctl(epoll, EPOLL_CTL_DEL, ends[0], NULL) == 0 &&
                  epoll_ctl(epoll, EPOLL_CTL_DEL, ends[0], NULL) == -1 && errno == ENOENT;
    report("epoll", added && none && woken && taken == 8 && deleted, "epoll on a pipe");

    // eventfd: writes add up, a read takes the sum, a nonblocking read of zero fails; it wakes
    // poll and epoll waits like any other descriptor.
    int counter = eventfd(0, EFD_CLOEXEC);
    uint64_t value = 0, three = 3, four = 4;
    int summed = counter >= 0 && write(counter, &three, 8) == 8 && write(counter, &four, 8) == 8 &&
                 read(counter, &value, 8) == 8 && value == 7;
    int nonblocking = eventfd(0, EFD_NONBLOCK);
    errno = 0;
    int empty = nonblocking >= 0 && read(nonblocking, &value, 8) == -1 && errno == EAGAIN;
    report("eventfd", summed && empty, "eventfd counting");
    struct pollfd watched[2] = {{.fd = ends[0], .events = POLLIN}, {.fd = counter, .events = POLLIN}};
    pthread_create(&thread, NULL, write_later, &counter);
    int polled = poll(watched, 2, 2000) == 1 && watched[1].revents == POLLIN && !watched[0].revents;
    pthread_join(thread, NULL);
    event = (struct epoll_event){.events = EPOLLIN, .data.u64 = 5};
    int watched_counter = epoll_ctl(epoll, EPOLL_CTL_ADD, counter, &event) == 0 && epoll_wait(epoll, got, 2, 0) == 1 &&
                          got[0].data.u64 == 5 && read(counter, &value, 8) == 8 && value == 1 &&
                          epoll_wait(epoll, got, 2, 0) == 0;
    report("eventfd-wait", polled && watched_counter, "poll and epoll on an eventfd");
    check_edge_triggered_tcp();
    check_epoll_flags();
    check_splice_answer();
    close(counter);
    close(nonblocking);
    close(epoll);
    close(ends[0]);
    close(ends[1]);
}

// What a forked child reports by its exit status: 0 for yes, 1 for no.
static int in_child(int (*question)(const char *path), const char *path) {
    pid_t pid = fork();
    if (pid == 0) _exit(question(path) ? 0 : 1);
    return exit_status(pid) == 0;
}

static int flock_refused(const char *path) {
    int fd = open(path, O_RDONLY);
    return fd >= 0 && flock(fd, LOCK_SH | LOCK_NB) == -1 && errno == EWOULDBLOCK;
}

static int flock_granted(const char *path) {
    int fd = open(path, O_RDONLY);
    return fd >= 0 && flock(fd, LOCK_SH | LOCK_NB) == 0;
}

// The parent's write lock on bytes 0..9, as F_GETLK and F_SETLK see it from another process.
static int record_lock_seen(const char *path) {
    int fd = open(path, O_RDWR);
    struct flock lock = {.l_type = F_RDLCK, .l_whence = SEEK_SET, .l_start = 5, .l_len = 1};
    int reported = fd >= 0 && fcntl(fd, F_GETLK, &lock) == 0 && lock.l_type == F_WRLCK && lock.l_start == 0 &&
                   lock.l_len == 10 && lock.l_pid == getppid();
    struct flock beyond = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 10, .l_len = 5};
    struct flock inside = {.l_type = F_RDLCK, .l_whence = SEEK_SET, .l_start = 9, .l_len = 1};
    errno = 0;
    return reported && fcntl(fd, F_SETLK, &beyond) == 0 && fcntl(fd, F_SETLK, &inside) == -1 &&
           (errno == EAGAIN || errno == EACCES);
}

static int lock_taken_fd; // where hold_lock_briefly says it has the lock, and that it lets go

// Takes a write lock on the whole file, says so, and holds it a while before the child exits,
// which releases it.
static int hold_lock_briefly(const char *path) {
    int fd = open(path, O_RDWR);
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    if (fd < 0 || fcntl(fd, F_SETLK, &lock) || write(lock_taken_fd, "l", 1) != 1) return 0;
    struct timespec time = {0, 50 * 1000000L};
    nanosleep(&time, NULL);
    // Said before the lock goes, with the process: a lock granted before this byte was granted
    // while this process held it.
    return write(lock_taken_fd, "u", 1) == 1;
}

// Locks hold between processes, so the file they are on is one that every process of the test
// opens: it is below SMOKE_SHARED_DIR when that is set, else below /tmp. A runtime whose /tmp is
// not one file system for all of its processes (the Windows worker's is a tmpfs of each process)
// runs the test with a shared directory there.
static void check_locks(void) {
    const char *shared = getenv("SMOKE_SHARED_DIR");
    char base[PATH_MAX], path[PATH_MAX + 8];
    snprintf(base, sizeof(base), "%s/smoke-lock.XXXXXX", shared && *shared ? shared : "/tmp");
    if (!mkdtemp(base)) {
        report("lock-directory", 0, "mkdtemp below the shared directory");
        return;
    }
    snprintf(path, sizeof(path), "%s/file", base);
    int fd = open(path, O_RDWR | O_CREAT, 0600);
    report("truncate", fd >= 0 && write(fd, "hello world", 11) == 11 && truncate(path, 3) == 0 &&
                       lseek(fd, 0, SEEK_END) == 3 && syscall(SYS_truncate, path, 7L) == 0 &&
                       lseek(fd, 0, SEEK_END) == 7, "truncate by path");
    errno = 0;
    report("truncate-directory", truncate(base, 0) == -1 && errno == EISDIR, "expected EISDIR");

    // flock: between open file descriptions of this process, and of another process.
    int other = open(path, O_RDONLY);
    int held = flock(fd, LOCK_EX) == 0;
    errno = 0;
    int refused_here = flock(other, LOCK_SH | LOCK_NB) == -1 && errno == EWOULDBLOCK;
    int copy = dup(fd);
    int dup_shares = flock(copy, LOCK_EX | LOCK_NB) == 0; // the same description already holds it
    close(copy);
    report("flock", held && refused_here && dup_shares, "flock between open files");
    int refused_there = in_child(flock_refused, path);
    flock(fd, LOCK_UN);
    report("flock-fork", refused_there && in_child(flock_granted, path) && flock(other, LOCK_SH | LOCK_NB) == 0,
           "flock across processes");
    flock(other, LOCK_UN);

    // fcntl record locks: another process sees them with F_GETLK and is refused by F_SETLK.
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 10};
    int locked = fcntl(fd, F_SETLK, &lock) == 0;
    report("fcntl-getlk", locked && in_child(record_lock_seen, path), "a record lock seen from another process");
    lock.l_type = F_UNLCK;
    fcntl(fd, F_SETLK, &lock);

    // Open file description locks conflict within one process; F_OFD_GETLK reports pid -1.
    struct flock ofd = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 2, .l_len = 2};
    int placed = fcntl(fd, F_OFD_SETLK, &ofd) == 0;
    struct flock probe = {.l_type = F_RDLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 0};
    int seen = fcntl(other, F_OFD_GETLK, &probe) == 0 && probe.l_type == F_WRLCK && probe.l_start == 2 &&
               probe.l_len == 2 && probe.l_pid == -1;
    errno = 0;
    probe = (struct flock){.l_type = F_RDLCK, .l_whence = SEEK_SET, .l_start = 3, .l_len = 1};
    int refused = fcntl(other, F_OFD_SETLK, &probe) == -1 && errno == EAGAIN;
    report("fcntl-ofd", placed && seen && refused, "open file description locks");
    close(fd); // releases the OFD lock: the description is gone
    report("fcntl-ofd-close", fcntl(other, F_OFD_SETLK, &probe) == 0, "the lock outlived its description");
    probe.l_type = F_UNLCK;
    fcntl(other, F_OFD_SETLK, &probe);

    // F_SETLKW waits for another process's lock to go.
    int ends[2];
    if (pipe(ends)) ends[0] = ends[1] = -1;
    lock_taken_fd = ends[1];
    pid_t pid = fork();
    if (pid == 0) _exit(hold_lock_briefly(path) ? 0 : 1);
    // Only the child writes: a child that ends without the lock ends the read with nothing.
    close(ends[1]);
    char byte = 0;
    int signalled = read(ends[0], &byte, 1) == 1;
    int rw = open(path, O_RDWR);
    struct flock wanted = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    int waited = fcntl(rw, F_SETLKW, &wanted) == 0;
    // Granted only once the child let go of it: its last byte is in the pipe already. Whether the
    // call had to wait for that is the scheduler's; that it was not granted before is the lock's.
    struct pollfd after = {.fd = ends[0], .events = POLLIN};
    waited = waited && poll(&after, 1, 0) == 1 && read(ends[0], &byte, 1) == 1 && byte == 'u';
    // The child is waited for whatever the rest says: one left unreaped is a later check's child.
    int child_ok = exit_status(pid) == 0;
    report("fcntl-setlkw", signalled && waited && child_ok, "F_SETLKW took the lock before its holder let go");
    close(rw);
    close(ends[0]);
    close(other);
    unlink(path);
    rmdir(base);
}

// ---- Shared file mappings ----------------------------------------------------------------------------
//
// MAP_SHARED of a file: what one mapping writes is what read() returns and what another mapping,
// in this process or another, sees; msync flushes it. The file is below SMOKE_SHARED_DIR, as for
// the lock checks, so that every process of the test opens the same file.

enum { SHARED_PAGES = 40 }; // more than two 64 KiB granules of 4 KiB pages

// Byte `index` of the file as the checks write it at first.
static unsigned char shared_pattern(size_t index) { return (unsigned char)(index * 7 + index / 4096); }

// A child that opens the file itself, maps it and reads what the parent wrote, then writes its
// own bytes through the mapping and with pwrite.
static int shared_child_writes(const char *path) {
    int fd = open(path, O_RDWR);
    unsigned char *map = fd < 0 ? MAP_FAILED : mmap(NULL, 2 * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED || memcmp(map, "parent", 6)) return 0;
    memcpy(map + 4096, "child", 5);
    return pwrite(fd, "pwrite", 6, 100) == 6 && munmap(map, 2 * 4096) == 0 && close(fd) == 0;
}

static void check_shared_mappings(void) {
    const size_t page = 4096, size = SHARED_PAGES * page;
    const char *shared = getenv("SMOKE_SHARED_DIR");
    char base[PATH_MAX], path[PATH_MAX + 8];
    snprintf(base, sizeof(base), "%s/smoke-shm.XXXXXX", shared && *shared ? shared : "/tmp");
    if (!mkdtemp(base)) {
        report("shared-directory", 0, "mkdtemp below the shared directory");
        return;
    }
    snprintf(path, sizeof(path), "%s/file", base);
    static unsigned char contents[SHARED_PAGES * 4096];
    for (size_t i = 0; i < size; ++i) contents[i] = shared_pattern(i);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    size_t done = 0;
    for (ssize_t count = 1; fd >= 0 && done < size && count > 0; done += count > 0 ? (size_t)count : 0)
        count = write(fd, contents + done, size - done);
    if (done != size) {
        report("shared-file", 0, "cannot write the file");
        return;
    }

    // Writes through the mapping are the file's, and the file's writes are the mapping's.
    unsigned char *map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    char text[8] = {0};
    int mapped = map != MAP_FAILED && !memcmp(map, contents, size);
    report("mmap-shared", mapped, "the mapping does not show the file");
    if (!mapped) return;
    memcpy(map, "parent", 6);
    int read_back = pread(fd, text, 6, 0) == 6 && !memcmp(text, "parent", 6);
    int written = pwrite(fd, "file", 4, 3 * page) == 4 && !memcmp(map + 3 * page, "file", 4);
    report("mmap-shared-coherent", read_back && written, "mapping and read/write disagree");

    // Another process with a mapping of its own, and the parent's mapping through fork.
    int child = in_child(shared_child_writes, path);
    report("mmap-shared-process", child && !memcmp(map + page, "child", 5) && !memcmp(map + 100, "pwrite", 6) &&
                                      pread(fd, text, 5, page) == 5 && !memcmp(text, "child", 5),
           "another process's writes");
    pid_t pid = fork();
    if (pid == 0) {
        int saw = !memcmp(map + page, "child", 5);
        memcpy(map + 2 * page, "forked", 6);
        _exit(saw ? 0 : 1);
    }
    report("mmap-shared-fork", exit_status(pid) == 0 && !memcmp(map + 2 * page, "forked", 6) &&
                                   pread(fd, text, 6, 2 * page) == 6 && !memcmp(text, "forked", 6),
           "the fork child's inherited mapping");
    unsigned char *anonymous = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    pid = anonymous == MAP_FAILED ? -1 : fork();
    if (pid == 0) {
        memcpy(anonymous, "anon", 4);
        _exit(0);
    }
    report("mmap-shared-anonymous-fork", exit_status(pid) == 0 && !memcmp(anonymous, "anon", 4),
           "shared anonymous memory across fork");
    if (anonymous != MAP_FAILED) munmap(anonymous, page);

    // msync checks its arguments; MS_SYNC writes the file through, which another descriptor reads.
    errno = 0;
    int bad_flags = msync(map, page, MS_ASYNC | MS_SYNC) == -1 && errno == EINVAL;
    errno = 0;
    int unaligned = msync(map + 1, page, MS_SYNC) == -1 && errno == EINVAL;
    memcpy(map + 5 * page, "synced", 6);
    int synced = msync(map, size, MS_SYNC) == 0 && msync(map, size, MS_ASYNC) == 0;
    int other = open(path, O_RDONLY);
    report("msync", bad_flags && unaligned && synced && other >= 0 && pread(other, text, 6, 5 * page) == 6 &&
                        !memcmp(text, "synced", 6), "msync");

    // A partial munmap: the first 17 pages (past the first 64 KiB) and a page in the middle go;
    // what stays still is the file's, and the holes are unmapped.
    int cut = munmap(map, 17 * page) == 0 && munmap(map + 30 * page, page) == 0;
    errno = 0;
    int hole = msync(map + 30 * page, page, MS_SYNC) == -1 && errno == ENOMEM;
    errno = 0;
    int front = msync(map, page, MS_SYNC) == -1 && errno == ENOMEM;
    memcpy(map + 29 * page, "before", 6);
    memcpy(map + 31 * page, "after", 5);
    int kept = !memcmp(map + 17 * page, contents + 17 * page, 16) && pread(fd, text, 6, 29 * page) == 6 &&
               !memcmp(text, "before", 6) && pread(fd, text, 5, 31 * page) == 5 && !memcmp(text, "after", 5);
    report("munmap-shared-partial", cut && hole && front && kept, "what stays of a partly unmapped mapping");
    munmap(map + 17 * page, size - 17 * page);

    // An offset that is a page but not 64 KiB into the file, and mapping past the end of the file.
    unsigned char *offset = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 9 * page);
    int at_offset = offset != MAP_FAILED && !memcmp(offset + 1, contents + 9 * page + 1, page - 1) &&
                    offset[page] == contents[10 * page];
    if (at_offset) memcpy(offset + page, "offset", 6);
    report("mmap-shared-offset", at_offset && pread(fd, text, 6, 10 * page) == 6 && !memcmp(text, "offset", 6),
           "a mapping at a page offset");
    if (offset != MAP_FAILED) munmap(offset, 2 * page);
    unsigned char *tail = mmap(NULL, 4 * page, PROT_READ, MAP_SHARED, fd, (SHARED_PAGES - 1) * page);
    report("mmap-shared-tail", tail != MAP_FAILED && tail[0] == contents[size - page] && munmap(tail, 4 * page) == 0,
           "a mapping that reaches past the end of the file");

    // A file open for reading only: shared and readable, but never writable.
    int readonly = open(path, O_RDONLY);
    errno = 0;
    int refused = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, readonly, 0) == MAP_FAILED && errno == EACCES;
    unsigned char *view = mmap(NULL, page, PROT_READ, MAP_SHARED, readonly, 0);
    int sees = view != MAP_FAILED && pwrite(fd, "seen", 4, 8) == 4 && !memcmp(view + 8, "seen", 4);
    errno = 0;
    int stays = view != MAP_FAILED && mprotect(view, page, PROT_READ | PROT_WRITE) == -1 && errno == EACCES;
    report("mmap-shared-readonly", refused && sees && stays, "a shared mapping of a read-only descriptor");
    if (view != MAP_FAILED) munmap(view, page);

    // Growing the file while it is mapped; shortening it once nothing maps it.
    view = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    int grown = view != MAP_FAILED && ftruncate(fd, size + page) == 0 && !memcmp(view, "parent", 6);
    int shortened = view != MAP_FAILED && munmap(view, page) == 0 && ftruncate(fd, page) == 0;
    report("mmap-shared-truncate", grown && shortened && lseek(fd, 0, SEEK_END) == (off_t)page, "ftruncate");

    // A file that ends inside a page: the mapping is that whole page, zeros past the end.
    view = ftruncate(fd, 100) == 0 ? mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    int partial = view != MAP_FAILED && !memcmp(view, "parent", 6) && view[100] == 0 && view[page - 1] == 0;
    if (partial) memcpy(view + 94, "inside", 6);
    partial = partial && pread(fd, text, 6, 94) == 6 && !memcmp(text, "inside", 6) && munmap(view, page) == 0;
    report("mmap-shared-partial-page", partial, "a mapping of a file that ends inside a page");
    close(readonly);
    close(other);
    close(fd);
    unlink(path);
    rmdir(base);
}

// ---- Signals ---------------------------------------------------------------------------------------

static volatile sig_atomic_t caught, caught_signal, caught_code, caught_pid, caught_on_stack;
static char *alternate_stack;
static sigjmp_buf escape;

static void on_signal(int signal, siginfo_t *info, void *context) {
    (void)context;
    // The handler's own floating-point work must not leak into the interrupted code.
    volatile double scratch = 0.1;
    for (int i = 0; i < 10; ++i) scratch = scratch * 3.7 + 1.0;
    char here;
    caught_on_stack = alternate_stack && &here >= alternate_stack && &here < alternate_stack + SIGSTKSZ * 4;
    caught_signal = signal;
    caught_code = info->si_code;
    caught_pid = info->si_pid;
    caught += 1;
}

static void signal_reset(int signal) {
    struct sigaction action = {.sa_handler = SIG_DFL};
    sigemptyset(&action.sa_mask);
    sigaction(signal, &action, NULL);
}

static void on_signal_escape(int signal) {
    (void)signal;
    siglongjmp(escape, 1);
}

static void catch_with(int signal, void (*handler)(int, siginfo_t *, void *), int flags) {
    struct sigaction action = {.sa_sigaction = handler, .sa_flags = SA_SIGINFO | flags};
    sigemptyset(&action.sa_mask);
    sigaction(signal, &action, NULL);
}

static void block(int signal, int how) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, signal);
    sigprocmask(how, &set, NULL);
}

static void sleep_ms(int ms) {
    struct timespec time = {0, ms * 1000000L};
    nanosleep(&time, NULL);
}

// A thread that signals the main thread, then writes to a pipe after a while. With `asleep`, the
// main thread's tid, it signals once /proc says that thread sleeps (in the read it is to interrupt:
// it has no other wait), however long that takes; else after a while.
typedef struct {
    pthread_t target;
    int signal, fd;
    pid_t asleep;
} Poke;

static void *poke(void *argument) {
    Poke *request = argument;
    if (request->asleep) {
        ProcStat stat;
        while (!proc_stat(getpid(), request->asleep, &stat) || stat.state != 'S') sleep_ms(1);
    } else {
        sleep_ms(30);
    }
    pthread_kill(request->target, request->signal);
    if (request->fd >= 0) {
        sleep_ms(30);
        if (write(request->fd, "x", 1) != 1) return NULL;
    }
    return NULL;
}

// read on an empty pipe, interrupted by a signal: with SA_RESTART it goes on and returns the
// byte written later; without, it fails with EINTR. The signal comes once the read sleeps: one
// that came before it (a slow start of the read, on a busy host) would leave the read to the byte.
static ssize_t interrupted_read(int restart) {
    int ends[2];
    if (pipe(ends)) return -2;
    catch_with(SIGUSR1, on_signal, restart ? SA_RESTART : 0);
    caught = 0;
    Poke request = {pthread_self(), SIGUSR1, ends[1], (pid_t)syscall(SYS_gettid)};
    pthread_t thread;
    pthread_create(&thread, NULL, poke, &request);
    char byte;
    ssize_t result = read(ends[0], &byte, 1);
    int error = errno;
    pthread_join(thread, NULL);
    close(ends[0]);
    close(ends[1]);
    errno = error;
    return caught == 1 ? result : -3;
}

static void *read_forever(void *fd) {
    char byte;
    return (void *)(intptr_t)read(*(int *)fd, &byte, 1);
}

// Children that end together, reaped as busybox ash reaps: once SIGCHLD has come, waitpid WNOHANG
// until it answers 0, then wait for the next SIGCHLD. Linux makes a child waitable before its
// signal is pending, so the loop never waits for a signal that has already come (with the waits of
// the Windows worker answering 0 for a child whose notice was still going out, ash slept for good).
static void check_sigchld_wnohang(void) {
    enum { ROUNDS = 20, CHILDREN = 4 };
    sigset_t chld, old;
    sigemptyset(&chld);
    sigaddset(&chld, SIGCHLD);
    sigprocmask(SIG_BLOCK, &chld, &old);
    int reaped_all = 1, stuck = 0;
    for (int round = 0; round < ROUNDS && reaped_all && !stuck; ++round) {
        int started = 0, reaped = 0;
        for (int i = 0; i < CHILDREN; ++i) {
            pid_t pid = fork();
            if (pid == 0) _exit(0);
            if (pid > 0) ++started;
        }
        while (reaped < started) {
            struct timespec limit = {5, 0};
            if (sigtimedwait(&chld, NULL, &limit) != SIGCHLD) {
                stuck = 1;
                break;
            }
            for (pid_t pid; (pid = waitpid(-1, NULL, WNOHANG)) > 0;) ++reaped;
        }
        if (stuck) while (waitpid(-1, NULL, 0) > 0) ++reaped;
        reaped_all = reaped == started && started == CHILDREN;
    }
    struct timespec none = {0};
    while (sigtimedwait(&chld, NULL, &none) == SIGCHLD) continue;
    sigprocmask(SIG_SETMASK, &old, NULL);
    report("sigchld-wnohang", reaped_all && !stuck,
           stuck ? "no SIGCHLD came for a child WNOHANG did not find" : "children lost");
}

static void *idle_reader(void *argument) {
    char byte;
    while (read((int)(intptr_t)argument, &byte, 1) < 0 && errno == EINTR) continue;
    return NULL;
}

// A child's end sends its parent one SIGCHLD, however many threads the parent has: the handler runs
// once by the time the wait returns, and no more after it (the Linux worker's mailbox once posted a
// second one, its doorbell read as a kill). And a standard signal does not queue: children that end
// while it is blocked leave one SIGCHLD pending.
static void check_sigchld_once(void) {
    enum { ROUNDS = 40, CHILDREN = 3 };
    catch_with(SIGCHLD, on_signal, SA_RESTART);
    int once = 0, extra = 0, ends[2] = {-1, -1};
    pthread_t idle;
    int threaded = 0;
    for (int round = 0; round < ROUNDS; ++round) {
        // The second half with a second thread, idle in a read.
        if (round == ROUNDS / 2 && !pipe(ends))
            threaded = !pthread_create(&idle, NULL, idle_reader, (void *)(intptr_t)ends[0]);
        caught = 0;
        pid_t pid = fork();
        if (pid == 0) _exit(0);
        int status = exit_status(pid);
        int at_wait = caught;
        sleep_ms(2); // what else this child sent has come by now
        if (status == 0 && at_wait == 1 && caught == 1 && caught_pid == pid) ++once;
        else if (caught > 1) ++extra;
    }
    if (ends[1] >= 0) close(ends[1]);
    if (threaded) pthread_join(idle, NULL);
    if (ends[0] >= 0) close(ends[0]);

    block(SIGCHLD, SIG_BLOCK);
    caught = 0;
    int reaped = 0;
    for (int i = 0; i < CHILDREN; ++i) {
        pid_t pid = fork();
        if (pid == 0) _exit(0);
        reaped += exit_status(pid) == 0;
    }
    sleep_ms(2);
    int before = caught;
    block(SIGCHLD, SIG_UNBLOCK);
    sleep_ms(2);
    signal(SIGCHLD, SIG_DFL);
    char detail[96];
    snprintf(detail, sizeof(detail), "%d of %d rounds saw one, %d more than one", once, ROUNDS, extra);
    report("sigchld-once", once == ROUNDS && threaded, detail);
    snprintf(detail, sizeof(detail), "%d handler runs for %d children ended while it was blocked", caught, reaped);
    report("sigchld-coalesced", reaped == CHILDREN && before == 0 && caught == 1, detail);
}

static void check_signals(void) {
    catch_with(SIGUSR1, on_signal, 0);
    volatile double kept = 1.5;
    caught = 0;
    raise(SIGUSR1);
    report("signal-raise", caught == 1 && caught_signal == SIGUSR1 && caught_code == SI_TKILL, "handler");
    report("signal-fp-state", kept * 2 == 3.0, "the handler changed the interrupted code's registers");

    catch_with(SIGUSR2, on_signal, 0);
    caught = 0;
    kill(getpid(), SIGUSR2);
    report("signal-kill", caught == 1 && caught_signal == SIGUSR2 && caught_code == SI_USER && caught_pid == getpid(),
           "handler of a process-directed signal");

    // Blocked, it waits; unblocking it delivers it.
    caught = 0;
    block(SIGUSR1, SIG_BLOCK);
    raise(SIGUSR1);
    sigset_t pending;
    sigpending(&pending);
    int waited = caught == 0 && sigismember(&pending, SIGUSR1);
    block(SIGUSR1, SIG_UNBLOCK);
    report("signal-blocked", waited && caught == 1, "a blocked signal was delivered, or the unblocked one was not");

    // sigsuspend lets a blocked signal in, and returns with the mask it had.
    block(SIGUSR1, SIG_BLOCK);
    caught = 0;
    Poke request = {pthread_self(), SIGUSR1, -1, 0};
    pthread_t thread;
    pthread_create(&thread, NULL, poke, &request);
    sigset_t open;
    sigemptyset(&open);
    int suspended = sigsuspend(&open) == -1 && errno == EINTR;
    pthread_join(thread, NULL);
    sigset_t mask;
    sigprocmask(SIG_SETMASK, NULL, &mask);
    report("signal-sigsuspend", suspended && caught == 1 && sigismember(&mask, SIGUSR1), "sigsuspend");
    block(SIGUSR1, SIG_UNBLOCK);

    ssize_t restarted = interrupted_read(1);
    report("signal-sa-restart", restarted == 1, "read was not restarted");
    ssize_t interrupted = interrupted_read(0);
    report("signal-eintr", interrupted == -1 && errno == EINTR, "read did not fail with EINTR");

    // The handler runs on the alternate stack.
    alternate_stack = malloc(SIGSTKSZ * 4);
    stack_t stack = {.ss_sp = alternate_stack, .ss_size = SIGSTKSZ * 4}, old;
    int installed = sigaltstack(&stack, NULL) == 0;
    catch_with(SIGUSR1, on_signal, SA_ONSTACK);
    caught = 0;
    raise(SIGUSR1);
    int on_stack = caught_on_stack;
    stack.ss_flags = SS_DISABLE;
    report("signal-altstack", installed && caught == 1 && on_stack && sigaltstack(&stack, &old) == 0 &&
                              old.ss_sp == alternate_stack && !(old.ss_flags & SS_ONSTACK), "sigaltstack");
    alternate_stack = NULL;

    // siglongjmp out of a handler restores the mask sigsetjmp saved.
    struct sigaction action = {.sa_handler = on_signal_escape};
    sigemptyset(&action.sa_mask);
    sigaction(SIGUSR2, &action, NULL);
    int escaped = 0;
    if (sigsetjmp(escape, 1)) escaped = 1;
    else raise(SIGUSR2);
    sigprocmask(SIG_SETMASK, NULL, &mask);
    report("signal-siglongjmp", escaped && !sigismember(&mask, SIGUSR2), "siglongjmp");

    // SIGCHLD reaches its handler when a child ends, by the time the wait that reaps the child
    // returns: Linux makes it pending before the child can be waited for.
    catch_with(SIGCHLD, on_signal, SA_RESTART);
    caught = 0;
    pid_t pid = fork();
    if (pid == 0) _exit(0);
    int status = exit_status(pid);
    report("signal-sigchld", status == 0 && caught == 1 && caught_signal == SIGCHLD && caught_code == CLD_EXITED &&
                             caught_pid == pid, "SIGCHLD");
    signal(SIGCHLD, SIG_DFL);

    // pthread_cancel signals the thread (the C library's own real-time signal), whose handler
    // makes the blocked read act on the cancellation.
    int ends[2];
    void *result = NULL;
    if (pipe(ends)) ends[0] = ends[1] = -1;
    pthread_t reader;
    int started = !pthread_create(&reader, NULL, read_forever, &ends[0]);
    sleep_ms(30);
    int cancelled = started && !pthread_cancel(reader) && !pthread_join(reader, &result);
    report("signal-pthread-cancel", cancelled && result == PTHREAD_CANCELED, "the blocked thread was not cancelled");
    close(ends[0]);
    close(ends[1]);

    // Default actions and ignored signals, in children.
    pid = fork();
    if (pid == 0) {
        raise(SIGTERM);
        _exit(0);
    }
    report("signal-default", exit_status(pid) == 128 + SIGTERM, "SIGTERM did not end the child");
    pid = fork();
    if (pid == 0) {
        signal(SIGTERM, SIG_IGN);
        raise(SIGTERM);
        _exit(5);
    }
    report("signal-ignore", exit_status(pid) == 5, "an ignored SIGTERM ended the child");

    // A blocked signal waits whatever its disposition; sigtimedwait takes it, and real-time
    // signals queue, each with its value, in the order they were sent.
    sigset_t waited_for;
    sigemptyset(&waited_for);
    sigaddset(&waited_for, SIGTERM);
    sigaddset(&waited_for, SIGRTMIN + 2);
    sigprocmask(SIG_BLOCK, &waited_for, &mask);
    kill(getpid(), SIGTERM);
    for (int value = 1; value <= 3; ++value) sigqueue(getpid(), SIGRTMIN + 2, (union sigval){.sival_int = value});
    siginfo_t got;
    struct timespec no_time = {0, 0}, short_time = {0, 20 * 1000 * 1000};
    int first = sigtimedwait(&waited_for, &got, &no_time) == SIGTERM && got.si_code == SI_USER && got.si_pid == getpid();
    int in_order = 1;
    for (int value = 1; value <= 3; ++value)
        in_order &= sigtimedwait(&waited_for, &got, &no_time) == SIGRTMIN + 2 && got.si_code == SI_QUEUE &&
                    got.si_value.sival_int == value;
    int timed_out = sigtimedwait(&waited_for, &got, &short_time) == -1 && errno == EAGAIN;
    sigprocmask(SIG_SETMASK, &mask, NULL);
    report("signal-sigtimedwait", first && in_order && timed_out, "sigtimedwait");

    // An ignored signal another process sends waits while the receiver blocks it, as one not
    // ignored does: sigwaitinfo takes it. SIGCHLD too, which a child's end then does not send.
    sigset_t ignored_set;
    sigemptyset(&ignored_set);
    sigaddset(&ignored_set, SIGUSR1);
    sigaddset(&ignored_set, SIGCHLD);
    signal(SIGUSR1, SIG_IGN);
    signal(SIGCHLD, SIG_IGN);
    sigprocmask(SIG_BLOCK, &ignored_set, &mask);
    int sent[2];
    pid = pipe(sent) == 0 ? fork() : -1;
    if (pid == 0) {
        kill(getppid(), SIGUSR1);
        kill(getppid(), SIGCHLD);
        _exit(write(sent[1], "k", 1) == 1 ? 0 : 1);
    }
    close(sent[1]);
    char sent_mark = 0;
    int sends = read(sent[0], &sent_mark, 1) == 1;
    close(sent[0]);
    struct timespec patience = {2, 0};
    siginfo_t first_info = {0}, second_info = {0};
    int first_signal = sigtimedwait(&ignored_set, &first_info, &patience);
    int second_signal = sigtimedwait(&ignored_set, &second_info, &patience);
    // The child is reaped as it ends: waitpid waits for that, and finds no child.
    int reaped = waitpid(pid, NULL, 0) == -1 && errno == ECHILD;
    sigprocmask(SIG_SETMASK, &mask, NULL);
    signal(SIGCHLD, SIG_DFL);
    signal(SIGUSR1, SIG_DFL);
    char what[160];
    snprintf(what, sizeof(what),
             "an ignored signal sent while blocked was lost: child %d sent %d, took %d (code %d, pid %d) and %d "
             "(code %d, pid %d), reaped %d",
             (int)pid, sends, first_signal, first_info.si_code, (int)first_info.si_pid, second_signal,
             second_info.si_code, (int)second_info.si_pid, reaped);
    report("signal-ignored-blocked",
           pid > 0 && sends && first_signal == SIGUSR1 && first_info.si_code == SI_USER && first_info.si_pid == pid &&
               second_signal == SIGCHLD && second_info.si_code == SI_USER && second_info.si_pid == pid && reaped,
           what);
    signal(SIGUSR1, SIG_DFL);
    signal(SIGUSR2, SIG_DFL);
}

// ---- Signal-driven I/O ------------------------------------------------------------------------

// Takes the signals of `set` that are pending now, so that none is left for the next check.
static void drain_signals(const sigset_t *set) {
    struct timespec none = {0, 0};
    siginfo_t info;
    while (sigtimedwait(set, &info, &none) > 0) {}
}

// A connected pair of TCP sockets on the loopback, or -1s.
// A connected pair of loopback TCP sockets: pair[0] accepted, pair[1] connected. A nonzero
// `buffer` sets the receive buffer of pair[0] and the send buffer of pair[1].
static void tcp_pair_sized(int pair[2], int buffer) {
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof(address);
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    pair[0] = pair[1] = -1;
    if (buffer && listener >= 0) setsockopt(listener, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof(buffer));
    if (listener < 0 || bind(listener, (struct sockaddr *)&address, sizeof(address)) || listen(listener, 1) ||
        getsockname(listener, (struct sockaddr *)&address, &size)) {
        close(listener);
        return;
    }
    pair[1] = socket(AF_INET, SOCK_STREAM, 0);
    if (buffer && pair[1] >= 0) setsockopt(pair[1], SOL_SOCKET, SO_SNDBUF, &buffer, sizeof(buffer));
    if (pair[1] >= 0 && !connect(pair[1], (struct sockaddr *)&address, sizeof(address))) pair[0] = accept(listener, NULL, NULL);
    close(listener);
}

static void tcp_pair(int pair[2]) {
    tcp_pair_sized(pair, 0);
}

// An open file with O_ASYNC sends its owner a signal as it becomes ready: the F_SETSIG one, with
// the descriptor O_ASYNC was set through (si_fd), what happened (si_code POLL_IN) and the band, or
// SIGIO with no siginfo of the file's (SI_KERNEL). The owner stays with the open file; it may be
// another process. A socket with out-of-band data sends SIGURG to its owner.
static void check_async_io(void) {
    int rt = SIGRTMIN + 3;
    sigset_t io, mask;
    sigemptyset(&io);
    sigaddset(&io, SIGIO);
    sigaddset(&io, SIGURG);
    sigaddset(&io, rt);
    sigprocmask(SIG_BLOCK, &io, &mask);
    struct timespec patience = {2, 0};
    siginfo_t info;

    int ends[2];
    if (pipe(ends)) ends[0] = ends[1] = -1;
    int fresh = fcntl(ends[0], F_GETOWN) == 0 && fcntl(ends[0], F_GETSIG) == 0;
    int owned = fcntl(ends[0], F_SETOWN, getpid()) == 0 && fcntl(ends[0], F_GETOWN) == getpid();
    struct f_owner_ex owner = {.type = F_OWNER_TID, .pid = (pid_t)syscall(SYS_gettid)}, read_back = {0};
    int group = fcntl(ends[0], F_SETOWN, -getpgrp()) == 0 && fcntl(ends[0], F_GETOWN) == -getpgrp() &&
                fcntl(ends[0], F_GETOWN_EX, &read_back) == 0 && read_back.type == F_OWNER_PGRP &&
                read_back.pid == getpgrp();
    int thread = fcntl(ends[0], F_SETOWN_EX, &owner) == 0 && fcntl(ends[0], F_GETOWN_EX, &read_back) == 0 &&
                 read_back.type == F_OWNER_TID && read_back.pid == owner.pid;
    int missing = fcntl(ends[0], F_SETOWN, 0x3fffffff) == -1 && errno == ESRCH;
    int bad_signal = fcntl(ends[0], F_SETSIG, 65) == -1 && errno == EINVAL;
    report("async-owner", fresh && owned && group && thread && missing && bad_signal,
           "F_SETOWN, F_GETOWN, F_SETOWN_EX, F_GETOWN_EX or F_SETSIG");

    // ioctl FIOASYNC sets and clears O_ASYNC as F_SETFL does (nginx, on its channel socketpair).
    int channel[2];
    int one = 1, zero = 0;
    int paired = socketpair(AF_UNIX, SOCK_STREAM, 0, channel) == 0;
    report("async-fioasync",
           paired && fcntl(channel[0], F_SETOWN, getpid()) == 0 && ioctl(channel[0], FIOASYNC, &one) == 0 &&
               (fcntl(channel[0], F_GETFL) & O_ASYNC) && ioctl(channel[0], FIOASYNC, &zero) == 0 &&
               !(fcntl(channel[0], F_GETFL) & O_ASYNC),
           "ioctl FIOASYNC on a socketpair");
    if (paired) {
        close(channel[0]);
        close(channel[1]);
    }

    // A file without a fasync operation never has O_ASYNC (Linux's setfl leaves FASYNC to
    // ->fasync): F_SETFL keeps it clear, and FIOASYNC to set it is ENOTTY, to clear it 0. An
    // eventfd, an epoll file and a generated file of /proc.
    int none[3] = {eventfd(0, 0), epoll_create1(0), open("/proc/self/status", O_RDONLY)};
    int no_async = 1;
    for (int index = 0; index < 3; ++index) {
        int flags = none[index] >= 0 ? fcntl(none[index], F_GETFL) : -1;
        no_async = no_async && flags >= 0 && fcntl(none[index], F_SETFL, flags | O_ASYNC) == 0 &&
                   fcntl(none[index], F_GETFL) == flags && ioctl(none[index], FIOASYNC, &one) == -1 &&
                   errno == ENOTTY && ioctl(none[index], FIOASYNC, &zero) == 0 && fcntl(none[index], F_GETFL) == flags;
        if (none[index] >= 0) close(none[index]);
    }
    report("async-none", no_async, "O_ASYNC set on an eventfd, an epoll file or /proc/self/status");

    // A pipe a child writes to: its reader gets F_SETSIG's signal with the reader's descriptor.
    int on = fcntl(ends[0], F_SETOWN, getpid()) == 0 && fcntl(ends[0], F_SETSIG, SIGIO) == 0 &&
             fcntl(ends[0], F_SETFL, fcntl(ends[0], F_GETFL) | O_ASYNC) == 0 &&
             (fcntl(ends[0], F_GETFL) & O_ASYNC) && fcntl(ends[0], F_GETSIG) == SIGIO;
    pid_t pid = fork();
    if (pid == 0) _exit(write(ends[1], "x", 1) == 1 ? 0 : 1);
    int signal = sigtimedwait(&io, &info, &patience);
    report("async-pipe",
           on && signal == SIGIO && info.si_code == POLL_IN && info.si_fd == ends[0] && (info.si_band & POLLIN) &&
               exit_status(pid) == 0,
           "the reader got no SIGIO naming its descriptor");
    char byte;
    if (read(ends[0], &byte, 1) != 1) byte = 0;
    drain_signals(&io);

    // Another process owns it: the signal goes to it, through the process table.
    pid = fork();
    if (pid == 0) {
        siginfo_t got;
        struct timespec longer = {5, 0};
        _exit(sigtimedwait(&io, &got, &longer) == SIGIO && got.si_code == POLL_IN && got.si_fd == ends[0] ? 0 : 1);
    }
    int other = fcntl(ends[0], F_SETOWN, pid) == 0 && write(ends[1], "y", 1) == 1;
    report("async-other-owner", other && exit_status(pid) == 0, "the owning process got no SIGIO");
    if (read(ends[0], &byte, 1) != 1) byte = 0;
    close(ends[0]);
    close(ends[1]);
    drain_signals(&io);

    // A pseudo-terminal's master, as its replica writes.
    int controller = posix_openpt(O_RDWR | O_NOCTTY);
    const char *name = controller >= 0 && !grantpt(controller) && !unlockpt(controller) ? ptsname(controller) : NULL;
    int replica = name ? open(name, O_RDWR | O_NOCTTY) : -1;
    if (replica < 0) {
        printf("skip async-terminal: no pseudo-terminals (errno %d)\n", errno);
    } else {
        on = fcntl(controller, F_SETOWN, getpid()) == 0 && fcntl(controller, F_SETSIG, SIGIO) == 0 &&
             fcntl(controller, F_SETFL, fcntl(controller, F_GETFL) | O_ASYNC) == 0;
        signal = write(replica, "t\n", 2) == 2 ? sigtimedwait(&io, &info, &patience) : -1;
        report("async-terminal", on && signal == SIGIO && info.si_code == POLL_IN && info.si_fd == controller,
               "the master got no SIGIO naming it");
    }
    if (replica >= 0) close(replica);
    if (controller >= 0) close(controller);
    drain_signals(&io);

    // A socket without F_SETSIG sends plain SIGIO; with a real-time signal, one per change.
    int pair[2];
    tcp_pair(pair);
    on = fcntl(pair[0], F_SETOWN, getpid()) == 0 && fcntl(pair[0], F_SETFL, fcntl(pair[0], F_GETFL) | O_ASYNC) == 0;
    signal = write(pair[1], "z", 1) == 1 ? sigtimedwait(&io, &info, &patience) : -1;
    report("async-socket", on && signal == SIGIO && info.si_code == SI_KERNEL, "no plain SIGIO from a socket");
    if (read(pair[0], &byte, 1) != 1) byte = 0;
    drain_signals(&io);
    on = fcntl(pair[0], F_SETSIG, rt) == 0;
    signal = write(pair[1], "w", 1) == 1 ? sigtimedwait(&io, &info, &patience) : -1;
    report("async-socket-rt", on && signal == rt && info.si_code == POLL_IN && info.si_fd == pair[0],
           "no real-time signal naming the socket");
    if (read(pair[0], &byte, 1) != 1) byte = 0;
    drain_signals(&io);

    // Out-of-band data: SIGURG to the owner, O_ASYNC or not.
    on = fcntl(pair[0], F_SETFL, fcntl(pair[0], F_GETFL) & ~O_ASYNC) == 0 && !(fcntl(pair[0], F_GETFL) & O_ASYNC);
    signal = send(pair[1], "u", 1, MSG_OOB) == 1 ? sigtimedwait(&io, &info, &patience) : -1;
    report("async-urgent", on && signal == SIGURG, "no SIGURG for out-of-band data");
    close(pair[0]);
    close(pair[1]);
    drain_signals(&io);

    // The urgent pointer ahead of its byte: with the receiver's window shut, the sender's window
    // probe carries the pointer alone. Linux sends SIGURG as the pointer arrives; the byte is not
    // there yet (a peek at it fails with EAGAIN) and poll shows no POLLPRI.
    tcp_pair_sized(pair, 4096);
    on = fcntl(pair[0], F_SETOWN, getpid()) == 0 && fcntl(pair[1], F_SETFL, fcntl(pair[1], F_GETFL) | O_NONBLOCK) == 0;
    static char chunk[512], held[1 << 16];
    int receiver_holds = -1;
    // Send until what the receiver holds stays the same while the sender still takes data.
    for (int rounds = 0, still = 0; on && rounds < 1000 && still < 5; ++rounds) {
        int before = receiver_holds;
        ssize_t sent = send(pair[1], chunk, sizeof(chunk), 0);
        struct timespec nap = {0, 200 * 1000};
        nanosleep(&nap, NULL);
        receiver_holds = (int)recv(pair[0], held, sizeof(held), MSG_PEEK | MSG_DONTWAIT);
        still = receiver_holds == before && sent > 0 ? still + 1 : 0;
    }
    signal = on && send(pair[1], "u", 1, MSG_OOB) == 1 ? sigtimedwait(&io, &info, &patience) : -1;
    int ahead = recv(pair[0], &byte, 1, MSG_OOB | MSG_PEEK | MSG_DONTWAIT) == -1 && errno == EAGAIN;
    report("async-urgent-ahead", signal == SIGURG && ahead, "no SIGURG for an urgent pointer ahead of its byte");
    close(pair[0]);
    close(pair[1]);
    drain_signals(&io);
    sigprocmask(SIG_SETMASK, &mask, NULL);
}

// ---- Leases ---------------------------------------------------------------------------------------

static int open_refused_now(const char *path) {
    int fd = open(path, O_WRONLY | O_NONBLOCK);
    return fd == -1 && errno == EWOULDBLOCK;
}

static int open_for_reading(const char *path) {
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    return fd >= 0 && close(fd) == 0;
}

static int open_read_refused_now(const char *path) {
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    return fd == -1 && errno == EWOULDBLOCK;
}

// A directory of the shared directory (a host directory under the Windows worker), open with
// O_DIRECTORY and without: a fork child's copies are directories too, which openat and fchdir use.
static int inherited_plain = -1, inherited_directory = -1;
static char inherited_path[PATH_MAX];

static int child_uses_directories(void) {
    char cwd[PATH_MAX];
    int named = openat(inherited_plain, "x", O_RDONLY), again = openat(inherited_directory, "x", O_RDONLY);
    int ok = named >= 0 && again >= 0 && fchdir(inherited_plain) == 0 && getcwd(cwd, sizeof(cwd)) &&
             !strcmp(cwd, inherited_path);
    return ok ? 0 : 1;
}

static void check_inherited_directories(void) {
    const char *shared = getenv("SMOKE_SHARED_DIR");
    char path[PATH_MAX + 8];
    snprintf(inherited_path, sizeof(inherited_path), "%s/smoke-dir.XXXXXX", shared && *shared ? shared : "/tmp");
    if (!mkdtemp(inherited_path)) {
        report("inherited-directory", 0, "mkdtemp below the shared directory");
        return;
    }
    snprintf(path, sizeof(path), "%s/x", inherited_path);
    close(open(path, O_WRONLY | O_CREAT, 0600));
    inherited_plain = open(inherited_path, O_RDONLY);
    inherited_directory = open(inherited_path, O_RDONLY | O_DIRECTORY);
    int here = openat(inherited_plain, "x", O_RDONLY);
    report("directory-without-o-directory", here >= 0, "openat in a directory opened without O_DIRECTORY");
    report("inherited-directory", inherited_plain >= 0 && inherited_directory >= 0 && in_child_does(child_uses_directories),
           "a fork child's openat in and fchdir to its parent's directories");
    if (here >= 0) close(here);
    close(inherited_plain);
    close(inherited_directory);
    unlink(path);
    rmdir(inherited_path);
}

// close_range(2): a range of descriptors marked close-on-exec, then closed, as Linux does; its bad
// flags and an empty range are EINVAL. And dup3's errors in Linux's order: its flags, then the same
// descriptor twice, before the descriptors are looked at.
static void check_close_range(void) {
#ifndef CLOSE_RANGE_CLOEXEC
#define CLOSE_RANGE_CLOEXEC (1u << 2)
#endif
    int first = dup(1), second = dup(1), third = dup(1);
    int lowest = first < second ? first : second, highest = third;
    int marked = syscall(436, lowest, highest, CLOSE_RANGE_CLOEXEC) == 0 &&
                 (fcntl(first, F_GETFD) & FD_CLOEXEC) && (fcntl(third, F_GETFD) & FD_CLOEXEC) &&
                 !(fcntl(1, F_GETFD) & FD_CLOEXEC);
    report("close-range-cloexec", marked, "CLOSE_RANGE_CLOEXEC marks the range alone");
    errno = 0;
    int bad = syscall(436, lowest, highest, 1u << 5) == -1 && errno == EINVAL;
    errno = 0;
    bad = bad && syscall(436, highest, lowest, 0) == -1 && errno == EINVAL;
    report("close-range-einval", bad, "unknown flags, and first above last");
    int closed = syscall(436, lowest, ~0u, 0) == 0 && fcntl(first, F_GETFD) == -1 && errno == EBADF &&
                 fcntl(third, F_GETFD) == -1 && fcntl(1, F_GETFD) >= 0;
    report("close-range", closed, "the range closed, up to ~0U, and nothing below it");
    errno = 0;
    int order = syscall(SYS_dup3, 1, 1, 0) == -1 && errno == EINVAL;
    errno = 0;
    order = order && syscall(SYS_dup3, 999, 999, 0) == -1 && errno == EINVAL;
    errno = 0;
    order = order && syscall(SYS_dup3, 999, 998, -1) == -1 && errno == EINVAL;
    report("dup3-einval", order, "dup3 of a descriptor onto itself, and bad flags, before EBADF");
}

// alarm(2), the system call (musl's alarm is setitimer): the seconds the old alarm had left,
// rounded; 0 cancels it; and SIGALRM when it rings.
static volatile sig_atomic_t vfork_alarms;
static void count_vfork_alarm(int signo) {
    (void)signo;
    ++vfork_alarms;
}

static void check_alarm(void) {
    errno = 0;
    long none = syscall(37, 10), left = syscall(37, 0);
    report("alarm", none == 0 && (left == 10 || left == 9), "alarm returns the seconds left, and 0 cancels");
    sigset_t alarm_set, mask;
    sigemptyset(&alarm_set);
    sigaddset(&alarm_set, SIGALRM);
    sigprocmask(SIG_BLOCK, &alarm_set, &mask);
    struct timespec patience = {3, 0};
    int rang = syscall(37, 1) == 0 && sigtimedwait(&alarm_set, NULL, &patience) == SIGALRM;
    sigprocmask(SIG_SETMASK, &mask, NULL);
    report("alarm-rings", rang, "SIGALRM a second later");
}

// ---- Timers (refactor/31-timers.md) ------------------------------------------------------------
//
// ITIMER_REAL and the POSIX timers, through the system calls themselves (the C libraries' timer_t
// differ): their signals and siginfo, overruns, SIGEV_NONE, SIGEV_THREAD_ID, absolute times, and
// what fork and execve do to them.

typedef struct {
    uint64_t value;
    int32_t signo, notify, tid;
    int32_t pad[11];
} KernelSigevent;

static long timer_make(clockid_t clock, int notify, int signo, uint64_t value, int32_t tid) {
    KernelSigevent event = {.value = value, .signo = signo, .notify = notify, .tid = tid};
    int32_t id = -1;
    return syscall(SYS_timer_create, clock, &event, &id) ? -1 : id;
}

static int timer_arm(long id, int flags, long value_ns, long interval_ns) {
    struct itimerspec spec = {.it_interval = {interval_ns / 1000000000, interval_ns % 1000000000},
                              .it_value = {value_ns / 1000000000, value_ns % 1000000000}};
    return (int)syscall(SYS_timer_settime, id, flags, &spec, NULL);
}

// The signal `signo` within `seconds`, with its siginfo; it is blocked meanwhile.
static int wait_signal_info(int signo, int seconds, siginfo_t *info) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, signo);
    struct timespec patience = {seconds, 0};
    return sigtimedwait(&set, info, &patience) == signo;
}

static long monotonic_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

// mount-fork: `null` is /dev/null, whole (character device 1:3, writable), and `version` the
// version file of a proc file system, read from its start.
static int mount_fork_files(int null, int version) {
    struct stat status;
    char text[16] = {0};
    return fstat(null, &status) == 0 && S_ISCHR(status.st_mode) && major(status.st_rdev) == 1 &&
           minor(status.st_rdev) == 3 && write(null, "x", 1) == 1 &&
           pread(version, text, sizeof(text) - 1, 0) > 0 && !strncmp(text, "Linux version", 13);
}

// fork-sparse: a fork child of a process with 512 MiB of private memory it wrote two pages of has
// them, and zeros elsewhere. With PATH, the child says "fork-sparse child ready" and stays until
// PATH exists, for the host to see what its memory costs (runtime/tools/wine_smoke.sh).
static int run_fork_sparse(const char *path) {
    alarm(240);
    size_t size = (size_t)512 << 20;
    unsigned char *memory = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED) {
        printf("FAIL fork-sparse: mmap: %s\n", strerror(errno));
        return 1;
    }
    memory[12345] = 7;
    memory[size - 1] = 9;
    pid_t child = fork();
    if (child == 0) {
        int failed = memory[12345] != 7 || memory[size - 1] != 9 || memory[size / 2] || memory[0];
        for (size_t at = 4096; !failed && at < size - 4096; at += 4096 * 997) failed = memory[at] != 0;
        if (path) {
            printf("fork-sparse child ready\n");
            fflush(stdout);
            while (access(path, F_OK)) usleep(100000);
        }
        _exit(failed);
    }
    int status = 0;
    if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status)) {
        printf("FAIL fork-sparse: child status %#x\n", (unsigned)status);
        return 1;
    }
    printf("PASSED\n");
    return 0;
}

// stack-teardown: a thread unmaps the stack it runs on and ends without touching it, as bionic's
// __exit_with_stack_teardown does (munmap, then exit(0), from registers alone; musl's __unmapself
// is the same with other instructions). The process goes on, and its CLONE_CHILD_CLEARTID word is
// cleared. On Windows the thread's next system call needs a stack (host/win32/guest.c, mem_unmap).
enum { TEARDOWN_STACK = 1 << 16 };
static volatile int teardown_tid_word;

static long teardown_spawn(char *stack) {
    long result;
    register long r10 __asm__("r10") = (long)&teardown_tid_word;
    register long r8 __asm__("r8") = 0;
    register long r12 __asm__("r12") = (long)stack;
    long flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM |
                 CLONE_CHILD_CLEARTID | CLONE_PARENT_SETTID;
    __asm__ volatile("syscall\n\t"
                     "test %%rax, %%rax\n\t"
                     "jnz 1f\n\t"
                     "mov %%r12, %%rdi\n\tmov $65536, %%rsi\n\tmov $11, %%eax\n\tsyscall\n\t"
                     "mov $0, %%rdi\n\tmov $60, %%eax\n\tsyscall\n\tud2\n"
                     "1:"
                     : "=a"(result)
                     : "0"(56L), "D"(flags), "S"(stack + TEARDOWN_STACK), "d"(&teardown_tid_word), "r"(r10),
                       "r"(r8), "r"(r12)
                     : "rcx", "r11", "memory");
    return result;
}

static int run_stack_teardown(void) {
    alarm(60);
    for (int round = 0; round < 3; ++round) {
        char *stack = mmap(NULL, TEARDOWN_STACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (stack == MAP_FAILED) {
            printf("FAIL stack-teardown: mmap: %s\n", strerror(errno));
            return 1;
        }
        teardown_tid_word = 1;
        long tid = teardown_spawn(stack);
        if (tid < 0) {
            printf("FAIL stack-teardown: clone: %s\n", strerror((int)-tid));
            return 1;
        }
        // One read of the word a wait is for: a second could see the 0 the thread's end wrote after
        // the first, and a FUTEX_WAIT for 0 would then sleep past the wake that came with it.
        for (int word; (word = teardown_tid_word);) syscall(SYS_futex, &teardown_tid_word, FUTEX_WAIT, word, NULL, NULL, 0);
    }
    printf("PASSED\n");
    return 0;
}

// remote-waiters: several threads of one process sleep at once on its counter in the instance's
// process table (the answers to their reads of other processes' memory, through /proc/PID/cmdline,
// and their children's ends), while the processes they read come and go. On Windows each wait is
// woken through its own event (host/win32/children.c): with one event per process, which each
// waiter reset before it looked, one thread's reset could take the wake-up meant for another,
// which then slept for good. The answer of a process that ends right after it is woken too
// (kernel_ptable_exit_begin). A wait that is never woken shows as the alarm.
static volatile pid_t remote_waiters_target;
static volatile int remote_waiters_done;
static int remote_waiters_failed;

static void *remote_waiters_reader(void *argument) {
    long index = (long)argument;
    char path[64], bytes[64];
    while (!remote_waiters_done) {
        pid_t target = remote_waiters_target;
        snprintf(path, sizeof(path), "/proc/%d/cmdline", (int)target);
        int fd = open(path, O_RDONLY);
        if (fd >= 0) {
            (void)!read(fd, bytes, sizeof(bytes));
            close(fd);
        }
        if (index & 1) { // and a child of its own to wait for
            pid_t child = fork();
            if (child == 0) _exit(0);
            if (child < 0 || waitpid(child, NULL, 0) != child) __atomic_store_n(&remote_waiters_failed, 1, __ATOMIC_RELAXED);
        }
    }
    return NULL;
}

static int run_remote_waiters(void) {
    enum { READERS = 4, ROUNDS = 150 };
    alarm(240);
    pthread_t readers[READERS];
    remote_waiters_target = getpid();
    for (long index = 0; index < READERS; ++index)
        if (pthread_create(&readers[index], NULL, remote_waiters_reader, (void *)index)) {
            printf("FAIL remote-waiters: pthread_create\n");
            return 1;
        }
    for (int round = 0; round < ROUNDS; ++round) {
        pid_t child = fork();
        if (child == 0) {
            for (volatile int spin = 0; spin < (round % 7) * 20000; ++spin) {
            }
            _exit(0);
        }
        if (child < 0) {
            printf("FAIL remote-waiters: fork: %s\n", strerror(errno));
            return 1;
        }
        remote_waiters_target = child;
        if (waitpid(child, NULL, 0) != child) {
            printf("FAIL remote-waiters: waitpid: %s\n", strerror(errno));
            return 1;
        }
    }
    remote_waiters_done = 1;
    for (int index = 0; index < READERS; ++index) pthread_join(readers[index], NULL);
    if (remote_waiters_failed) {
        printf("FAIL remote-waiters: a reader's child\n");
        return 1;
    }
    printf("PASSED\n");
    return 0;
}

static int run_mount_fork_child(const char *null, const char *version, const char *ns) {
    char mine[64] = "";
    int same = readlink("/proc/self/ns/mnt", mine, sizeof(mine) - 1) > 0 && !strcmp(mine, ns);
    return (mount_fork_files(atoi(null), atoi(version)) ? 0 : 1) | (same ? 0 : 4);
}

static int run_mount_fork(const char *self) {
    // Natively the mount stays in a namespace of the test's own, out of the host's.
    if (unshare(CLONE_NEWNS) || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL)) {
        printf("FAIL mount-fork: a mount namespace: %s\n", strerror(errno));
        return 1;
    }
    // A prefix longer than /dev's: the new mount comes before /dev in a table kept longest first.
    char dir[] = "/tmp/smoke-mount-fork-XXXXXX", path[64];
    if (!mkdtemp(dir) || mount("proc", dir, "proc", 0, NULL)) {
        printf("FAIL mount-fork: mount proc: %s\n", strerror(errno));
        return 1;
    }
    snprintf(path, sizeof(path), "%s/version", dir);
    int null = open("/dev/null", O_RDWR), version = open(path, O_RDONLY);
    if (null < 0 || version < 0 || !mount_fork_files(null, version)) {
        printf("FAIL mount-fork: the files: %s\n", strerror(errno));
        return 1;
    }
    // A fork child is in its parent's namespace: it finds the mount by name, its ns/mnt is the
    // parent's, and a mount it makes is the parent's too (here, on `other`).
    char other[] = "/tmp/smoke-mount-fork-b-XXXXXX", ns[64] = "", child_ns[64] = "";
    struct stat before, after;
    if (!mkdtemp(other) || stat(other, &before) || readlink("/proc/self/ns/mnt", ns, sizeof(ns) - 1) <= 0) {
        printf("FAIL mount-fork: %s: %s\n", other, strerror(errno));
        return 1;
    }
    int failed = 0, status = 0;
    pid_t child = fork();
    if (child == 0) {
        int by_name = open(path, O_RDONLY);
        int same = readlink("/proc/self/ns/mnt", child_ns, sizeof(child_ns) - 1) > 0 && !strcmp(ns, child_ns);
        int mounted = !mount("tmpfs", other, "tmpfs", 0, NULL);
        _exit((mount_fork_files(null, version) ? 0 : 1) | (by_name < 0 ? 2 : 0) | (same ? 0 : 4) |
              (mounted ? 0 : 8));
    }
    if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status)) {
        printf("FAIL mount-fork-fork: child status %#x\n", (unsigned)status);
        failed = 1;
    } else {
        printf("ok mount-fork-fork\n");
    }
    if (stat(other, &after) || after.st_dev == before.st_dev) {
        printf("FAIL mount-fork-shared: the child's mount on %s is not the parent's\n", other);
        failed = 1;
    } else {
        printf("ok mount-fork-shared\n");
    }
    if (after.st_dev != before.st_dev) umount(other);
    rmdir(other);
    char null_number[16], version_number[16];
    snprintf(null_number, sizeof(null_number), "%d", null);
    snprintf(version_number, sizeof(version_number), "%d", version);
    char *const args[] = {(char *)self, "mount-fork-child", null_number, version_number, ns, NULL};
    child = vfork();
    if (child == 0) {
        execv(self, args);
        _exit(127);
    }
    status = 0;
    if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status)) {
        printf("FAIL mount-fork-exec: child status %#x\n", (unsigned)status);
        failed = 1;
    } else {
        printf("ok mount-fork-exec\n");
    }
    close(null);
    close(version);
    if (umount(dir) || rmdir(dir)) {
        printf("FAIL mount-fork: umount: %s\n", strerror(errno));
        failed = 1;
    }
    if (!failed) printf("PASSED\n");
    return failed;
}

// In the program execve started: ITIMER_REAL is still running, the POSIX timers are gone.
static int run_itimer_exec(void) {
    struct itimerval current;
    struct itimerspec spec;
    errno = 0;
    int gone = syscall(SYS_timer_gettime, 0, &spec) == -1 && errno == EINVAL;
    return getitimer(ITIMER_REAL, &current) == 0 && current.it_value.tv_sec >= 20 && gone ? 0 : 1;
}

// FIFOs and sockets a user other than root makes in a directory of the host (refactor/29-host-files.md
// 2.4): theirs, with their type in stat and in getdents, a FIFO that carries data and a socket that
// takes a connection; open of a socket is ENXIO. The child's exit status has a bit per check.
enum {
    SPECIAL_FIFO_OWNER = 1, SPECIAL_SOCKET_OWNER = 2, SPECIAL_CHMOD = 4, SPECIAL_FIFO_DATA = 8,
    SPECIAL_SOCKET_CONNECT = 16, SPECIAL_SOCKET_OPEN = 32, SPECIAL_DIRENT_TYPES = 64,
};

static int special_files_child(const char *base) {
    if (geteuid() == 0 && (setgid(1000) || setuid(1000))) return 127;
    char fifo[96], sock[96];
    snprintf(fifo, sizeof(fifo), "%s/f", base);
    snprintf(sock, sizeof(sock), "%s/s", base);
    int failed = 0;
    struct stat status;
    if (mkfifo(fifo, 0640) || stat(fifo, &status) || !S_ISFIFO(status.st_mode) || status.st_uid != getuid())
        failed |= SPECIAL_FIFO_OWNER;
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    snprintf(address.sun_path, sizeof(address.sun_path), "%s", sock);
    if (listener < 0 || bind(listener, (struct sockaddr *)&address, sizeof(address)) || listen(listener, 1) ||
        stat(sock, &status) || !S_ISSOCK(status.st_mode) || status.st_uid != getuid())
        failed |= SPECIAL_SOCKET_OWNER;
    struct stat fifo_after, sock_after;
    if (chmod(fifo, 0600) || chmod(sock, 0700) || stat(fifo, &fifo_after) || stat(sock, &sock_after) ||
        (fifo_after.st_mode & 07777) != 0600 || (sock_after.st_mode & 07777) != 0700 || !S_ISFIFO(fifo_after.st_mode))
        failed |= SPECIAL_CHMOD;
    int reader = open(fifo, O_RDONLY | O_NONBLOCK), writer = open(fifo, O_WRONLY);
    char byte = 0;
    if (reader < 0 || writer < 0 || write(writer, "x", 1) != 1 || read(reader, &byte, 1) != 1 || byte != 'x')
        failed |= SPECIAL_FIFO_DATA;
    if (reader >= 0) close(reader);
    if (writer >= 0) close(writer);
    int client = socket(AF_UNIX, SOCK_STREAM, 0), served = -1;
    if (client < 0 || connect(client, (struct sockaddr *)&address, sizeof(address)) ||
        (served = accept(listener, NULL, NULL)) < 0 || write(client, "y", 1) != 1 || read(served, &byte, 1) != 1 ||
        byte != 'y')
        failed |= SPECIAL_SOCKET_CONNECT;
    errno = 0;
    int opened = open(sock, O_RDONLY);
    if (opened >= 0 || errno != ENXIO) failed |= SPECIAL_SOCKET_OPEN;
    if (opened >= 0) close(opened);
    int types = 0;
    DIR *listing = opendir(base);
    for (struct dirent *entry; listing && (entry = readdir(listing));) {
        if (!strcmp(entry->d_name, "f") && entry->d_type == DT_FIFO) types |= 1;
        if (!strcmp(entry->d_name, "s") && entry->d_type == DT_SOCK) types |= 2;
    }
    if (listing) closedir(listing);
    if (types != 3) failed |= SPECIAL_DIRENT_TYPES;
    unlink(fifo);
    unlink(sock);
    return failed;
}

// Two processes of one user making the same 0700 directory, as postgres's backends make
// base/pgsql_tmp: the one that gets EEXIST goes on into it at once. A file is its maker's from the
// moment it has a name (Linux's inode_init_owner), so neither is ever refused. Each child makes its
// own directory below the shared one, `rounds` times; the exit status counts its refusals.
static int owner_race_child(const char *base, int rounds) {
    if (geteuid() == 0 && (setgid(1000) || setuid(1000))) return 255;
    int refused = 0;
    char shared[128], mine[160];
    for (int round = 0; round < rounds; ++round) {
        snprintf(shared, sizeof(shared), "%s/r%d", base, round);
        if (mkdir(shared, 0700) && errno != EEXIST) ++refused;
        snprintf(mine, sizeof(mine), "%s/p%d", shared, (int)getpid());
        if (mkdir(mine, 0700)) ++refused;
    }
    return refused > 254 ? 254 : refused;
}

static void check_create_owner_race(void) {
    char base[] = "/tmp/smoke-owner-race.XXXXXX";
    if (!mkdtemp(base) || chmod(base, 0777)) {
        report("create-owner-race", 0, "mkdtemp below /tmp");
        return;
    }
    enum { CHILDREN = 4, ROUNDS = 300 };
    pid_t children[CHILDREN];
    for (int i = 0; i < CHILDREN; ++i)
        if ((children[i] = fork()) == 0) _exit(owner_race_child(base, ROUNDS));
    int refused = 0, ran = 1;
    for (int i = 0; i < CHILDREN; ++i) {
        int status = 0;
        if (children[i] < 0 || waitpid(children[i], &status, 0) != children[i] || !WIFEXITED(status) ||
            WEXITSTATUS(status) == 255)
            ran = 0;
        else
            refused += WEXITSTATUS(status);
    }
    char detail[96];
    snprintf(detail, sizeof(detail), "%d refusals in a directory another process of the user just made", refused);
    report("create-owner-race", ran && !refused, detail);
    char command[160];
    snprintf(command, sizeof(command), "rm -rf %s", base);
    if (system(command)) {}
}

static void check_special_files(void) {
    char base[] = "/tmp/smoke-special.XXXXXX";
    if (!mkdtemp(base) || chmod(base, 0777)) {
        report("special-directory", 0, "mkdtemp below /tmp");
        return;
    }
    pid_t child = fork();
    if (child == 0) _exit(special_files_child(base));
    int status = 0;
    int ran = child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) != 127;
    int failed = ran ? WEXITSTATUS(status) : 0x7f;
    report("special-fifo-owner", !(failed & SPECIAL_FIFO_OWNER), "mkfifo by another user: its FIFO, theirs");
    report("special-socket-owner", !(failed & SPECIAL_SOCKET_OWNER), "bind by another user: its socket, theirs");
    report("special-chmod", !(failed & SPECIAL_CHMOD), "the owner changes their modes");
    report("special-fifo-data", !(failed & SPECIAL_FIFO_DATA), "a byte through the FIFO");
    report("special-socket-connect", !(failed & SPECIAL_SOCKET_CONNECT), "a connection to the socket");
    report("special-socket-open", !(failed & SPECIAL_SOCKET_OPEN), "open of a socket is ENXIO");
    report("special-dirent-types", !(failed & SPECIAL_DIRENT_TYPES), "getdents says FIFO and socket");
    rmdir(base);
}

// A signal no thread can take waits; the thread that unblocks it takes it as that call returns, as
// Linux delivers it on the way out of sigprocmask (core/task/observe.h, KERNEL_EXIT_SIGNAL).
static volatile sig_atomic_t unblock_taken;
static _Atomic int unblock_ready, unblock_go;
static void unblock_handler(int signo) { (void)signo; unblock_taken = (int)syscall(SYS_gettid); }

static void *unblock_thread(void *argument) {
    (void)argument;
    atomic_store(&unblock_ready, 1);
    while (!atomic_load(&unblock_go)) sched_yield();
    sigset_t usr1;
    sigemptyset(&usr1);
    sigaddset(&usr1, SIGUSR1);
    pthread_sigmask(SIG_UNBLOCK, &usr1, NULL);
    // Taken already, before the call returned: not after a later one.
    return (void *)(intptr_t)(unblock_taken == (int)syscall(SYS_gettid));
}

static void check_unblock_delivery(void) {
    struct sigaction action = {.sa_handler = unblock_handler}, old;
    sigaction(SIGUSR1, &action, &old);
    sigset_t usr1, previous;
    sigemptyset(&usr1);
    sigaddset(&usr1, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &usr1, &previous);
    unblock_taken = 0;
    pthread_t thread;
    pthread_create(&thread, NULL, unblock_thread, NULL); // it starts with the signal blocked too
    while (!atomic_load(&unblock_ready)) sched_yield();
    kill(getpid(), SIGUSR1); // for the process, which no thread can take yet
    atomic_store(&unblock_go, 1);
    void *took = NULL;
    pthread_join(thread, &took);
    int own = took != NULL;
    // The main thread's own unblock takes one sent to it alone, before its call returns.
    unblock_taken = 0;
    syscall(SYS_tgkill, getpid(), syscall(SYS_gettid), SIGUSR1);
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    int main_took = unblock_taken == (int)syscall(SYS_gettid);
    sigaction(SIGUSR1, &old, NULL);
    report("signal-unblock-return", own && main_took, "a waiting signal is taken as the unblocking call returns");
}

// A seccomp filter takes effect at the next system call of each thread it reaches, in this process
// or (copied) in a child, and a vfork child's own stays its own (core/task/observe.h).
static _Atomic int filter_sibling_denied, filter_sibling_quit;

// Fails `number` with EPERM, lets everything else through.
static int deny_call(long number, unsigned flags) {
    struct sock_filter code[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 0), // seccomp_data.nr
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (unsigned)number, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog program = {sizeof(code) / sizeof(code[0]), code};
    return (int)syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, flags, &program);
}

static void *filter_sibling(void *argument) {
    (void)argument;
    // Busy in system calls the whole time: the filter reaches it between two of them.
    while (!atomic_load(&filter_sibling_quit))
        if (syscall(SYS_getppid) < 0 && errno == EPERM) atomic_store(&filter_sibling_denied, 1);
    return NULL;
}

static void check_seccomp_reach(void) {
    pid_t pid = fork();
    if (pid == 0) {
        pthread_t sibling;
        if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) || pthread_create(&sibling, NULL, filter_sibling, NULL)) _exit(2);
        struct timespec pause_ = {0, 20000000};
        nanosleep(&pause_, NULL);
        if (deny_call(SYS_getppid, SECCOMP_FILTER_FLAG_TSYNC)) _exit(3);
        if (syscall(SYS_getppid) != -1 || errno != EPERM) _exit(4);
        for (int i = 0; i < 500 && !atomic_load(&filter_sibling_denied); ++i) nanosleep(&pause_, NULL);
        atomic_store(&filter_sibling_quit, 1);
        pthread_join(sibling, NULL);
        if (!atomic_load(&filter_sibling_denied)) _exit(5);
        pid_t child = fork(); // a fork child has the filter
        if (child == 0) _exit(syscall(SYS_getppid) == -1 && errno == EPERM ? 0 : 6);
        int status = 0;
        if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status)) _exit(7);
        child = vfork(); // a vfork child's own filter is not its parent's
        if (child == 0) _exit(deny_call(SYS_getuid, 0) ? 8 : syscall(SYS_getuid) == -1 && errno == EPERM ? 0 : 9);
        if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status)) _exit(10);
        _exit(syscall(SYS_getuid) >= 0 ? 0 : 11);
    }
    int status = exit_status(pid);
    char detail[128];
    snprintf(detail, sizeof(detail), "a filter reaches a busy sibling (TSYNC) and a fork child, not a vfork child's parent (step %d)", status);
    report("seccomp-reach", status == 0, detail);
}

static void check_timers(void) {
    sigset_t blocked, mask;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGALRM);
    sigaddset(&blocked, SIGRTMIN);
    sigaddset(&blocked, SIGRTMIN + 1);
    sigprocmask(SIG_BLOCK, &blocked, &mask);
    siginfo_t info;

    // ITIMER_REAL: periodic, SIGALRM from the kernel each period; what is left, to the microsecond.
    struct itimerval every = {.it_interval = {0, 20000}, .it_value = {0, 20000}}, current;
    long started = monotonic_ms();
    int periodic = setitimer(ITIMER_REAL, &every, NULL) == 0 && wait_signal_info(SIGALRM, 2, &info) &&
                   info.si_code == SI_KERNEL && wait_signal_info(SIGALRM, 2, &info);
    long took = monotonic_ms() - started;
    report("itimer-real-periodic", periodic && took >= 30 && took < 1000, "two SIGALRMs, 20 ms apart");
    int left = getitimer(ITIMER_REAL, &current) == 0 && current.it_interval.tv_usec == 20000 &&
               current.it_value.tv_sec == 0 && current.it_value.tv_usec > 0 && current.it_value.tv_usec <= 20000;
    struct itimerval stop = {0};
    left = left && setitimer(ITIMER_REAL, &stop, &current) == 0 && current.it_interval.tv_usec == 20000 &&
           getitimer(ITIMER_REAL, &current) == 0 && !current.it_value.tv_sec && !current.it_value.tv_usec;
    report("itimer-real-get", left, "getitimer of a running and a stopped ITIMER_REAL");
    errno = 0;
    struct itimerval bad = {.it_value = {0, 1000000}};
    report("itimer-einval", setitimer(ITIMER_REAL, &bad, NULL) == -1 && errno == EINVAL, "a microsecond count of a second");
    while (wait_signal_info(SIGALRM, 0, &info)) {} // one the stop raced with

    // A POSIX timer: its signal says SI_TIMER, its id and value.
    long id = timer_make(CLOCK_MONOTONIC, SIGEV_SIGNAL, SIGRTMIN, 0x1234, 0);
    int fired = id >= 0 && timer_arm(id, 0, 10000000, 0) == 0 && wait_signal_info(SIGRTMIN, 2, &info) &&
                info.si_code == SI_TIMER && info.si_value.sival_int == 0x1234 && info.si_timerid == id &&
                info.si_overrun == 0;
    report("posix-timer-signal", fired, "SI_TIMER, si_timerid and si_value");
    struct itimerspec spec;
    report("posix-timer-oneshot", syscall(SYS_timer_gettime, id, &spec) == 0 && !spec.it_value.tv_sec &&
                                      !spec.it_value.tv_nsec, "a one-shot timer that fired is stopped");

    // Overruns: a 1 ms timer whose signal waits 60 ms is posted once, and counts what it missed.
    int overrun = timer_arm(id, 0, 1000000, 1000000) == 0;
    usleep(60000);
    overrun = overrun && wait_signal_info(SIGRTMIN, 2, &info) && info.si_overrun > 10 &&
              syscall(SYS_timer_getoverrun, id) == info.si_overrun;
    // Stopped: one it posted since may still show in sigpending, but Linux drops it when taken.
    timer_arm(id, 0, 0, 0);
    report("posix-timer-overrun", overrun && !wait_signal_info(SIGRTMIN, 0, &info), "one signal, si_overrun the rest");

    // timer_delete: no more expiries; the id is no timer then.
    timer_arm(id, 0, 5000000, 0);
    errno = 0;
    int deleted = syscall(SYS_timer_delete, id) == 0 && !wait_signal_info(SIGRTMIN, 0, &info);
    usleep(20000);
    deleted = deleted && !wait_signal_info(SIGRTMIN, 0, &info) && syscall(SYS_timer_delete, id) == -1 && errno == EINVAL;
    report("posix-timer-delete", deleted, "a deleted timer fires no more, and is EINVAL");

    // SIGEV_NONE: no signal, the time left counts down.
    long quiet = timer_make(CLOCK_MONOTONIC, SIGEV_NONE, 0, 0, 0);
    int none = quiet >= 0 && timer_arm(quiet, 0, 500000000, 0) == 0 &&
               syscall(SYS_timer_gettime, quiet, &spec) == 0 && spec.it_value.tv_sec == 0 && spec.it_value.tv_nsec > 0;
    syscall(SYS_timer_delete, quiet);
    report("posix-timer-none", none, "SIGEV_NONE counts down");

    // Absolute on CLOCK_REALTIME, to this thread (SIGEV_THREAD_ID).
    long mine = timer_make(CLOCK_REALTIME, SIGEV_THREAD_ID, SIGRTMIN + 1, 7, (int32_t)syscall(SYS_gettid));
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    long when = (now.tv_sec * 1000000000L + now.tv_nsec) + 20000000;
    int threaded = mine >= 0 && timer_arm(mine, TIMER_ABSTIME, when, 0) == 0 && wait_signal_info(SIGRTMIN + 1, 2, &info) &&
                   info.si_value.sival_int == 7;
    syscall(SYS_timer_delete, mine);
    report("posix-timer-thread-absolute", threaded, "TIMER_ABSTIME on CLOCK_REALTIME, SIGEV_THREAD_ID");
    errno = 0;
    report("posix-timer-bad-thread", timer_make(CLOCK_MONOTONIC, SIGEV_THREAD_ID, SIGRTMIN, 0, 999999) == -1 && errno == EINVAL,
           "SIGEV_THREAD_ID of no thread of the process");
    errno = 0;
    report("posix-timer-bad-clock", timer_make(CLOCK_MONOTONIC_RAW, SIGEV_SIGNAL, SIGRTMIN, 0, 0) == -1 && errno == EOPNOTSUPP,
           "CLOCK_MONOTONIC_RAW has no timers");

    // fork: the child has no timers; execve keeps ITIMER_REAL and ends the POSIX timers.
    long kept = timer_make(CLOCK_MONOTONIC, SIGEV_SIGNAL, SIGRTMIN, 0, 0);
    struct itimerval long_one = {.it_value = {30, 0}};
    setitimer(ITIMER_REAL, &long_one, NULL);
    timer_arm(kept, 0, 30000000000L, 0);
    pid_t pid = fork();
    if (pid == 0) {
        struct itimerval seen;
        struct itimerspec gone;
        errno = 0;
        int empty = getitimer(ITIMER_REAL, &seen) == 0 && !seen.it_value.tv_sec && !seen.it_value.tv_usec &&
                    syscall(SYS_timer_gettime, kept, &gone) == -1 && errno == EINVAL;
        _exit(empty ? 0 : 1);
    }
    report("timers-fork", exit_status(pid) == 0, "a fork child has none of its parent's timers");
    char *again[] = {"smoke", "itimer-exec", NULL};
    pid = fork();
    if (pid == 0) {
        setitimer(ITIMER_REAL, &long_one, NULL);
        timer_make(CLOCK_MONOTONIC, SIGEV_SIGNAL, SIGRTMIN, 0, 0);
        execve("/proc/self/exe", again, environ);
        _exit(2);
    }
    report("timers-exec", exit_status(pid) == 0, "execve keeps ITIMER_REAL, ends the POSIX timers");
    // A vfork child is a process of its own (CLONE_VM | CLONE_VFORK, no CLONE_THREAD): timers of its
    // own, none of its parent's, kept across its execve, its parent's left as they were.
    struct itimerval parents = {.it_value = {40, 0}}, after;
    setitimer(ITIMER_REAL, &parents, NULL);
    pid = vfork();
    if (pid == 0) {
        struct itimerval none;
        if (getitimer(ITIMER_REAL, &none) || none.it_value.tv_sec || none.it_value.tv_usec) _exit(3);
        if (setitimer(ITIMER_REAL, &long_one, NULL)) _exit(4);
        execve("/proc/self/exe", again, environ);
        _exit(2);
    }
    int own = exit_status(pid) == 0;
    report("timers-vfork", own && !getitimer(ITIMER_REAL, &after) && after.it_value.tv_sec > 30,
           "a vfork child has timers of its own, which its execve keeps; its parent's stay");
    setitimer(ITIMER_REAL, &(struct itimerval){0}, NULL);
    // Its timer's signal is its own: SIGALRM's default action ends the child, not its parent.
    pid = vfork();
    if (pid == 0) {
        struct itimerval soon = {.it_value = {0, 20000}};
        // Its dispositions and mask are its own copies of its parent's (no CLONE_SIGHAND).
        signal(SIGALRM, SIG_DFL);
        sigset_t alarm_only;
        sigemptyset(&alarm_only);
        sigaddset(&alarm_only, SIGALRM);
        sigprocmask(SIG_UNBLOCK, &alarm_only, NULL);
        setitimer(ITIMER_REAL, &soon, NULL);
        for (;;) pause();
    }
    int status = 0;
    report("timers-vfork-signal", waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGALRM,
           "a vfork child's ITIMER_REAL ends it with SIGALRM");
    // A vfork child's running timers end with it: none fires in the parent, whose thread it ran on.
    vfork_alarms = 0;
    signal(SIGALRM, count_vfork_alarm);
    pid = vfork();
    if (pid == 0) {
        struct itimerval often = {.it_interval = {0, 1000}, .it_value = {0, 1000}};
        signal(SIGALRM, SIG_IGN); // the child's own copy of the dispositions
        setitimer(ITIMER_REAL, &often, NULL);
        struct timespec start, now;
        clock_gettime(CLOCK_MONOTONIC, &start);
        do clock_gettime(CLOCK_MONOTONIC, &now);
        while ((now.tv_sec - start.tv_sec) * 1000000000L + now.tv_nsec - start.tv_nsec < 20000000L);
        _exit(0);
    }
    int ended = exit_status(pid) == 0;
    struct itimerval remains;
    nanosleep(&(struct timespec){0, 30000000}, NULL);
    report("timers-vfork-exit",
           ended && !getitimer(ITIMER_REAL, &remains) && !remains.it_value.tv_sec && !remains.it_value.tv_usec && !vfork_alarms,
           "a vfork child's timers end with it");
    signal(SIGALRM, SIG_DFL);
    setitimer(ITIMER_REAL, &stop, NULL);
    syscall(SYS_timer_delete, kept);
    while (wait_signal_info(SIGRTMIN, 0, &info)) {}
    sigprocmask(SIG_SETMASK, &mask, NULL);
}

// F_SETLEASE and F_GETLEASE (core/instance/lease.h): which opens a lease allows, and how another process's
// open breaks it: the holder gets SIGIO, or the F_SETSIG signal with si_code POLL_MSG and the
// descriptor, and the opener waits until the holder lets go (or fails at once with O_NONBLOCK).
static void check_leases(void) {
    const char *shared = getenv("SMOKE_SHARED_DIR");
    char base[PATH_MAX], path[PATH_MAX + 8];
    snprintf(base, sizeof(base), "%s/smoke-lease.XXXXXX", shared && *shared ? shared : "/tmp");
    if (!mkdtemp(base)) {
        report("lease-directory", 0, "mkdtemp below the shared directory");
        return;
    }
    snprintf(path, sizeof(path), "%s/file", base);
    close(open(path, O_WRONLY | O_CREAT, 0600));
    int rt = SIGRTMIN + 4;
    sigset_t io, mask;
    sigemptyset(&io);
    sigaddset(&io, SIGIO);
    sigaddset(&io, rt);
    sigprocmask(SIG_BLOCK, &io, &mask);
    struct timespec patience = {5, 0};
    siginfo_t info;

    // A read lease: set, read back, removed; it takes the description's owner when it has none,
    // and removing it clears the owner. A read open does not break it; a write open does.
    int reader = open(path, O_RDONLY);
    int set = fcntl(reader, F_SETLEASE, F_RDLCK) == 0 && fcntl(reader, F_GETLEASE) == F_RDLCK &&
              fcntl(reader, F_GETOWN) == getpid();
    int readers_welcome = in_child(open_for_reading, path) && fcntl(reader, F_GETLEASE) == F_RDLCK;
    int writer_refused = in_child(open_refused_now, path);
    int signal = sigtimedwait(&io, &info, &patience);
    int pending = fcntl(reader, F_GETLEASE) == F_UNLCK; // what it must become
    int removed = fcntl(reader, F_SETLEASE, F_UNLCK) == 0 && fcntl(reader, F_GETOWN) == 0;
    errno = 0;
    int none = fcntl(reader, F_SETLEASE, F_UNLCK) == -1 && errno == EAGAIN;
    report("lease-read", set && readers_welcome && removed && none, "F_SETLEASE F_RDLCK, F_GETLEASE, F_UNLCK");
    report("lease-read-break", writer_refused && signal == SIGIO && info.si_code == SI_KERNEL && pending,
           "a write open breaks a read lease with SIGIO");
    drain_signals(&io);

    // A write lease needs the description to be the file's only one; a read lease, a file that
    // nothing has open for writing.
    int writer = open(path, O_RDWR);
    errno = 0;
    int busy = fcntl(writer, F_SETLEASE, F_WRLCK) == -1 && errno == EAGAIN;
    errno = 0;
    int written = fcntl(writer, F_SETLEASE, F_RDLCK) == -1 && errno == EAGAIN;
    close(reader);
    int alone = fcntl(writer, F_SETLEASE, F_WRLCK) == 0 && fcntl(writer, F_GETLEASE) == F_WRLCK;
    report("lease-write", busy && written && alone, "F_SETLEASE F_WRLCK with and without other opens");

    // A read open breaks it too, to a read lease, with the F_SETSIG signal naming the descriptor;
    // a blocking open waits until the holder removes it.
    int sig = fcntl(writer, F_SETSIG, rt) == 0;
    int reader_refused = in_child(open_read_refused_now, path);
    signal = sigtimedwait(&io, &info, &patience);
    int downgrading = fcntl(writer, F_GETLEASE) == F_RDLCK;
    report("lease-write-break",
           sig && reader_refused && signal == rt && info.si_code == POLL_MSG && info.si_fd == writer && downgrading,
           "a read open breaks a write lease with the F_SETSIG signal");
    pid_t pid = fork();
    if (pid == 0) _exit(open(path, O_RDONLY) >= 0 ? 0 : 1);
    sleep_ms(300);
    int blocked = waitpid(pid, NULL, WNOHANG) == 0;
    int let_go = fcntl(writer, F_SETLEASE, F_UNLCK) == 0;
    report("lease-wait", blocked && let_go && exit_status(pid) == 0, "an open waits for the holder to let go");
    close(writer);
    drain_signals(&io);
    sigprocmask(SIG_SETMASK, &mask, NULL);

    char text[32] = "";
    int time_file = open("/proc/sys/fs/lease-break-time", O_RDONLY);
    ssize_t got = time_file >= 0 ? read(time_file, text, sizeof(text) - 1) : -1;
    if (time_file >= 0) close(time_file);
    report("lease-break-time", got > 0 && atoi(text) > 0, "/proc/sys/fs/lease-break-time");
    unlink(path);
    rmdir(base);
}

// ---- Errors Linux reports -----------------------------------------------------------------------

static volatile sig_atomic_t resethand_signal;
static void on_resethand(int signal, siginfo_t *info, void *context) {
    (void)info;
    (void)context;
    resethand_signal = signal;
}

// Whether madvise(MADV_DONTNEED) refuses [at, at + size) as locked memory (EINVAL), the mark
// mlock and mlockall leave; 1 locked, 0 not, -1 another answer.
static int locked_at(void *at, size_t size) {
    errno = 0;
    if (!madvise(at, size, MADV_DONTNEED)) return 0;
    return errno == EINVAL ? 1 : -1;
}

// mlock, munlock, mlock2, mlockall and munlockall mark and unmark memory as MAP_LOCKED does
// (msync03's EBUSY, madvise's EINVAL); MCL_FUTURE marks what is mapped later; a fork child has
// none of it (Linux drops VM_LOCKED and the future flag in the child).
static void check_mlock(size_t page) {
    unsigned char *area = mmap(NULL, 3 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (area == MAP_FAILED) {
        report("mlock", 0, "mmap");
        return;
    }
    // A range that starts inside a page takes the whole page; its neighbours stay as they were.
    int range = locked_at(area + page, page) == 0 && mlock(area + page + 10, 5) == 0 &&
                locked_at(area + page, page) == 1 && locked_at(area, page) == 0 &&
                locked_at(area + 2 * page, page) == 0;
    errno = 0;
    range = range && msync(area + page, page, MS_INVALIDATE) == -1 && errno == EBUSY;
    range = range && munlock(area, 3 * page) == 0 && locked_at(area + page, page) == 0;
    range = range && syscall(SYS_mlock2, area, page, 1 /* MLOCK_ONFAULT */) == 0 && locked_at(area, page) == 1 &&
            munlock(area, page) == 0;
    errno = 0;
    range = range && syscall(SYS_mlock2, area, page, 2) == -1 && errno == EINVAL;
    munmap(area + 2 * page, page);
    errno = 0;
    range = range && mlock(area + page, 2 * page) == -1 && errno == ENOMEM;
    errno = 0;
    range = range && munlock(area + 2 * page, page) == -1 && errno == ENOMEM;
    report("mlock", range, "mlock and munlock mark, and unmark, whole pages");

    errno = 0;
    int all = mlockall(0) == -1 && errno == EINVAL;
    errno = 0;
    all = all && mlockall(4 /* MCL_ONFAULT */) == -1 && errno == EINVAL;
    // MCL_FUTURE alone leaves what is mapped now; what is mapped after it is locked.
    all = all && mlockall(MCL_FUTURE) == 0 && locked_at(area, page) == 0;
    unsigned char *later = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    all = all && later != MAP_FAILED && locked_at(later, page) == 1;
    fflush(stdout);
    pid_t child = fork();
    if (child == 0) {
        unsigned char *own = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        _exit(locked_at(later, page) == 0 && own != MAP_FAILED && locked_at(own, page) == 0 ? 0 : 1);
    }
    int status = -1;
    all = all && child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    // MCL_CURRENT locks the whole process: more than RLIMIT_MEMLOCK lets an ordinary user (a CI
    // runner's 8 MiB, a dynamic program's) is ENOMEM, as Linux's mlockall says.
    errno = 0;
    int current = all ? mlockall(MCL_CURRENT) : -1;
    struct rlimit memlock;
    unsigned char *after = MAP_FAILED;
    if (all && current == -1 && errno == ENOMEM && !getrlimit(RLIMIT_MEMLOCK, &memlock) &&
        memlock.rlim_cur != RLIM_INFINITY) {
        printf("skip mlockall-current: more than RLIMIT_MEMLOCK (%llu bytes) to lock\n",
               (unsigned long long)memlock.rlim_cur);
    } else {
        all = all && current == 0 && locked_at(area, page) == 1;
        after = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        all = all && after != MAP_FAILED && locked_at(after, page) == 0; // MCL_CURRENT alone ends MCL_FUTURE
    }
    all = all && munlockall() == 0 && locked_at(area, page) == 0 && locked_at(later, page) == 0;
    report("mlockall", all, "mlockall and munlockall, MCL_FUTURE and a fork child");
    if (later != MAP_FAILED) munmap(later, page);
    if (after != MAP_FAILED) munmap(after, page);
    munmap(area, 2 * page);
}

// What LTP's sigaction01, msync03, recv01, recvfrom01, send01, sendto01 and listen01 ask.
static void check_errors(void) {
    // SA_RESETHAND resets the handler on delivery and keeps the flags.
    struct sigaction action = {.sa_sigaction = on_resethand, .sa_flags = SA_SIGINFO | SA_RESETHAND}, now;
    sigemptyset(&action.sa_mask);
    int handled = sigaction(SIGUSR1, &action, NULL) == 0 && raise(SIGUSR1) == 0 && resethand_signal == SIGUSR1 &&
                  sigaction(SIGUSR1, NULL, &now) == 0 && now.sa_handler == SIG_DFL &&
                  (now.sa_flags & SA_SIGINFO) && (now.sa_flags & SA_RESETHAND);
    report("sigaction-resethand", handled, "SA_RESETHAND kept SA_SIGINFO and reset the handler");
    signal(SIGUSR1, SIG_DFL);

    // msync(MS_INVALIDATE) on locked memory is EBUSY.
    long page = sysconf(_SC_PAGESIZE);
    void *locked = mmap(NULL, (size_t)page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_LOCKED, -1, 0);
    if (locked == MAP_FAILED) {
        printf("skip msync-locked: MAP_LOCKED refused (errno %d)\n", errno);
    } else {
        errno = 0;
        int busy = msync(locked, (size_t)page, MS_INVALIDATE) == -1 && errno == EBUSY;
        report("msync-locked", busy && msync(locked, (size_t)page, MS_SYNC) == 0, "msync(MS_INVALIDATE) EBUSY");
        munmap(locked, (size_t)page);
    }
    check_mlock((size_t)page);

    // A socket call on a file that is not a socket is ENOTSOCK.
    int null = open("/dev/null", O_RDWR);
    char byte = 0;
    int notsock = null >= 0;
    errno = 0;
    notsock = notsock && recv(null, &byte, 1, 0) == -1 && errno == ENOTSOCK;
    errno = 0;
    notsock = notsock && send(null, &byte, 1, 0) == -1 && errno == ENOTSOCK;
    errno = 0;
    notsock = notsock && sendto(null, &byte, 1, 0, NULL, 0) == -1 && errno == ENOTSOCK;
    errno = 0;
    notsock = notsock && listen(null, 1) == -1 && errno == ENOTSOCK;
    close(null);
    report("socket-notsock", notsock, "recv, send, sendto and listen on /dev/null");

    // Without urgent data, recv(MSG_OOB) is EINVAL at once; an empty error queue is EAGAIN.
    int pair[2];
    tcp_pair(pair);
    errno = 0;
    int oob = recv(pair[0], &byte, 1, MSG_OOB) == -1 && errno == EINVAL;
    errno = 0;
    int queue = recv(pair[0], &byte, 1, MSG_ERRQUEUE) == -1 && errno == EAGAIN;
    report("recv-oob-errqueue", oob && queue, "recv MSG_OOB EINVAL, MSG_ERRQUEUE EAGAIN");
    close(pair[0]);
    close(pair[1]);
}

// ---- Signals to threads that compute, and execve with threads ---------------------------------

// A few seconds of computing: a signal that is not delivered by then fails the check.
static const unsigned long long spin_limit = 4000000000ull;

static volatile sig_atomic_t spin_stop, spinning;
static volatile pthread_t stopped_on;

static void on_stop(int signal) {
    (void)signal;
    stopped_on = pthread_self();
    spin_stop = 1;
}

// Computes without a system call until a signal handler stops it: whether it was stopped.
static void *spin(void *unblock) {
    if (unblock) block(SIGUSR2, SIG_UNBLOCK);
    spinning = 1;
    unsigned long long round = 0;
    while (!spin_stop && round < spin_limit) ++round;
    return (void *)(intptr_t)(spin_stop != 0);
}

static void wait_until_spinning(void) {
    while (!spinning) sched_yield();
    sleep_ms(20); // into its loop
}

// A blocked read on a pipe nobody writes to until later, with SIGUSR2 let in: what it returned.
typedef struct {
    int fd;
    ssize_t result;
    int error;
} BlockedRead;

static void *read_with_signal(void *argument) {
    BlockedRead *request = argument;
    block(SIGUSR2, SIG_UNBLOCK);
    char byte;
    spinning = 1;
    request->result = read(request->fd, &byte, 1);
    request->error = errno;
    return NULL;
}

static void check_kicks(void) {
    struct sigaction action = {.sa_handler = on_stop};
    sigemptyset(&action.sa_mask);
    sigaction(SIGUSR1, &action, NULL);
    sigaction(SIGUSR2, &action, NULL);

    // pthread_kill to a thread in a computation loop: its handler runs while it computes.
    pthread_t thread;
    void *stopped = NULL;
    spin_stop = spinning = 0;
    int started = !pthread_create(&thread, NULL, spin, NULL);
    if (started) wait_until_spinning();
    int sent = started && !pthread_kill(thread, SIGUSR1);
    if (started) pthread_join(thread, &stopped);
    report("kick-pthread-kill", sent && stopped && pthread_equal(stopped_on, thread),
           "the computing thread did not take its signal");

    // A process-directed signal that the main thread blocks goes to the computing thread that does not.
    block(SIGUSR2, SIG_BLOCK);
    spin_stop = spinning = 0;
    stopped = NULL;
    started = !pthread_create(&thread, NULL, spin, (void *)1);
    if (started) wait_until_spinning();
    sent = started && !kill(getpid(), SIGUSR2);
    if (started) pthread_join(thread, &stopped);
    sigset_t pending;
    sigpending(&pending);
    int left = sigismember(&pending, SIGUSR2);
    block(SIGUSR2, SIG_UNBLOCK);
    report("kick-process-signal", sent && stopped && !left && pthread_equal(stopped_on, thread),
           "the process-directed signal was not passed on to the computing thread");

    // The same for a thread that waits in a host call: the signal interrupts its read.
    int ends[2];
    if (pipe(ends)) ends[0] = ends[1] = -1;
    block(SIGUSR2, SIG_BLOCK);
    spin_stop = spinning = 0;
    BlockedRead request = {.fd = ends[0]};
    started = !pthread_create(&thread, NULL, read_with_signal, &request);
    if (started) wait_until_spinning();
    sent = started && !kill(getpid(), SIGUSR2);
    sleep_ms(200);
    if (write(ends[1], "x", 1) != 1) sent = 0; // the read ends anyway
    if (started) pthread_join(thread, NULL);
    block(SIGUSR2, SIG_UNBLOCK);
    report("kick-blocked-reader", sent && spin_stop && request.result == -1 && request.error == EINTR,
           "the process-directed signal did not interrupt the waiting thread");
    close(ends[0]);
    close(ends[1]);
    signal(SIGUSR1, SIG_DFL);
    signal(SIGUSR2, SIG_DFL);
}

// What a child process exits with, waiting `seconds` at most; -2 when it did not end in time.
static int exit_status_within(pid_t pid, int seconds) {
    for (int waited = 0; pid > 0 && waited < seconds * 100; ++waited) {
        int status;
        pid_t ended = waitpid(pid, &status, WNOHANG);
        if (ended == pid) return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        if (ended < 0) return -1;
        sleep_ms(10);
    }
    if (pid > 0) {
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
    }
    return -2;
}

static void *spin_forever(void *argument) {
    (void)argument;
    for (volatile unsigned long long round = 0;; ++round) {}
    return NULL;
}

static void *wait_in_read(void *argument) {
    (void)argument;
    int ends[2];
    char byte;
    if (pipe(ends)) return NULL;
    return (void *)(intptr_t)read(ends[0], &byte, 1);
}

static void *sleep_forever(void *argument) {
    (void)argument;
    for (;;) sleep(1000);
    return NULL;
}

static void *exec_child(void *argument) {
    (void)argument;
    char *child[] = {"smoke", "child", "threads", NULL};
    execve("/proc/self/exe", child, environ);
    return NULL;
}

// In a child process: threads that compute, wait in a read and sleep, then execve from the main
// thread or from another thread. The new program prints "child threads" and exits with 3 when
// its thread is the process's first (run_child).
static _Noreturn void exec_with_threads(int from_thread) {
    pthread_t thread;
    pthread_create(&thread, NULL, spin_forever, NULL);
    pthread_create(&thread, NULL, wait_in_read, NULL);
    pthread_create(&thread, NULL, sleep_forever, NULL);
    sleep_ms(30);
    if (from_thread) {
        pthread_create(&thread, NULL, exec_child, NULL);
        pthread_join(thread, NULL);
    } else {
        exec_child(NULL);
    }
    _exit(1);
}

static void check_exec_threads(void) {
    for (int from_thread = 0; from_thread <= 1; ++from_thread) {
        fflush(NULL);
        pid_t pid = fork();
        if (pid == 0) exec_with_threads(from_thread);
        report(from_thread ? "execve-threads-from-thread" : "execve-threads", exit_status_within(pid, 10) == 3,
               "execve did not replace a process with several threads");
    }
}

// ---- Faults and traps -------------------------------------------------------------------------------

static sigjmp_buf fault_escape;
static volatile sig_atomic_t fault_signal, fault_code;
static volatile uintptr_t fault_address;

static void on_fault_escape(int signal, siginfo_t *info, void *context) {
    (void)context;
    fault_signal = signal;
    fault_code = info->si_code;
    fault_address = (uintptr_t)info->si_addr;
    siglongjmp(fault_escape, 1);
}

static void on_fault_record(int signal, siginfo_t *info, void *context) {
    (void)context;
    fault_signal = signal;
    fault_code = info->si_code;
    caught += 1;
}

// Runs `fault` with a handler for `signal` that jumps back out: whether the handler ran, and the
// mask is as before.
static int escaped_from(int signal, void (*fault)(void)) {
    catch_with(signal, on_fault_escape, 0);
    fault_signal = fault_code = 0;
    fault_address = 0;
    int escaped = 0;
    if (sigsetjmp(fault_escape, 1)) escaped = 1;
    else fault();
    sigset_t mask;
    sigprocmask(SIG_SETMASK, NULL, &mask);
    signal_reset(signal);
    return escaped && fault_signal == signal && !sigismember(&mask, signal);
}

static void segv(void) { *(volatile int *)16 = 1; }
static void divide_by_zero(void) {
    volatile int dividend = 7, zero = 0;
    volatile int quotient = dividend / zero;
    (void)quotient;
}
static void illegal(void) { __asm__ volatile("ud2"); }

// The red zone: the 128 bytes below RSP that code may keep data in without moving RSP, which a
// signal frame must leave alone (Linux puts the frame below them). redzone_probe(kind) fills the
// red zone with a pattern, raises a signal whose handler returns (kind 0: INT3, SIGTRAP; 1: UD2,
// SIGILL; 2: an AVX2 instruction, SIGILL where the guest's CPU lacks AVX2), and returns how many
// of its 16 words are still the pattern. A SIGILL handler resumes at redzone_resume.
int redzone_probe(int kind);
extern const char redzone_ud2[], redzone_avx2[], redzone_resume[];
__asm__(".text\n"
        ".globl redzone_probe\n"
        ".type redzone_probe, @function\n"
        "redzone_probe:\n"
        "    movabs $0x5a5a5a5a00000000, %rdx\n"
        "    mov $1, %ecx\n"
        "1:  lea (%rdx,%rcx), %rax\n"
        "    mov %rcx, %r8\n"
        "    neg %r8\n"
        "    mov %rax, (%rsp,%r8,8)\n"
        "    inc %ecx\n"
        "    cmp $16, %ecx\n"
        "    jbe 1b\n"
        "    cmp $1, %edi\n"
        "    je redzone_ud2\n"
        "    ja redzone_avx2\n"
        "    int3\n"
        "    jmp redzone_resume\n"
        ".globl redzone_ud2\n"
        "redzone_ud2:\n"
        "    ud2\n"
        ".globl redzone_avx2\n"
        "redzone_avx2:\n"
        "    vpaddd %ymm1, %ymm0, %ymm0\n"
        ".globl redzone_resume\n"
        "redzone_resume:\n"
        "    xor %eax, %eax\n"
        "    mov $1, %ecx\n"
        "2:  lea (%rdx,%rcx), %r9\n"
        "    mov %rcx, %r8\n"
        "    neg %r8\n"
        "    cmp %r9, (%rsp,%r8,8)\n"
        "    jne 3f\n"
        "    inc %eax\n"
        "3:  inc %ecx\n"
        "    cmp $16, %ecx\n"
        "    jbe 2b\n"
        "    ret\n"
        ".size redzone_probe, . - redzone_probe\n");

// What the red zone handler saw: the signal, si_code, si_addr and the interrupted RIP.
static volatile uintptr_t redzone_address, redzone_rip;

static void on_redzone_signal(int signal, siginfo_t *info, void *context) {
    ucontext_t *uc = context;
    fault_signal = signal;
    fault_code = info->si_code;
    redzone_address = (uintptr_t)info->si_addr;
    redzone_rip = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
    if (signal == SIGILL) uc->uc_mcontext.gregs[REG_RIP] = (greg_t)(uintptr_t)redzone_resume;
}

// redzone_probe(kind) with its signal handled: the words of the red zone kept, or -1 when the
// signal was not the one expected at `at` (SIGILL) or did not come.
static int redzone_kept(int kind, int signal, const char *at) {
    catch_with(signal, on_redzone_signal, 0);
    fault_signal = fault_code = 0;
    redzone_address = redzone_rip = 0;
    int kept = redzone_probe(kind);
    signal_reset(signal);
    if (fault_signal != signal) return -1;
    if (signal == SIGILL && (fault_code != ILL_ILLOPN || redzone_address != (uintptr_t)at ||
                             redzone_rip != (uintptr_t)at))
        return -1;
    return kept;
}

// ---- The instance broker (refactor/13-broker.md) --------------------------------------------------

// The workers' test-only ioctls (runtime/core/guest.h), which --debug test-hooks turns on in the
// Linux worker and the Windows engine-test build has: a descriptor's host handle, and a handle
// another process of the instance holds, imported through the broker.
enum { TEST_HOST_HANDLE = 0x564d4901, TEST_IMPORT = 0x564d4902 };
typedef struct {
    int32_t pid, reserved;
    int64_t handle;
} TestImport;

static void check_broker(void) {
    // A process imports the host handle of a file its sibling holds, and reads through it from
    // where the sibling's offset is: the same open file.
    const char *hooks = getenv("SMOKE_TEST_HOOKS"), *shared = getenv("SMOKE_SHARED_DIR");
    int required = hooks && !strcmp(hooks, "1");
    // A name of its own, as for the other files: the pid is the instance's, 1 in every instance,
    // and the directory is the host's, which every test running at the same time shares.
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/smoke-broker.XXXXXX", shared && *shared ? shared : "/tmp");
    int file = mkstemp(path);
    int written = file >= 0 && write(file, "sibling's file", 14) == 14;
    if (file >= 0) close(file);
    int told[2], finish[2];
    if (pipe(told) || pipe(finish)) told[0] = told[1] = finish[0] = finish[1] = -1;
    pid_t holder = fork();
    if (holder == 0) {
        int fd = open(path, O_RDONLY);
        long handle = fd >= 0 && lseek(fd, 10, SEEK_SET) == 10 ? ioctl(fd, TEST_HOST_HANDLE) : -1;
        TestImport message = {.pid = getpid(), .reserved = handle < 0 ? errno : 0, .handle = handle};
        char byte;
        _exit(write(told[1], &message, sizeof(message)) == sizeof(message) && read(finish[0], &byte, 1) == 1 ? 0 : 1);
    }
    TestImport source = {.handle = -1};
    int received = read(told[0], &source, sizeof(source)) == sizeof(source);
    if (received && source.handle < 0 && (source.reserved == ENOTTY || source.reserved == EINVAL) && !required) {
        printf("skip broker-import: no test hooks\n");
    } else {
        pid_t importer = fork();
        if (importer == 0) {
            TestImport request = {.pid = source.pid, .handle = source.handle};
            int fd = ioctl(0, TEST_IMPORT, &request);
            char text[8] = {0};
            _exit(fd < 0 ? 2 : read(fd, text, sizeof(text) - 1) == 4 && !strcmp(text, "file") ? 0 : 3);
        }
        int imported = exit_status(importer);
        // A process outside the instance's table: refused.
        TestImport unknown = {.pid = 4242, .handle = source.handle};
        errno = 0;
        int refused = ioctl(0, TEST_IMPORT, &unknown) == -1 && errno == ESRCH;
        report("broker-import", written && received && source.handle >= 0 && imported == 0 && refused,
               "a sibling's host handle");
    }
    if (write(finish[1], "x", 1) != 1) report("broker-finish", 0, "the holder");
    exit_status(holder);
    unlink(path);
    close(told[0]), close(told[1]), close(finish[0]), close(finish[1]);

    // An orphan that ends abnormally, after the process that started it is gone, is reported to
    // the process that adopted it (here a subreaper, so that the check means the same on a host).
    prctl(PR_SET_CHILD_SUBREAPER, 1);
    if (pipe(told)) told[0] = told[1] = -1;
    pid_t parent = fork();
    if (parent == 0) {
        pid_t orphan = fork();
        if (orphan == 0) {
            pid_t first = getppid();
            for (int tries = 0; tries < 1000 && getppid() == first; ++tries) sleep_ms(5);
            kill(getpid(), SIGKILL);
            _exit(1);
        }
        _exit(write(told[1], &orphan, sizeof(orphan)) == sizeof(orphan) ? 0 : 1);
    }
    pid_t orphan = -1;
    int parent_status = exit_status(parent);
    int known = read(told[0], &orphan, sizeof(orphan)) == sizeof(orphan);
    report("broker-orphan", parent_status == 0 && known && exit_status_within(orphan, 10) == 128 + SIGKILL,
           "an adopted orphan's abnormal end");
    prctl(PR_SET_CHILD_SUBREAPER, 0);
    close(told[0]), close(told[1]);
}

static void check_faults(void) {
    report("fault-sigsegv", escaped_from(SIGSEGV, segv) && fault_code == SEGV_MAPERR && fault_address == 16,
           "the SIGSEGV handler did not run with the fault's address");
    report("fault-sigfpe", escaped_from(SIGFPE, divide_by_zero) && fault_code == FPE_INTDIV, "SIGFPE handler");
    report("fault-sigill", escaped_from(SIGILL, illegal) && fault_code == ILL_ILLOPN, "SIGILL handler");

    // A trap: its handler returns past the instruction.
    catch_with(SIGTRAP, on_fault_record, 0);
    caught = fault_signal = 0;
    __asm__ volatile("int3");
    report("fault-sigtrap", caught == 1 && fault_signal == SIGTRAP, "SIGTRAP handler");
    signal_reset(SIGTRAP);

    // Handlers that return, the instruction skipped for SIGILL: the red zone is as it was.
    report("fault-redzone-sigtrap", redzone_kept(0, SIGTRAP, NULL) == 16,
           "the SIGTRAP frame overwrote the red zone below RSP");
    report("fault-redzone-sigill", redzone_kept(1, SIGILL, redzone_ud2) == 16,
           "the SIGILL frame overwrote the red zone, or SIGILL was not at the instruction");

    // The same signals sent by a process reach their handlers as sent signals.
    catch_with(SIGSEGV, on_fault_record, 0);
    caught = fault_signal = 0;
    raise(SIGSEGV);
    report("fault-sent-sigsegv", caught == 1 && fault_signal == SIGSEGV && fault_code == SI_TKILL,
           "a SIGSEGV sent with tgkill did not reach its handler");
    signal_reset(SIGSEGV);
}

// A sparse memfd mapped shared, whole: nothing is held until the program touches a page through
// the mapping, as Linux's shmem allocates a page on its first fault. On Windows the object's section
// commits the page touched (core/fs/tmpfs.c, kernel_tmpfs_touch), and st_blocks is what the host says
// it holds, so 8 means that one page and no other: mmap committed nothing. Past the end of the file
// a touch is SIGBUS; once the file grows there, a touch holds the page.
static volatile char *sparse_touched;
static void touch_sparse(void) { *sparse_touched = 1; }

static void check_sparse_mappings(void) {
    const off_t size = (off_t)1 << 30, at = size - (1 << 20) + 100, page = at & ~(off_t)4095;
    int sparse = (int)syscall(SYS_memfd_create, "smoke-sparse-map", 0);
    char *map = sparse >= 0 && ftruncate(sparse, size) == 0
              ? mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, sparse, 0) : MAP_FAILED;
    int mapped = map != MAP_FAILED;
    if (mapped) map[at] = 'm';
    struct stat status;
    // Before any page is read through the mapping: Linux maps its zero page for a read, which
    // st_blocks does not count, where Windows commits the page read.
    report("memfd-sparse-map-blocks", mapped && fstat(sparse, &status) == 0 && status.st_blocks == 8 &&
                                      lseek(sparse, 0, SEEK_DATA) == page && lseek(sparse, page, SEEK_HOLE) == page + 4096,
           "a write through the mapping did not hold that one page alone");
    char byte = 0;
    int zero = mapped && map[0] == 0 && map[page - 4096] == 0 && map[at - 1] == 0 && map[size - 1] == 0;
    report("memfd-sparse-map-read", zero && pread(sparse, &byte, 1, at) == 1 && byte == 'm',
           "the pages not written do not read as zero through the mapping, or the byte does not read back");
    if (mapped) munmap(map, (size_t)size);
    if (sparse >= 0) close(sparse);

    // A page of the mapping past the end of the file (its last page whole) is SIGBUS, BUS_ADRERR at
    // the address; once the file grows over it, a touch holds it and reads zero.
    int small = (int)syscall(SYS_memfd_create, "smoke-sparse-grow", 0);
    char *grown = small >= 0 && ftruncate(small, 4096 + 100) == 0
                ? mmap(NULL, 4 * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, small, 0) : MAP_FAILED;
    int ok = grown != MAP_FAILED;
    if (ok) grown[4096 + 99] = 'e';
    sparse_touched = ok ? grown + 2 * 4096 + 8 : NULL;
    report("memfd-sparse-map-sigbus", ok && escaped_from(SIGBUS, touch_sparse) && fault_code == BUS_ADRERR &&
                                      fault_address == (uintptr_t)sparse_touched,
           "a touch past the end of the file was not SIGBUS at its address");
    // A system call's copy from or to such a page is EFAULT, as Linux's copy that finds no page of
    // the file there, and the program goes on.
    int pipes[2] = {-1, -1};
    int piped = ok && pipe(pipes) == 0;
    errno = 0;
    int from_past = piped && write(pipes[1], grown + 2 * 4096, 16) == -1 && errno == EFAULT;
    int filled = piped && write(pipes[1], "efault!!", 8) == 8;
    errno = 0;
    int into_past = filled && read(pipes[0], grown + 3 * 4096, 8) == -1 && errno == EFAULT;
    report("memfd-sparse-map-efault", from_past && into_past,
           "a system call's copy from or to a page past the end of the file was not EFAULT");
    if (piped) close(pipes[0]), close(pipes[1]);
    int bigger = ok && ftruncate(small, 4 * 4096) == 0;
    if (bigger) grown[3 * 4096 + 5] = 'g';
    byte = 0;
    report("memfd-sparse-map-grow", bigger && grown[2 * 4096] == 0 && grown[3 * 4096 + 4] == 0 &&
                                    pread(small, &byte, 1, 3 * 4096 + 5) == 1 && byte == 'g' && grown[4096 + 99] == 'e',
           "the pages the file grew by under the mapping do not read zero and keep what is written");
    if (ok) munmap(grown, 4 * 4096);
    if (small >= 0) close(small);
}

static int run_policed_instructions(void) {
    unsigned eax = 1, ebx, ecx = 0, edx;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
    printf("cpuid-1-ecx %#x\n", ecx);
    unsigned lo, hi, aux;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    uint64_t first = (uint64_t)hi << 32 | lo;
    __asm__ volatile("rdtscp" : "=a"(lo), "=d"(hi), "=c"(aux));
    uint64_t second = (uint64_t)hi << 32 | lo;
    printf("tsc %s\n", second >= first ? "advances" : "goes back");
    unsigned long long wide = 0;
    unsigned narrow = 0;
    unsigned char wide_ok = 0, narrow_ok = 0;
    __asm__ volatile("rdrand %0\n\tsetc %1" : "=r"(wide), "=qm"(wide_ok) : : "cc");
    __asm__ volatile("rdrand %0\n\tsetc %1" : "=r"(narrow), "=qm"(narrow_ok) : : "cc");
    printf("rdrand %s\n", wide_ok && narrow_ok ? "ready" : "not ready");
    return 0;
}

// ---- The instruction set --------------------------------------------------------------------------

// What a SIGILL handler saw: si_code, si_addr, and the interrupted RIP and RAX.
static volatile uintptr_t isa_address, isa_rip, isa_rax, isa_expected;
static volatile int isa_code;

static void on_isa_fault(int signal, siginfo_t *info, void *context) {
    (void)signal;
    const ucontext_t *uc = context;
    isa_code = info->si_code;
    isa_address = (uintptr_t)info->si_addr;
    isa_rip = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
    isa_rax = (uintptr_t)uc->uc_mcontext.gregs[REG_RAX];
    siglongjmp(fault_escape, 1);
}

// Runs one instruction of an extension (at isa_expected), with rax set to a marker just before it, and prints
// "isa NAME ran", or "isa NAME sigill" when SIGILL came at the instruction with the registers as
// they were before it (si_code ILL_ILLOPN, si_addr and RIP the instruction, rax the marker), or
// what was wrong with it.
#define ISA_CASE(name, insn, ...)                                                                          \
    do {                                                                                                   \
        if (!sigsetjmp(fault_escape, 1)) {                                                                 \
            __asm__ volatile("lea 1f(%%rip), %%rcx\n\tmov %%rcx, %0\n\tmov $0x15a15a, %%eax\n1:\t" insn       \
                             : "=m"(isa_expected) : __VA_ARGS__ : "rax", "rcx", "rdx", "xmm0", "xmm1", "memory"); \
            printf("isa %s ran\n", name);                                                                 \
        } else if (isa_code == ILL_ILLOPN && isa_address == isa_expected && isa_rip == isa_expected &&      \
                   isa_rax == 0x15a15a) {                                                                  \
            printf("isa %s sigill\n", name);                                                              \
        } else {                                                                                           \
            printf("isa %s sigill code %d address %#lx rip %#lx, expected %#lx, rax %#lx\n", name,         \
                   isa_code, (unsigned long)isa_address, (unsigned long)isa_rip,                          \
                   (unsigned long)isa_expected, (unsigned long)isa_rax);                                   \
        }                                                                                                  \
    } while (0)

static int run_isa_instructions(void) {
    catch_with(SIGILL, on_isa_fault, 0);
    uint32_t word = 0x11223344;
    ISA_CASE("avx2", "vpaddd %%ymm1, %%ymm0, %%ymm0", "r"(0));
    ISA_CASE("bmi2", "shlx %%rcx, %%rdx, %%rdx", "r"(0));
    ISA_CASE("movbe", "movbe %1, %%ecx", "m"(word));
    ISA_CASE("avx512", "vpaddd %%zmm1, %%zmm0, %%zmm0", "r"(0));
    ISA_CASE("avx512-fp16", "vaddph %%zmm1, %%zmm0, %%zmm0", "r"(0));
    unsigned long count = 0;
    __asm__ volatile("lzcnt %1, %0" : "=r"(count) : "r"(0x00f0ul) : "cc");
    printf("isa lzcnt %lu\n", count); // 56 where LZCNT is, 7 (BSR) where it is not
    // A SIGILL handler that returns past the instruction: the program goes on there, and the red
    // zone below RSP is as it was.
    int kept = redzone_kept(2, SIGILL, redzone_avx2);
    if (!fault_signal) printf("isa skip ran\n");
    else if (kept < 0)
        printf("isa skip signal %d code %d address %#lx rip %#lx, expected %#lx\n", (int)fault_signal,
               (int)fault_code, (unsigned long)redzone_address, (unsigned long)redzone_rip,
               (unsigned long)(uintptr_t)redzone_avx2);
    else printf("isa skip red zone %d\n", kept);
    return 0;
}

// ---- The signal frame's extended state ------------------------------------------------------------
//
// What a handler finds in its frame's fpstate, held against what CPUID and XGETBV say of the CPU,
// as Linux lays it out: an FXSAVE image without XSAVE; with it, an XSAVE image of the components
// XCR0 enables (AMX's tile data left out), where CPUID 0xd puts them, its size and features in
// the software bytes and FP_XSTATE_MAGIC2 after it. AT_MINSIGSTKSZ is Linux's worst case for that
// area. A register the handler changes in the frame comes back from it, YMM1's upper half too
// where the CPU has AVX. And a signal on an alternate stack of MINSIGSTKSZ (2048) bytes runs its
// handler when the frame fits, and ends the process with SIGSEGV when it does not.

enum { XSTATE_MAGIC1 = 0x46505853, XSTATE_MAGIC2 = 0x46505845, XSTATE_TILEDATA = 18 };

static void xstate_cpuid(unsigned leaf, unsigned subleaf, unsigned regs[4]) {
    __asm__ volatile("cpuid" : "=a"(regs[0]), "=b"(regs[1]), "=c"(regs[2]), "=d"(regs[3]) : "a"(leaf), "c"(subleaf));
}

static struct {
    int ran;
    unsigned long uc_flags, fpstate;
    uint32_t magic1, extended_size, xstate_size, magic2;
    uint64_t xfeatures, xstate_bv;
} xstate_seen;
static uint32_t xstate_avx_offset; // where YMM1's upper half is: CPUID 0xd.2 EBX + 16

static void on_xstate_signal(int signal, siginfo_t *info, void *context) {
    (void)signal, (void)info;
    ucontext_t *uc = context;
    unsigned char *fpstate = (unsigned char *)uc->uc_mcontext.fpregs;
    xstate_seen.ran = 1;
    xstate_seen.uc_flags = uc->uc_flags;
    xstate_seen.fpstate = (unsigned long)fpstate;
    memcpy(&xstate_seen.magic1, fpstate + 464, 4);
    memcpy(&xstate_seen.extended_size, fpstate + 468, 4);
    memcpy(&xstate_seen.xfeatures, fpstate + 472, 8);
    memcpy(&xstate_seen.xstate_size, fpstate + 480, 4);
    int xsave = xstate_seen.magic1 == XSTATE_MAGIC1;
    if (xsave) {
        memcpy(&xstate_seen.magic2, fpstate + xstate_seen.xstate_size, 4);
        memcpy(&xstate_seen.xstate_bv, fpstate + 512, 8);
    }
    // XMM1, in the legacy area, and YMM1's upper half where the frame has AVX: what sigreturn
    // loads into the registers.
    memset(fpstate + 160 + 16, 0x11, 16);
    if (xsave && (xstate_seen.xfeatures & 4)) {
        memset(fpstate + xstate_avx_offset, 0x22, 16);
        uint64_t bv = xstate_seen.xstate_bv | 4;
        memcpy(fpstate + 512, &bv, 8);
    }
}

static volatile int xstate_altstack_ran;
static void on_xstate_altstack(int signal) {
    (void)signal;
    xstate_altstack_ran = 1;
}

// A child that takes SIGUSR1 on an alternate stack of `size` bytes: 0 when the handler ran, or
// the signal that ended it.
static int xstate_altstack_child(size_t size) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (!pid) {
        // The handler may overflow the stack's bottom a little; the pages below it take that.
        static _Alignas(4096) unsigned char memory[16 * 4096];
        stack_t stack = {.ss_sp = memory + sizeof(memory) - size, .ss_size = size};
        if (sigaltstack(&stack, NULL)) _exit(2);
        struct sigaction action = {.sa_handler = on_xstate_altstack, .sa_flags = SA_ONSTACK};
        sigemptyset(&action.sa_mask);
        sigaction(SIGUSR1, &action, NULL);
        syscall(SYS_kill, getpid(), SIGUSR1);
        _exit(xstate_altstack_ran ? 0 : 3);
    }
    int status;
    if (waitpid(pid, &status, 0) != pid) return -1;
    if (WIFSIGNALED(status)) return WTERMSIG(status);
    return WEXITSTATUS(status) ? 100 + WEXITSTATUS(status) : 0;
}

static int run_xstate(void) {
    unsigned regs[4];
    xstate_cpuid(1, 0, regs);
    int osxsave = regs[2] >> 27 & 1, avx_cpu = regs[2] >> 28 & 1;
    uint64_t xcr0 = 0;
    if (osxsave) {
        uint32_t low, high;
        __asm__ volatile("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
        xcr0 = (uint64_t)high << 32 | low;
    }
    // What Linux's frame and AT_MINSIGSTKSZ are on this CPU, from CPUID alone.
    uint64_t frame_features = xcr0 & ~(UINT64_C(1) << XSTATE_TILEDATA);
    uint32_t frame_size = osxsave ? 576 : 512, all_size = frame_size;
    for (unsigned c = 2; osxsave && c < 64; ++c) {
        if (!(xcr0 >> c & 1)) continue;
        xstate_cpuid(0xd, c, regs);
        if (regs[1] + regs[0] > all_size) all_size = regs[1] + regs[0];
        if (c != XSTATE_TILEDATA && regs[1] + regs[0] > frame_size) frame_size = regs[1] + regs[0];
        if (c == 2) xstate_avx_offset = regs[1] + 16;
    }
    unsigned long min_stack = (736 + 15 + all_size + (osxsave ? 4 : 0) + 112 + 63 + 15) & ~15ul;
    unsigned long auxv = getauxval(51); // AT_MINSIGSTKSZ
    printf("xstate minsigstksz %lu\n", auxv);

    // A signal at a system call, with XMM1 and YMM1 holding a pattern: the handler looks at the
    // frame and changes them in it.
    catch_with(SIGUSR1, on_xstate_signal, 0);
    unsigned char in[32], out[32];
    memset(in, 0x5a, sizeof(in));
    memset(out, 0, sizeof(out));
    int avx = avx_cpu && osxsave && (xcr0 & 6) == 6;
    long pid = getpid();
    if (avx)
        __asm__ volatile("vmovdqu %1, %%ymm1\n\tmov %2, %%rdi\n\tmov $10, %%esi\n\tmov $62, %%eax\n\tsyscall\n\t"
                         "vmovdqu %%ymm1, %0\n\tvzeroupper"
                         : "=m"(out) : "m"(in), "r"(pid)
                         : "rax", "rcx", "rdx", "rsi", "rdi", "r11", "xmm1", "memory");
    else
        __asm__ volatile("movdqu %1, %%xmm1\n\tmov %2, %%rdi\n\tmov $10, %%esi\n\tmov $62, %%eax\n\tsyscall\n\t"
                         "movdqu %%xmm1, %0"
                         : "=m"(out) : "m"(in), "r"(pid)
                         : "rax", "rcx", "rdx", "rsi", "rdi", "r11", "xmm1", "memory");
    if (!xstate_seen.ran) {
        printf("xstate FAIL: the handler did not run\n");
        return 1;
    }
    int bad = 0;
#define XSTATE_EXPECT(what, cond)                                                                            \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            printf("xstate FAIL: %s\n", what);                                                               \
            bad = 1;                                                                                         \
        }                                                                                                    \
    } while (0)
    XSTATE_EXPECT("AT_MINSIGSTKSZ: Linux's worst case for the CPUID's XSAVE area", auxv == min_stack);
    XSTATE_EXPECT("fpstate 64-byte aligned", xstate_seen.fpstate % 64 == 0);
    XSTATE_EXPECT("UC_FP_XSTATE as XSAVE", !!(xstate_seen.uc_flags & 1) == osxsave);
    if (osxsave) {
        XSTATE_EXPECT("magic1", xstate_seen.magic1 == XSTATE_MAGIC1);
        XSTATE_EXPECT("xfeatures: XCR0 without AMX tile data", xstate_seen.xfeatures == frame_features);
        XSTATE_EXPECT("xstate_size: where CPUID ends the last component", xstate_seen.xstate_size == frame_size);
        XSTATE_EXPECT("extended_size", xstate_seen.extended_size == frame_size + 4);
        XSTATE_EXPECT("magic2 after the image", xstate_seen.magic2 == XSTATE_MAGIC2);
        XSTATE_EXPECT("xstate_bv: x87 and SSE, nothing beyond xfeatures",
                      (xstate_seen.xstate_bv & 3) == 3 && !(xstate_seen.xstate_bv & ~frame_features));
        printf("xstate xfeatures %#llx size %u\n", (unsigned long long)xstate_seen.xfeatures, xstate_seen.xstate_size);
    } else {
        XSTATE_EXPECT("no XSAVE: no magic1", xstate_seen.magic1 != XSTATE_MAGIC1);
        printf("xstate fxsave 512\n");
    }
    unsigned char want[32];
    memset(want, 0x11, 16);
    memset(want + 16, avx ? 0x22 : 0, 16);
    XSTATE_EXPECT("XMM1 from the frame", !memcmp(out, want, 16));
    if (avx) XSTATE_EXPECT("YMM1's upper half from the frame", !memcmp(out + 16, want + 16, 16));
    printf("xstate restored %s\n", avx ? "ymm" : "xmm");

    // MINSIGSTKSZ: Linux runs the handler when the frame fits, else the process ends with SIGSEGV.
    // The frame takes the fpstate (64-byte aligned below the stack's top), struct rt_sigframe
    // (440 bytes, 16-byte aligned, then 8 as after a call): it must stay above the stack's bottom.
    unsigned long need = ((frame_size + (osxsave ? 4 : 0) + 63) & ~63ul) + 448 + 8;
    int got = xstate_altstack_child(2048);
    int expected = need < 2048 ? 0 : SIGSEGV;
    XSTATE_EXPECT("a signal on a 2048-byte alternate stack", got == expected);
    printf("xstate altstack 2048 %s\n", got == 0 ? "ran" : got == SIGSEGV ? "sigsegv" : "other");
    // sigaltstack refuses less than MINSIGSTKSZ (2048) with ENOMEM, whatever AT_MINSIGSTKSZ says.
    got = xstate_altstack_child(auxv > 2048 ? auxv : 2048);
    XSTATE_EXPECT("a signal on an alternate stack of AT_MINSIGSTKSZ", got == 0);
#undef XSTATE_EXPECT
    return bad;
}

// The program a check executes: it prints "child WHAT" and exits with 3 when its thread is the
// process's first, whose tid is the pid and which a signal sent to that tid reaches (execve from a
// thread makes it so), or with 4 when not.
static int run_child(const char *what) {
    printf("child %s\n", what);
    pid_t pid = getpid();
    long tid = syscall(SYS_gettid);
    sigset_t usr1;
    sigemptyset(&usr1);
    sigaddset(&usr1, SIGUSR1);
    sigprocmask(SIG_BLOCK, &usr1, NULL);
    struct timespec now = {0};
    int taken = syscall(SYS_tgkill, pid, tid, SIGUSR1) == 0 ? sigtimedwait(&usr1, NULL, &now) : -1;
    return tid == pid && taken == SIGUSR1 ? 3 : 4;
}

// A process that starts long-lived children all the time, as Android's init starts its services:
// what a `vmia exec` hands the instance meanwhile must not stay in one of them
// (tests/linux/run.sh, exec-fork).
static int run_fork_steadily(void) {
    for (int children = 0; children < 300; ++children) {
        pid_t pid = fork();
        if (pid < 0) break;
        if (!pid) return pause();
        usleep(3000);
    }
    return pause();
}

// smoke sigchld N: N times, a child that exits at once and the parent's waitpid, after which the
// child's SIGCHLD must have reached its handler. Prints how many arrived late (after the wait
// returned) or never; exit status 0 when none did.
static int run_sigchld_race(int rounds) {
    catch_with(SIGCHLD, on_signal, SA_RESTART);
    int late = 0, missing = 0, failed = 0;
    for (int round = 0; round < rounds; ++round) {
        caught = 0;
        pid_t pid = fork();
        if (pid == 0) _exit(0);
        if (exit_status(pid) != 0) {
            ++failed;
            continue;
        }
        if (caught == 1 && caught_pid == pid) continue;
        ++late;
        for (int i = 0; i < 100000 && !caught; ++i) sched_yield();
        if (!caught) ++missing;
    }
    printf("sigchld: %d rounds, %d late (%d never arrived), %d failed waits\n", rounds, late, missing, failed);
    return late || failed;
}

// ---- What /proc shows of a thread that runs or waits ---------------------------------------------
//
// Linux shows a thread R while it runs and S only while it sleeps in an interruptible wait, so a
// signal sent once /proc shows S interrupts the wait (LTP's TST_PROCESS_STATE_WAIT; futex_wait07).

static void ignore_signal(int signal) { (void)signal; }

// Whether /proc/`pid`[/task/`tid`]/stat shows `state` at each look for a while.
static int proc_state_stays(pid_t pid, pid_t tid, char state) {
    ProcStat stat;
    for (int tries = 0; tries < 20; ++tries) {
        if (!proc_stat(pid, tid, &stat) || stat.state != state) return 0;
        sleep_ms(1);
    }
    return 1;
}

// Waits a while for /proc/`pid`[/task/`tid`]/stat to show `state`.
static int proc_task_state_becomes(pid_t pid, pid_t tid, char state) {
    ProcStat stat;
    for (int tries = 0; tries < 2000; ++tries) {
        if (proc_stat(pid, tid, &stat) && stat.state == state) return 1;
        sleep_ms(1);
    }
    return 0;
}

enum { WAIT_FUTEX, WAIT_READ, WAIT_NANOSLEEP };

// A child that spins until it is told to wait (`shared[0]`), then waits as `kind` says: it shows
// R while it spins, and S once it waits, and a SIGUSR1 sent then ends its wait with EINTR. A child
// shown S before it waits takes the signal first, then waits two seconds in vain.
static int interrupted_when_sleeping(int kind) {
    int *shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    int ends[2];
    if (shared == MAP_FAILED) return 0;
    if (pipe(ends)) {
        munmap(shared, 4096);
        return 0;
    }
    pid_t pid = fork();
    if (pid == 0) {
        struct sigaction action = {.sa_handler = ignore_signal}; // no SA_RESTART
        sigemptyset(&action.sa_mask);
        sigaction(SIGUSR1, &action, NULL);
        sigset_t usr1;
        sigemptyset(&usr1);
        sigaddset(&usr1, SIGUSR1);
        sigprocmask(SIG_UNBLOCK, &usr1, NULL);
        while (!__atomic_load_n(&shared[0], __ATOMIC_ACQUIRE)) {}
        struct timespec two = {2, 0};
        char byte;
        long result = kind == WAIT_FUTEX ? syscall(SYS_futex, &shared[1], FUTEX_WAIT, 0, &two, NULL, 0)
                      : kind == WAIT_READ ? read(ends[0], &byte, 1)
                                          : nanosleep(&two, NULL);
        _exit(result == -1 && errno == EINTR ? 0 : 1);
    }
    int running = pid > 0 && proc_state_stays(pid, 0, 'R');
    __atomic_store_n(&shared[0], 1, __ATOMIC_RELEASE);
    int sleeping = pid > 0 && proc_task_state_becomes(pid, 0, 'S');
    if (pid > 0) kill(pid, SIGUSR1);
    int interrupted = exit_status_within(pid, 5) == 0;
    close(ends[0]);
    close(ends[1]);
    munmap(shared, 4096);
    if (!running || !sleeping || !interrupted)
        printf("    wait %d: running %d, sleeping %d, interrupted %d\n", kind, running, sleeping, interrupted);
    return running && sleeping && interrupted;
}

static void *spin_until_told(void *argument) {
    int *shared = argument;
    __atomic_store_n(&shared[1], (int)syscall(SYS_gettid), __ATOMIC_RELEASE);
    while (!__atomic_load_n(&shared[0], __ATOMIC_ACQUIRE)) {}
    return NULL;
}

static void check_proc_wait_states(void) {
    static const struct {
        int kind;
        const char *name;
    } waits[] = {{WAIT_FUTEX, "proc-state-futex"}, {WAIT_READ, "proc-state-read"}, {WAIT_NANOSLEEP, "proc-state-nanosleep"}};
    for (size_t index = 0; index < sizeof(waits) / sizeof(waits[0]); ++index) {
        int ok = 1;
        for (int round = 0; round < 10 && ok; ++round) ok = interrupted_when_sleeping(waits[index].kind);
        report(waits[index].name, ok, "R while spinning, S once waiting, and a signal then interrupts the wait");
    }

    // A process shows its first thread's state: here it waits, while another thread spins.
    int *shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    int ends[2];
    if (shared == MAP_FAILED || pipe(ends)) {
        report("proc-state-threads", 0, "no shared memory or pipe");
        return;
    }
    pid_t pid = fork();
    if (pid == 0) {
        pthread_t spinner;
        char byte;
        if (pthread_create(&spinner, NULL, spin_until_told, shared)) _exit(1);
        int got = read(ends[0], &byte, 1) == 1;
        __atomic_store_n(&shared[0], 1, __ATOMIC_RELEASE);
        pthread_join(spinner, NULL);
        _exit(got ? 0 : 1);
    }
    pid_t spinner = 0;
    for (int tries = 0; tries < 2000 && !(spinner = __atomic_load_n(&shared[1], __ATOMIC_ACQUIRE)); ++tries) sleep_ms(1);
    int ok = pid > 0 && spinner > 0 && proc_task_state_becomes(pid, 0, 'S') && proc_task_state_becomes(pid, pid, 'S') &&
             proc_state_stays(pid, spinner, 'R') && proc_state_stays(pid, 0, 'S');
    char status[1024], path[64];
    snprintf(path, sizeof(path), "/proc/%d/status", pid);
    ssize_t length = read_all(path, status, sizeof(status) - 1);
    status[length > 0 ? length : 0] = 0;
    report("proc-state-threads", ok && strstr(status, "\nState:\tS (sleeping)\n"),
           "the process shows its waiting first thread, the spinning thread R");
    int written = write(ends[1], "x", 1) == 1;
    report("proc-state-threads-exit", written && exit_status_within(pid, 5) == 0, "the child did not end");
    close(ends[0]);
    close(ends[1]);
    munmap(shared, 4096);
}

// ---- Core dumps ----------------------------------------------------------------------------------
//
// A signal whose default action dumps core sets the core dump bit of the wait status when the
// process may dump (RLIMIT_CORE of a page at least, PR_SET_DUMPABLE 1): LTP's kill11. On the host
// the core files go to a directory of the test's own, which it removes.

static char core_directory[64];

static void remove_cores(void) {
    DIR *directory = opendir(core_directory);
    struct dirent *entry;
    while (directory && (entry = readdir(directory))) {
        if (strncmp(entry->d_name, "core", 4)) continue;
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s", core_directory, entry->d_name);
        unlink(path);
    }
    if (directory) closedir(directory);
}

// A child with RLIMIT_CORE `limit` and dumpability `dumpable` ends of `signal`: its parent sends
// it, or (`itself`) the child takes a fault (SIGSEGV) or aborts. Its wait status, or -1.
static int core_status(int signal, rlim_t limit, int dumpable, int itself) {
    int ready[2];
    if (pipe(ready)) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        close(ready[0]);
        sigset_t one;
        sigemptyset(&one);
        sigaddset(&one, signal);
        sigprocmask(SIG_UNBLOCK, &one, NULL);
        struct sigaction action = {.sa_handler = SIG_DFL};
        sigaction(signal, &action, NULL);
        struct rlimit core;
        if (getrlimit(RLIMIT_CORE, &core) || limit > core.rlim_max) _exit(1);
        core.rlim_cur = limit;
        if (chdir(core_directory) || setrlimit(RLIMIT_CORE, &core) || prctl(PR_SET_DUMPABLE, dumpable, 0, 0, 0)) _exit(1);
        if (itself && signal == SIGSEGV) *(volatile int *)8 = 1;
        if (itself) abort();
        if (write(ready[1], "r", 1) != 1) _exit(1);
        for (;;) pause();
    }
    close(ready[1]);
    char byte;
    int ready_to_die = pid > 0 && (itself || read(ready[0], &byte, 1) == 1);
    close(ready[0]);
    if (pid > 0 && !itself) kill(pid, ready_to_die ? signal : SIGKILL);
    int status = -1;
    if (pid > 0 && waitpid(pid, &status, 0) != pid) status = -1;
    remove_cores();
    return ready_to_die ? status : -1;
}

static int killed_with_core(int status, int signal, int core) {
    int ok = status != -1 && WIFSIGNALED(status) && WTERMSIG(status) == signal && !WCOREDUMP(status) == !core;
    if (!ok) printf("    signal %d, core %d: wait status %#x\n", signal, core, (unsigned)status);
    return ok;
}

static void check_core_dumps(void) {
    // A pipe as the host's core_pattern decides on its own whether a core is dumped.
    char pattern[256] = {0};
    if (read_all("/proc/sys/kernel/core_pattern", pattern, sizeof(pattern) - 1) > 0 && pattern[0] == '|') {
        report("core-dump", 1, "skipped: the host's core_pattern is a pipe");
        return;
    }
    snprintf(core_directory, sizeof(core_directory), "/tmp/smoke-core-XXXXXX");
    if (!mkdtemp(core_directory)) {
        report("core-dump", 0, "no directory for core files");
        return;
    }
    static const int dumping[] = {SIGQUIT, SIGILL, SIGTRAP, SIGABRT, SIGBUS, SIGFPE, SIGSEGV, SIGXCPU, SIGXFSZ, SIGSYS};
    static const int ending[] = {SIGHUP, SIGINT, SIGKILL, SIGUSR1, SIGTERM, SIGALRM};
    enum { LIMIT = 1024 * 1024 };
    int ok = 1;
    for (size_t index = 0; index < sizeof(dumping) / sizeof(dumping[0]); ++index)
        ok = killed_with_core(core_status(dumping[index], LIMIT, 1, 0), dumping[index], 1) && ok;
    report("core-dump-signals", ok, "a signal that dumps core reports no core dump");
    ok = 1;
    for (size_t index = 0; index < sizeof(ending) / sizeof(ending[0]); ++index)
        ok = killed_with_core(core_status(ending[index], LIMIT, 1, 0), ending[index], 0) && ok;
    report("core-dump-other-signals", ok, "a signal that dumps no core reports a core dump");
    report("core-dump-fault", killed_with_core(core_status(SIGSEGV, LIMIT, 1, 1), SIGSEGV, 1), "a fault dumps no core");
    report("core-dump-abort", killed_with_core(core_status(SIGABRT, LIMIT, 1, 1), SIGABRT, 1), "abort dumps no core");
    report("core-dump-no-limit", killed_with_core(core_status(SIGQUIT, 0, 1, 0), SIGQUIT, 0), "RLIMIT_CORE 0 dumps");
    report("core-dump-small-limit", killed_with_core(core_status(SIGQUIT, 1000, 1, 0), SIGQUIT, 0),
           "an RLIMIT_CORE below a page dumps");
    report("core-dump-not-dumpable", killed_with_core(core_status(SIGQUIT, LIMIT, 0, 0), SIGQUIT, 0),
           "a process that is not dumpable dumps");

    // The limit and the dumpability, as the process reads them back; a fork child keeps both, and
    // execve keeps the limit and makes the process dumpable again.
    pid_t pid = fork();
    if (pid == 0) {
        struct rlimit core, read_back;
        if (getrlimit(RLIMIT_CORE, &core) || core.rlim_max < LIMIT) _exit(2);
        struct rlimit inverted = {2, 1};
        if (setrlimit(RLIMIT_CORE, &inverted) == 0 || errno != EINVAL) _exit(3);
        core.rlim_cur = LIMIT;
        if (setrlimit(RLIMIT_CORE, &core) || getrlimit(RLIMIT_CORE, &read_back) || read_back.rlim_cur != LIMIT ||
            read_back.rlim_max != core.rlim_max)
            _exit(4);
        if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) || prctl(PR_GET_DUMPABLE, 0, 0, 0, 0) != 0) _exit(5);
        if (prctl(PR_SET_DUMPABLE, 2, 0, 0, 0) == 0 || errno != EINVAL) _exit(6);
        pid_t grandchild = fork();
        if (grandchild == 0)
            _exit(prctl(PR_GET_DUMPABLE, 0, 0, 0, 0) == 0 && !getrlimit(RLIMIT_CORE, &read_back) &&
                          read_back.rlim_cur == LIMIT
                      ? 0
                      : 1);
        if (exit_status(grandchild) != 0) _exit(7);
        if (chdir(core_directory)) _exit(8);
        sigset_t quit;
        sigemptyset(&quit);
        sigaddset(&quit, SIGQUIT);
        sigprocmask(SIG_UNBLOCK, &quit, NULL);
        signal(SIGQUIT, SIG_DFL);
        char *pause_argv[] = {"smoke", "pause", NULL};
        execve("/proc/self/exe", pause_argv, environ);
        _exit(9);
    }
    int execed = 0;
    for (int tries = 0; pid > 0 && tries < 200 && !execed; ++tries) {
        char cmdline[64], path[64];
        snprintf(path, sizeof(path), "/proc/%d/cmdline", pid);
        execed = read_all(path, cmdline, sizeof(cmdline)) == 12 && !memcmp(cmdline, "smoke\0pause\0", 12);
        if (!execed) sleep_ms(10);
    }
    int paused = execed && proc_task_state_becomes(pid, 0, 'S');
    if (pid > 0) kill(pid, paused ? SIGQUIT : SIGKILL);
    int status = -1;
    if (pid > 0 && waitpid(pid, &status, 0) != pid) status = -1;
    remove_cores();
    if (!paused && status != -1 && WIFEXITED(status)) printf("    the child exited with %d\n", WEXITSTATUS(status));
    report("core-dump-limits", paused && killed_with_core(status, SIGQUIT, 1),
           "the limit and dumpability, across fork and execve");
    rmdir(core_directory);
}

// smoke stdio: fstat of the three standard streams, whatever the worker was given (a host file,
// a pipe, a terminal), as Python's start checks them. Prints "stdio ok" or what failed, to stderr
// too when stdout cannot be looked at.
// A program built at a fixed address (ET_EXEC) changes its own image as a C library's start does
// (RELRO: a page of its data made read-only after relocation) and grows its heap with brk, which
// starts past its image. Prints PASSED. Built position-dependent, its image is where the program
// says, as Linux puts it on every host, so that a snapshot of it restores on any of them.
static char fixed_image_page[2 * 4096] __attribute__((aligned(4096))) = {1};

static int run_fixed_image(void) {
    uintptr_t page = (uintptr_t)fixed_image_page;
    int ok = mprotect((void *)page, 4096, PROT_READ) == 0 && fixed_image_page[0] == 1 &&
             mprotect((void *)page, 4096, PROT_READ | PROT_WRITE) == 0;
    if (ok) fixed_image_page[0] = 2;
    // brk itself: musl's sbrk only answers where the break is.
    uintptr_t start = (uintptr_t)syscall(SYS_brk, 0), end = start + (1 << 20);
    ok = ok && (uintptr_t)syscall(SYS_brk, end) == end;
    if (ok) ((char *)end)[-1] = 1;
    printf(ok ? "PASSED\n" : "FAILED (errno %d)\n", errno);
    return !ok;
}

static int run_stdio(void) {
    char message[256] = "";
    size_t used = 0;
    for (int fd = 0; fd < 3; ++fd) {
        struct stat status;
        if (fstat(fd, &status) == 0) continue;
        int length = snprintf(message + used, sizeof(message) - used, "stdio: fstat %d: errno %d\n", fd, errno);
        if (length > 0 && (size_t)length < sizeof(message) - used) used += (size_t)length;
    }
    if (!used) strcpy(message, "stdio ok\n");
    if (write(1, message, strlen(message)) < 0 || used) (void)!write(2, message, strlen(message));
    return used != 0;
}

// ---- Vector registers across system calls (`smoke vectors`) ---------------------------------------
//
// The worker answers some calls without saving the guest's vector registers (getpid and gettid:
// runtime/core/syscall_fast.h) and the rest with them saved; signals are delivered at either. Each
// round loads every vector register the CPU has (XMM0-15, their YMM upper halves with AVX, and
// ZMM0-31 with AVX-512F) with a pattern, makes a run of one system call, and stores them back;
// another thread meanwhile sends the round's thread SIGUSR1, whose handler sets every vector
// register to all ones. What a round stores must be what it loaded.

#define VECTOR_FILL(load) ".irp i,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15\n\t" load "\n\t.endr\n\t"
#define VECTOR_FILL32(load)                                                                            \
    ".irp i,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31\n\t" \
    load "\n\t.endr\n\t"
// smoke_vector_LEVEL(number, count, in, out): `count` system calls `number` with the registers
// loaded from `in` (64 bytes a register), then stored to `out` (SYSCALL changes RCX).
#define VECTOR_ROUND(name, fill, load, store, end)                                                     \
    __asm__(".text\n\t.globl " #name "\n\t.type " #name ",@function\n" #name ":\n\t"                   \
            "mov %rdx, %r8\n\tmov %rcx, %r9\n\t" fill(load) "1:\n\tmov %rdi, %rax\n\tsyscall\n\tdec %rsi\n\tjnz 1b\n\t"   \
            fill(store) end "ret\n\t.size " #name ", .-" #name "\n\t.previous");
VECTOR_ROUND(smoke_vector_xmm, VECTOR_FILL, "movdqu \\i*64(%r8), %xmm\\i", "movdqu %xmm\\i, \\i*64(%r9)", "")
VECTOR_ROUND(smoke_vector_ymm, VECTOR_FILL, "vmovdqu \\i*64(%r8), %ymm\\i", "vmovdqu %ymm\\i, \\i*64(%r9)",
             "vzeroupper\n\t")
VECTOR_ROUND(smoke_vector_zmm, VECTOR_FILL32, "vmovdqu64 \\i*64(%r8), %zmm\\i", "vmovdqu64 %zmm\\i, \\i*64(%r9)",
             "vzeroupper\n\t")
void smoke_vector_xmm(long number, long count, const void *in, void *out);
void smoke_vector_ymm(long number, long count, const void *in, void *out);
void smoke_vector_zmm(long number, long count, const void *in, void *out);
// smoke_vector_clobber_LEVEL(): every register of the level set to all ones.
#define VECTOR_CLOBBER(name, fill, insn, end)                                                          \
    __asm__(".text\n\t.globl " #name "\n\t.type " #name ",@function\n" #name ":\n\t" fill(insn) end   \
            "ret\n\t.size " #name ", .-" #name "\n\t.previous");
VECTOR_CLOBBER(smoke_vector_clobber_xmm, VECTOR_FILL, "pcmpeqd %xmm\\i, %xmm\\i", "")
VECTOR_CLOBBER(smoke_vector_clobber_ymm, VECTOR_FILL, "vpcmpeqd %ymm\\i, %ymm\\i, %ymm\\i", "vzeroupper\n\t")
VECTOR_CLOBBER(smoke_vector_clobber_zmm, VECTOR_FILL32, "vpternlogd $0xff, %zmm\\i, %zmm\\i, %zmm\\i",
               "vzeroupper\n\t")
void smoke_vector_clobber_xmm(void);
void smoke_vector_clobber_ymm(void);
void smoke_vector_clobber_zmm(void);

static int vector_level; // 0: XMM, 1: YMM, 2: ZMM
static volatile int vector_signals;
static volatile int vector_done;

static void on_vector_signal(int signal) {
    (void)signal;
    ++vector_signals;
    if (vector_level == 2) smoke_vector_clobber_zmm();
    else if (vector_level == 1) smoke_vector_clobber_ymm();
    else smoke_vector_clobber_xmm();
}

static volatile long vector_sender_tid;

static void *vector_sender(void *target) {
    vector_sender_tid = syscall(SYS_gettid);
    while (!vector_done) {
        pthread_kill(*(pthread_t *)target, SIGUSR1);
        sched_yield();
    }
    return NULL;
}

// Rounds of system call `number` for about `ms` milliseconds, with SIGUSR1 arriving when
// `signals`; the number of rounds whose registers came back wrong.
static int vector_rounds(long number, int signals, long ms) {
    static unsigned char in[32][64] __attribute__((aligned(64))), out[32][64] __attribute__((aligned(64)));
    pthread_t self = pthread_self(), sender;
    vector_done = 0;
    if (signals && pthread_create(&sender, NULL, vector_sender, &self)) return -1;
    int bad = 0;
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (unsigned round = 0;; ++round) {
        for (unsigned r = 0; r < 32; ++r)
            for (unsigned b = 0; b < 64; ++b) in[r][b] = (unsigned char)(round * 131 + r * 17 + b);
        memset(out, 0, sizeof(out));
        size_t bytes = vector_level == 2 ? 64 : vector_level == 1 ? 32 : 16;
        unsigned registers = vector_level == 2 ? 32 : 16;
        if (vector_level == 2) smoke_vector_zmm(number, 64, in, out);
        else if (vector_level == 1) smoke_vector_ymm(number, 64, in, out);
        else smoke_vector_xmm(number, 64, in, out);
        for (unsigned r = 0; r < registers; ++r)
            if (memcmp(in[r], out[r], bytes)) {
                if (!bad) printf("vectors FAIL: call %ld round %u register %u\n", number, round, r);
                ++bad;
                break;
            }
        clock_gettime(CLOCK_MONOTONIC, &now);
        if ((now.tv_sec - start.tv_sec) * 1000 + (now.tv_nsec - start.tv_nsec) / 1000000 >= ms) break;
    }
    vector_done = 1;
    if (signals) pthread_join(sender, NULL);
    return bad;
}

// The stack pointer's own arithmetic and reads of it as a value, which a guest window translates
// apart (runtime/arch/window.h: RSP holds the host's address there); each result is the CPU's,
// whatever the stack's address. Prints "stack-pointer NAME VALUE" of each one that differs from
// it, and "stack-pointer ok" when none does.
static int run_stack_pointer(void) {
    uint64_t v[10];
    // Below the red zone first: the compiler may keep something there.
    __asm__ volatile(
        "sub $128, %%rsp\n\t"
        // push 42; sub rsp, 8; lea rsp, [rsp+8]; pop: 42.
        "push $42\n\t"
        "sub $8, %%rsp\n\t"
        "lea 8(%%rsp), %%rsp\n\t"
        "pop %%rax\n\t"
        "mov %%rax, 0(%%rdi)\n\t"
        // lea rsp, [rsp-0x1000] (disp32), and [rsp+rcx*8+disp8] back up: 0x1000 down, 0x1000 up.
        "mov %%rsp, %%rbx\n\t"
        "lea -0x1000(%%rsp), %%rsp\n\t"
        "mov %%rsp, %%rax\n\t"
        "mov $0x1fe, %%rcx\n\t"
        "lea 16(%%rsp,%%rcx,8), %%rsp\n\t"
        "sub %%rax, %%rbx\n\t"
        "mov %%rbx, 8(%%rdi)\n\t"
        "mov %%rsp, %%rbx\n\t"
        "sub %%rax, %%rbx\n\t"
        "mov %%rbx, 16(%%rdi)\n\t"
        // lea rsp, [rsp+rcx] (mod 00), lea rsp, [rsp], and [rsp+rcx+8] back: where it was.
        "mov %%rsp, %%rbx\n\t"
        "mov $-0x40, %%rcx\n\t"
        "lea (%%rsp,%%rcx), %%rsp\n\t"
        "lea (%%rsp), %%rsp\n\t"
        "neg %%rcx\n\t"
        "push $9\n\t"
        "lea 8(%%rsp,%%rcx), %%rsp\n\t"
        "sub %%rsp, %%rbx\n\t"
        "mov %%rbx, 24(%%rdi)\n\t"
        // lea r, [rsp]: the guest's address of the top of the stack, which reads what push wrote.
        "push $7\n\t"
        "lea (%%rsp), %%rax\n\t"
        "mov (%%rax), %%rcx\n\t"
        "lea 8(%%rsp), %%rsp\n\t"
        "mov %%rcx, 32(%%rdi)\n\t"
        // and rsp, -16 as glibc aligns its stack: 16-aligned.
        "mov %%rsp, %%rbx\n\t"
        "sub $8, %%rsp\n\t"
        "and $-16, %%rsp\n\t"
        "mov %%rsp, %%rax\n\t"
        "mov %%rbx, %%rsp\n\t"
        "and $15, %%rax\n\t"
        "mov %%rax, 40(%%rdi)\n\t"
        // lea rsp, [rbp-disp] after mov rbp, rsp, and leave: the frame and back.
        "push %%rbp\n\t"
        "mov %%rsp, %%rbp\n\t"
        "push $11\n\t"
        "sub $40, %%rsp\n\t"
        "lea -8(%%rbp), %%rsp\n\t"
        "pop %%rax\n\t"
        "push %%rax\n\t"
        "leave\n\t"
        "mov %%rax, 48(%%rdi)\n\t"
        // xchg rsp, r twice and cmove rsp, r: a stack that push and pop use, and 64 down.
        "mov %%rsp, %%rbx\n\t"
        "lea -64(%%rsp), %%rdx\n\t"
        "xchg %%rsp, %%rdx\n\t"
        "push $13\n\t"
        "pop %%rcx\n\t"
        "xchg %%rdx, %%rsp\n\t"
        "cmp %%rax, %%rax\n\t"
        "cmove %%rdx, %%rsp\n\t"
        "cmovne %%rbx, %%rsp\n\t"
        "mov %%rbx, %%rax\n\t"
        "sub %%rsp, %%rax\n\t"
        "add %%rcx, %%rax\n\t"
        "mov %%rbx, %%rsp\n\t"
        "mov %%rax, 56(%%rdi)\n\t"
        // lea rsp, [rsp+r8+disp32].
        "mov %%rsp, %%rbx\n\t"
        "mov $-0x2000, %%r8\n\t"
        "lea 0x1000(%%rsp,%%r8), %%rsp\n\t"
        "push $17\n\t"
        "pop %%rcx\n\t"
        "lea 0x1000(%%rsp), %%rsp\n\t"
        "sub %%rsp, %%rbx\n\t"
        "add %%rcx, %%rbx\n\t"
        "mov %%rbx, 64(%%rdi)\n\t"
        // call and ret around lea rsp, [rsp+8] and back.
        "call 1f\n\t"
        "jmp 2f\n\t"
        "1: lea 8(%%rsp), %%rsp\n\t"
        "lea -8(%%rsp), %%rsp\n\t"
        "ret\n\t"
        "2: movq $19, 72(%%rdi)\n\t"
        "add $128, %%rsp\n\t"
        :
        : "D"(v)
        : "rax", "rbx", "rcx", "rdx", "r8", "memory", "cc");
    static const uint64_t expected[10] = {42, 0x1000, 0x1000, 0, 7, 0, 11, 64 + 13, 17, 19};
    static const char *const names[10] = {"lea-pop", "lea-disp32", "lea-index", "lea-index-mod0", "lea-value",
                                          "and-align", "leave", "xchg-cmov", "lea-r8", "call-ret"};
    int bad = 0;
    for (int i = 0; i < 10; ++i)
        if (v[i] != expected[i]) printf("stack-pointer %s %#llx\n", names[i], (unsigned long long)v[i]), bad = 1;
    if (!bad) printf("stack-pointer ok\n");
    return bad;
}

static int run_vector_calls(void) {
    unsigned regs[4];
    xstate_cpuid(1, 0, regs);
    int osxsave = regs[2] >> 27 & 1, avx = regs[2] >> 28 & 1;
    uint64_t xcr0 = 0;
    if (osxsave) {
        uint32_t low, high;
        __asm__ volatile("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
        xcr0 = (uint64_t)high << 32 | low;
    }
    xstate_cpuid(7, 0, regs);
    int avx512f = regs[1] >> 16 & 1;
    vector_level = avx512f && (xcr0 & 0xe6) == 0xe6 ? 2 : avx && (xcr0 & 6) == 6 ? 1 : 0;
    struct sigaction action = {.sa_handler = on_vector_signal};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGUSR1, &action, NULL)) return 1;
    int bad = 0;
    // getpid and gettid (answered without a save), getppid (with one).
    const long calls[] = {SYS_getpid, SYS_gettid, SYS_getppid};
    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); ++i) {
        bad += vector_rounds(calls[i], 0, 50) != 0;
        bad += vector_rounds(calls[i], 1, 200) != 0;
    }
    if (!vector_signals) {
        printf("vectors FAIL: no signal arrived\n");
        bad = 1;
    }
    // What the calls answer: a fork child's pid is what fork returned, its tid its pid; another
    // thread's tid is not the process's pid.
    int pipe_fds[2];
    if (pipe(pipe_fds)) return 1;
    pid_t child = fork();
    if (child == 0) {
        long ids[2] = {syscall(SYS_getpid), syscall(SYS_gettid)};
        _exit(write(pipe_fds[1], ids, sizeof(ids)) == sizeof(ids) ? 0 : 1);
    }
    long ids[2] = {0, 0};
    int status;
    if (child < 0 || read(pipe_fds[0], ids, sizeof(ids)) != sizeof(ids) || waitpid(child, &status, 0) != child ||
        ids[0] != child || ids[1] != child) {
        printf("vectors FAIL: fork child's ids %ld %ld, fork returned %d\n", ids[0], ids[1], (int)child);
        bad = 1;
    }
    close(pipe_fds[0]);
    close(pipe_fds[1]);
    if (syscall(SYS_gettid) != getpid() || syscall(SYS_getpid) != getpid() || vector_sender_tid == getpid() ||
        vector_sender_tid <= 0) {
        printf("vectors FAIL: the main thread's ids\n");
        bad = 1;
    }
    printf("vectors %s %d\n", vector_level == 2 ? "zmm" : vector_level == 1 ? "ymm" : "xmm", bad);
    return bad != 0;
}

int main(int argc, char **argv) {
    // A line as each check reports it, so that the output of a run that hangs ends where it hung.
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc == 2 && !strcmp(argv[1], "proc-filesystems")) {
        check_proc_filesystems();
        return failures != 0;
    }
    if (argc == 3 && !strcmp(argv[1], "exit")) return atoi(argv[2]);
    // The FIFOs and sockets of another guest user, alone (tests/linux/run.sh, special-refused-root:
    // a root the host refuses the worker's user).
    if (argc == 2 && !strcmp(argv[1], "special-files")) {
        check_special_files();
        print_verdict();
        return failures != 0;
    }
    if (argc == 2 && !strcmp(argv[1], "stdio")) return run_stdio();
    if (argc == 2 && !strcmp(argv[1], "fixed-image")) return run_fixed_image();
    if (argc == 3 && !strcmp(argv[1], "sigchld")) return run_sigchld_race(atoi(argv[2]));
    if (argc == 2 && !strcmp(argv[1], "isa")) return run_isa_instructions();
    if (argc == 2 && !strcmp(argv[1], "xstate")) return run_xstate();
    if (argc == 2 && !strcmp(argv[1], "vectors")) return run_vector_calls();
    if (argc == 2 && !strcmp(argv[1], "stack-pointer")) return run_stack_pointer();
    if (argc == 2 && !strcmp(argv[1], "insn")) return run_policed_instructions();
    if (argc == 3 && !strcmp(argv[1], "child")) return run_child(argv[2]);
    if (argc == 2 && !strcmp(argv[1], "pause")) return pause();
    if (argc == 2 && !strcmp(argv[1], "fork-steadily")) return run_fork_steadily();
    if (argc == 2 && !strcmp(argv[1], "itimer-exec")) return run_itimer_exec();
    if (argc == 2 && !strcmp(argv[1], "mount-fork")) return run_mount_fork(argv[0]);
    if (argc == 2 && !strcmp(argv[1], "remote-waiters")) return run_remote_waiters();
    if (argc == 2 && !strcmp(argv[1], "stack-teardown")) return run_stack_teardown();
    if ((argc == 2 || argc == 3) && !strcmp(argv[1], "fork-sparse")) return run_fork_sparse(argc == 3 ? argv[2] : NULL);
    if (argc == 5 && !strcmp(argv[1], "mount-fork-child")) return run_mount_fork_child(argv[2], argv[3], argv[4]);
    if (argc == 3 && !strcmp(argv[1], "overlay-lower")) return make_overlay_lower(argv[2]);
    if (argc == 2 && !strcmp(argv[1], "overlay")) {
        check_overlay();
        return failures != 0;
    }
    if (argc == 3 && !strcmp(argv[1], "statwalk")) return statwalk(argv[2]);
    if (argc == 2 && !strcmp(argv[1], "immutable")) {
        check_immutable();
        print_verdict();
        return failures != 0;
    }
    if (argc == 2 && !strcmp(argv[1], "immutable-changed")) {
        check_immutable_changed();
        print_verdict();
        return failures != 0;
    }
    if (argc == 2 && !strcmp(argv[1], "paths")) {
        check_paths();
        print_verdict();
        return failures != 0;
    }
    if (argc == 2 && !strcmp(argv[1], "external")) {
        check_external();
        print_verdict();
        return failures != 0;
    }
    if (argc == 2 && !strcmp(argv[1], "fault")) {
        volatile int *null = NULL;
        return *null;
    }
    check_startup(argc, argv);
    check_memory();
    check_memory_high();
    check_memory_low(argv[0]);
    check_memory_private_fixed(argv[0]);
    check_code();
    check_transaction();
    check_files();
    check_filesystem();
    check_old_file_calls();
    check_listing();
    check_time();
    check_process();
    check_threads();
    check_detached_threads();
    check_processes();
    check_proc_processes();
    check_proc_wait_states();
    check_core_dumps();
    check_events();
    check_locks();
    check_leases();
    check_inherited_directories();
    check_close_range();
    check_alarm();
    check_timers();
    check_seccomp_reach();
    check_unblock_delivery();
    check_special_files();
    check_create_owner_race();
    check_shared_mappings();
    check_signals();
    check_sigchld_wnohang();
    check_sigchld_once();
    check_async_io();
    check_errors();
    check_futexes();
    check_futex_wake_signalled();
    check_terminal();
    check_kicks();
    check_exec_threads();
    check_broker();
    check_faults();
    check_sparse_mappings();
    print_verdict();
    return failures != 0;
}
