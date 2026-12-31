// Memory of a process started from a snapshot that restores map (vmia snapshot --mappable;
// runtime/refactor/11-snapshot.md): the host has the snapshot's file there, and the guest must see
// plain private memory. It fills some, prints "ready" and waits for a restore, which it sees by memory
// with MADV_WIPEONFORK reading as zero; with an argument, for a second one of a snapshot taken then.
// Each restore also adds 1 to /dev/sysgenid, in a mapping made before it and to who reads it after.

#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

enum { PAGE = 4096, PAGES = 64 };
static unsigned char data_before[PAGE * 8] __attribute__((aligned(4096)));

static unsigned char pattern(size_t i) { return (unsigned char)(i * 131 + (i >> 12) + 1); }
static void fill(unsigned char *p, size_t n) { for (size_t i = 0; i < n; ++i) p[i] = pattern(i); }
static int filled(const unsigned char *p, size_t n) { for (size_t i = 0; i < n; ++i) if (p[i] != pattern(i)) return 0; return 1; }
static int zero(const unsigned char *p, size_t n) { for (size_t i = 0; i < n; ++i) if (p[i]) return 0; return 1; }
static void check(const char *name, int ok) { printf("%s %s\n", ok ? "ok" : "FAILED", name); }
static unsigned char *anonymous(size_t pages) {
    unsigned char *p = mmap(NULL, pages * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) exit(2);
    return p;
}

static uint32_t generation(void) {
    uint32_t value = UINT32_MAX;
    int fd = open("/dev/sysgenid", O_RDONLY | O_CLOEXEC);
    if (fd < 0 || read(fd, &value, sizeof(value)) != sizeof(value)) value = UINT32_MAX;
    close(fd);
    return value;
}

static unsigned char *mark;
static void await_restore(const char *say) {
    *mark = 1;
    puts(say);
    fflush(stdout);
    while (*(volatile unsigned char *)mark) usleep(20000);
}

int main(int argc, char **argv) {
    (void)argv;
    enum { N = 9 };
    unsigned char *m[N];
    for (int i = 0; i < N; ++i) { m[i] = anonymous(PAGES); fill(m[i], PAGES * PAGE); }
    fill(data_before, sizeof(data_before));
    mprotect(m[5], PAGES * PAGE, PROT_READ);
    memset(m[8] + 3 * PAGE, 0, 5 * PAGE); // a short gap of zeroes
    memset(m[8] + 20 * PAGE, 0, 30 * PAGE); // a long one
    // As AWS-LC does (crypto/ube/vm_ube_detect.c): stat, open, map, close.
    struct stat found;
    int fd = stat("/dev/sysgenid", &found) ? -1 : open("/dev/sysgenid", O_RDONLY | O_CLOEXEC);
    volatile uint32_t *shown = mmap(NULL, sizeof(*shown), PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    check("the generation starts at 0", shown != MAP_FAILED && !*shown && !generation() && found.st_size == 4);
    mark = anonymous(1);
    madvise(mark, PAGE, MADV_WIPEONFORK);
    await_restore("ready");
    if (argc > 1) {
        m[8][0] = pattern(0); // one page of its own, the rest still in the file
        await_restore("again");
    }

    uint32_t restores = argc > 1 ? 2 : 1;
    check("each restore is a generation", *shown == restores && generation() == restores);
    int all = 1;
    for (int i = 0; i < 8; ++i) all &= filled(m[i], PAGES * PAGE);
    check("what was saved is there", all && filled(data_before, sizeof(data_before)));
    check("gaps of zeroes", filled(m[8], 3 * PAGE) && zero(m[8] + 3 * PAGE, 5 * PAGE) && zero(m[8] + 20 * PAGE, 30 * PAGE) &&
                                m[8][8 * PAGE] == pattern(8 * PAGE) && m[8][50 * PAGE + 7] == pattern(50 * PAGE + 7));
    madvise(m[0] + PAGE, 4 * PAGE, MADV_DONTNEED);
    m[0][2 * PAGE] = 9;
    check("MADV_DONTNEED", filled(m[0], PAGE) && zero(m[0] + PAGE, PAGE) && zero(m[0] + 2 * PAGE + 1, 3 * PAGE - 1) && m[0][5 * PAGE] == pattern(5 * PAGE));
    madvise(data_before + PAGE, PAGE, MADV_DONTNEED);
    check("MADV_DONTNEED of .bss", zero(data_before + PAGE, PAGE) && filled(data_before, PAGE));
    unsigned char *grown = mremap(m[1], PAGES * PAGE, 4 * PAGES * PAGE, MREMAP_MAYMOVE);
    check("mremap grows", grown != MAP_FAILED && filled(grown, PAGES * PAGE) && zero(grown + PAGES * PAGE, 3 * PAGES * PAGE));
    munmap(m[2] + 8 * PAGE, (PAGES - 8) * PAGE);
    unsigned char *in_place = mremap(m[2], 8 * PAGE, 16 * PAGE, 0);
    check("mremap grows in place", in_place == MAP_FAILED || (in_place == m[2] && filled(m[2], 8 * PAGE) && zero(m[2] + 8 * PAGE, 8 * PAGE)));
    unsigned char *to = anonymous(PAGES);
    unsigned char *moved = mremap(m[3], PAGES * PAGE, PAGES * PAGE, MREMAP_MAYMOVE | MREMAP_FIXED, to);
    check("mremap to a place", moved == to && filled(to, PAGES * PAGE));
    unsigned char *kept = mremap(m[4], PAGES * PAGE, PAGES * PAGE, MREMAP_MAYMOVE | MREMAP_DONTUNMAP, NULL);
    check("MREMAP_DONTUNMAP", kept != MAP_FAILED && filled(kept, PAGES * PAGE) && zero(m[4], PAGES * PAGE));
    madvise(m[5], PAGE, MADV_DONTNEED);
    mprotect(m[5], PAGES * PAGE, PROT_READ | PROT_WRITE);
    check("read-only memory dropped", zero(m[5], PAGE) && m[5][PAGE] == pattern(PAGE));
    pid_t pid = fork();
    if (!pid) {
        madvise(m[6], PAGE, MADV_DONTNEED);
        m[6][PAGE] = 0;
        _exit(zero(m[6], PAGE) && m[6][2 * PAGE] == pattern(2 * PAGE) ? 0 : 1);
    }
    int status = 1;
    waitpid(pid, &status, 0);
    check("a fork's child", !status && filled(m[6], PAGES * PAGE));
    madvise(m[7], PAGES * PAGE, MADV_WIPEONFORK);
    pid = fork();
    if (!pid) _exit(zero(m[7], PAGES * PAGE) ? 0 : 1);
    waitpid(pid, &status, 0);
    check("MADV_WIPEONFORK", !status && filled(m[7], PAGES * PAGE));
    madvise(m[8], PAGE, MADV_FREE);
    m[8][0] = 5;
    check("MADV_FREE", m[8][0] == 5 && (m[8][1] == pattern(1) || !m[8][1]));
    // Dropping a part leaves one mapping, which mremap takes whole; memory that allows no access moves too.
    unsigned char *whole = mremap(m[0], PAGES * PAGE, 2 * PAGES * PAGE, MREMAP_MAYMOVE);
    check("mremap after a part was dropped", whole != MAP_FAILED && zero(whole + PAGE, PAGE) && whole[6 * PAGE] == pattern(6 * PAGE) && zero(whole + PAGES * PAGE, PAGES * PAGE));
    mprotect(m[7], PAGES * PAGE, PROT_NONE);
    unsigned char *hidden = mremap(m[7], PAGES * PAGE, 2 * PAGES * PAGE, MREMAP_MAYMOVE);
    check("mremap of memory without access", hidden != MAP_FAILED && !mprotect(hidden, PAGES * PAGE, PROT_READ) && filled(hidden, PAGES * PAGE));
    puts("done");
    return 0;
}
