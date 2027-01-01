// A volume that cloudfs keeps (-v STORE:GUEST:cloudfs=SIZE), as its guest sees it: cloudfs.sh runs this
// and what happens to the instance and to the store around it.
//
//   cloudfs files DIR   what files do, up to the volume's limit (which is 16M)
//   cloudfs left DIR    what `files` left, in an instance after it
//   cloudfs write DIR   appends records until it is killed; says on stdout which are synced
//   cloudfs check DIR   that the records are whole and in order; prints the last
//   cloudfs large DIR   files larger than the volume's limit (16M), whose pieces go and come back
//   cloudfs larger DIR  what `large` left, in an instance after it
//   cloudfs churn DIR   writes blocks of such a file until it is killed; says on stdout how many are synced
//   cloudfs churned DIR that the file is as it was after one of the writes; prints how many
//   cloudfs own DIR     writes until writing fails, then checks that everything but reading does
//   cloudfs numbers DIR  every name with its file's device and inode numbers
//   cloudfs template DIR files, their `numbers`, a template of them (its name on stderr), and changes after it
//   cloudfs held DIR     holds files, a shared mapping and a lock on it as an open SQLite database does, and changes
//                        them until it runs from a snapshot; then checks that they and its memory are of one moment
//   cloudfs held-after DIR  that the files are as the restored one left them
//   cloudfs threads DIR  threads that make and cut files by path, beside others that change open files and descriptors
//   cloudfs begun DIR    that the files are as in that template, and changes one; begun-again: that they are as then
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(condition) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "cloudfs.c:%d: %s (errno %d)\n", __LINE__, #condition, errno); \
            exit(1); \
        } \
    } while (0)

static unsigned long long available(void) {
    struct statvfs status;
    CHECK(!statvfs(".", &status));
    return (unsigned long long)status.f_bavail * status.f_frsize;
}

static void put(const char *path, const char *text, int flags) {
    int fd = open(path, O_WRONLY | O_CREAT | flags, 0644);
    CHECK(fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text));
    close(fd);
}

static int holds(const char *path, const char *text) {
    char have[256];
    int fd = open(path, O_RDONLY);
    ssize_t size = fd < 0 ? -1 : read(fd, have, sizeof(have));
    close(fd);
    return size == (ssize_t)strlen(text) && !memcmp(have, text, (size_t)size);
}

static void files(void) {
    static char block[1 << 16];
    struct stat status;
    // Shrinking a file and growing it leaves zeros, and a hole.
    int fd = open("sparse", O_RDWR | O_CREAT | O_TRUNC, 0600);
    memset(block, 'a', sizeof(block));
    CHECK(fd >= 0 && write(fd, block, 50000) == 50000 && !ftruncate(fd, 15000) && !ftruncate(fd, 300000));
    CHECK(pwrite(fd, "end", 3, 299997) == 3);
    CHECK(pread(fd, block, 1, 14999) == 1 && block[0] == 'a' && pread(fd, block, 1, 20000) == 1 && !block[0]);
    close(fd);

    // Names.
    put("old", "old", O_TRUNC);
    put("new", "new", O_TRUNC);
    fd = open("old", O_RDONLY);
    char three[3];
    CHECK(!rename("new", "old") && read(fd, three, 3) == 3 && !memcmp(three, "old", 3) && holds("old", "new"));
    close(fd);
    put("old", "er", O_APPEND);
    CHECK(!link("old", "linked") && !symlink("linked", "symbolic") && !mkdir("directory", 0750));
    CHECK(!chmod("old", 0640) && holds("symbolic", "newer"));
    put("directory/inside", "in", 0);
    fd = open("empty", O_RDWR | O_CREAT, 0600);
    CHECK(fd >= 0 && write(fd, "x", 1) == 1);
    close(fd);
    fd = open("empty", O_RDONLY | O_TRUNC);
    CHECK(fd >= 0 && !fstat(fd, &status) && !status.st_size);
    close(fd);

    // Two processes share a mapping, as those of a database share its -shm.
    fd = open("mapped", O_RDWR | O_CREAT, 0600);
    CHECK(fd >= 0 && !ftruncate(fd, 32768));
    volatile int *map = mmap(NULL, 32768, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(map != MAP_FAILED);
    pid_t child = fork();
    if (!child) {
        map[5000] = 77;
        _exit(0);
    }
    int ended;
    CHECK(waitpid(child, &ended, 0) == child && !ended && map[5000] == 77 && !msync((void *)map, 32768, MS_SYNC));
    close(fd);

    // The limit, for a file that was mapped and so stays whole. A removed one counts until it is closed; what is
    // written over takes nothing.
    unsigned long long before = available();
    fd = open("big", O_RDWR | O_CREAT, 0600);
    void *keeps = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
    CHECK(keeps != MAP_FAILED);
    memset(block, 'b', sizeof(block));
    unsigned long long written = 0;
    for (;;) {
        ssize_t size = write(fd, block, sizeof(block));
        if (size < 0) break;
        written += (unsigned long long)size;
        CHECK(written <= 16 << 20);
    }
    CHECK(errno == ENOSPC && written > before - (1 << 17) && written <= before + (1 << 20));
    CHECK(pwrite(fd, block, sizeof(block), 0) == sizeof(block) && !fsync(fd));
    CHECK(!unlink("big") && !fstat(fd, &status) && !status.st_nlink && pread(fd, block, 1, 9) == 1 && block[0] == 'b');
    CHECK(open("another", O_WRONLY | O_CREAT, 0600) < 0 && errno == ENOSPC);
    munmap(keeps, 4096);
    close(fd);
    put("another", "fits", 0);
}

static void left(void) {
    static char block[300000];
    struct stat status, linked;
    int fd = open("sparse", O_RDONLY);
    CHECK(fd >= 0 && read(fd, block, sizeof(block)) == sizeof(block) && block[14999] == 'a' && !block[15000]);
    CHECK(!memcmp(block + 299997, "end", 3));
    CHECK(!stat("old", &status) && !stat("linked", &linked) && status.st_ino == linked.st_ino);
    CHECK(status.st_nlink == 2 && (status.st_mode & 07777) == 0640 && holds("symbolic", "newer"));
    CHECK(!stat("directory", &status) && (status.st_mode & 07777) == 0750 && holds("directory/inside", "in"));
    CHECK(!stat("empty", &status) && !status.st_size && holds("another", "fits") && access("big", F_OK));
    fd = open("mapped", O_RDONLY);
    int value;
    CHECK(pread(fd, &value, sizeof(value), 5000 * sizeof(value)) == sizeof(value) && value == 77);
}

// Records are 1000 bytes, the number first. Each goes to `first` and then to `second`.
enum { RECORD = 1000 };

static unsigned records(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    char record[RECORD];
    unsigned count = 0;
    ssize_t size;
    while ((size = read(fd, record, RECORD)) == RECORD) {
        CHECK((unsigned)strtoul(record, NULL, 10) == ++count);
        for (int i = 10; i < RECORD; ++i) CHECK(record[i] == 'r');
    }
    CHECK(!size); // no part of one
    close(fd);
    return count;
}

static void append(int fd, unsigned number) {
    char record[RECORD + 1];
    snprintf(record, sizeof(record), "%010u", number);
    memset(record + 10, 'r', RECORD - 10);
    CHECK(write(fd, record, RECORD) == RECORD);
}

static void write_records(void) {
    unsigned number = records("first");
    int first = open("first", O_WRONLY | O_CREAT | O_APPEND, 0600);
    int second = open("second", O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (records("second") < number) append(second, number); // it was killed between the two
    for (;;) {
        append(first, ++number);
        append(second, number);
        if (number % 100) continue;
        char text[16];
        snprintf(text, sizeof(text), "%u", number);
        put("current.new", text, O_TRUNC);
        CHECK(!rename("current.new", "current"));
        // Every other time, so that a volume that comes back from the store alone is of any moment.
        if (number % 200) continue;
        CHECK(!fsync(second));
        printf("%u\n", number);
        fflush(stdout);
        usleep(2000);
    }
}

static void check_records(void) {
    unsigned first = records("first"), second = records("second");
    CHECK(second <= first && first <= second + 1);
    unsigned current = 0;
    int fd = open("current", O_RDONLY);
    char text[16] = {0};
    if (fd >= 0 && read(fd, text, sizeof(text) - 1) > 0) current = (unsigned)strtoul(text, NULL, 10);
    CHECK(current <= second && second - current <= 100);
    printf("%u\n", second);
}

// ---- Files larger than the volume ---------------------------------------------------------------------

enum { BLOCK = 4096, BLOCKS = 40 << 8 }; // 40 MiB

static void fill_block(unsigned *block, unsigned number, unsigned write) {
    block[0] = number + 1; // no block is zeros
    block[1] = write;
    // Bytes that do not compress to nothing.
    for (unsigned i = 2, x = number * 7919 + write; i < BLOCK / sizeof(*block); ++i) block[i] = x = x * 1664525 + 1013904223;
}

static unsigned block_write(int fd, unsigned number) {
    unsigned have[BLOCK / sizeof(unsigned)], want[BLOCK / sizeof(unsigned)];
    CHECK(pread(fd, have, BLOCK, (off_t)number * BLOCK) == BLOCK);
    fill_block(want, number, have[1]);
    if (memcmp(have, want, BLOCK)) fprintf(stderr, "block %u says %u, write %u\n", number, have[0], have[1]);
    CHECK(!memcmp(have, want, BLOCK));
    return have[1];
}

static void write_block(int fd, unsigned number, unsigned write_) {
    unsigned block[BLOCK / sizeof(unsigned)];
    fill_block(block, number, write_);
    CHECK(pwrite(fd, block, BLOCK, (off_t)number * BLOCK) == BLOCK);
}

static int make_large(const char *path, unsigned blocks) {
    int fd = open(path, O_RDWR | O_CREAT, 0600);
    CHECK(fd >= 0);
    for (unsigned i = (unsigned)(lseek(fd, 0, SEEK_END) / BLOCK); i < blocks; ++i) write_block(fd, i, 0);
    return fd;
}

// Mapped shared, with bytes changed through the mapping: a file that is brought whole, and stays.
static void map_large(const char *path, unsigned write_) {
    int fd = open(path, O_RDWR);
    enum { SIZE = 512 * BLOCK };
    char *map = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(fd >= 0 && map != MAP_FAILED);
    for (unsigned i = 0; i < 512; ++i) CHECK(((unsigned *)(map + i * BLOCK))[0] == i + 1);
    fill_block((unsigned *)(map + 300 * BLOCK), 300, write_);
    CHECK(!msync(map, SIZE, MS_SYNC) && block_write(fd, 300) == write_);
    munmap(map, SIZE);
    close(fd);
}

static void large(void) {
    struct stat status;
    static char piece[3 << 20];
    int fd = make_large("large", BLOCKS);
    CHECK(!fsync(fd) && !fstat(fd, &status) && status.st_size == (off_t)BLOCKS * BLOCK);
    CHECK(status.st_blocks >= (blkcnt_t)BLOCKS * 8);
    struct timespec modified = status.st_mtim;
    // One after the other, all over, and in reads larger than a piece.
    for (unsigned i = 0; i < BLOCKS; ++i) CHECK(!block_write(fd, i));
    for (unsigned i = 0; i < 400; ++i) CHECK(!block_write(fd, i * 7919 % BLOCKS));
    CHECK(!lseek(fd, 0, SEEK_SET));
    for (unsigned i = 0; i < 10; ++i)
        CHECK(read(fd, piece, sizeof(piece)) == sizeof(piece) && ((unsigned *)piece)[0] == i * (sizeof(piece) / BLOCK) + 1 &&
              ((unsigned *)(piece + sizeof(piece) - BLOCK))[0] == (i + 1) * (sizeof(piece) / BLOCK));
    // What comes and goes is not a change of the file.
    CHECK(!fstat(fd, &status) && status.st_mtim.tv_sec == modified.tv_sec && status.st_mtim.tv_nsec == modified.tv_nsec);
    CHECK(lseek(fd, 100, SEEK_DATA) == 100 && lseek(fd, 100, SEEK_HOLE) == status.st_size);

    // Changes where a piece may be elsewhere.
    CHECK(pwrite(fd, "part", 4, 5000 * (off_t)BLOCK + 10) == 4);
    CHECK(pread(fd, piece, BLOCK, 5000 * (off_t)BLOCK) == BLOCK && ((unsigned *)piece)[0] == 5001 && !memcmp(piece + 10, "part", 4));
    write_block(fd, 5000, 3);

    // Cut in the middle of a piece, and grown again.
    int cut = make_large("cut", 2048);
    CHECK(!fsync(cut));
    for (unsigned i = 0; i < BLOCKS; i += 100) CHECK(block_write(fd, i) == (i == 5000 ? 3u : 0u));
    CHECK(!ftruncate(cut, 700 * BLOCK + 1) && !ftruncate(cut, 2048 * BLOCK));
    CHECK(!block_write(cut, 699) && pread(cut, piece, sizeof(piece), 700 * BLOCK) == sizeof(piece));
    CHECK(((unsigned char *)piece)[0] == (701 & 0xff));
    for (size_t i = 1; i < sizeof(piece); ++i) CHECK(!piece[i]);
    for (unsigned i = 700; i < 2048; ++i) write_block(cut, i, 1);

    // Removed while it is open, with a commit after that.
    int gone = make_large("gone", 2048);
    CHECK(!fsync(gone));
    for (unsigned i = 0; i < BLOCKS; i += 64) block_write(fd, i);
    CHECK(!unlink("gone") && !fsync(fd));
    for (unsigned i = 0; i < 2048; ++i) CHECK(!block_write(gone, i));
    close(gone);
    // Its number is another's now, maybe.
    for (unsigned i = 0; i < 20; ++i) {
        char name[16];
        snprintf(name, sizeof(name), "n%u", i);
        put(name, name, O_TRUNC);
        CHECK(holds(name, name) && !unlink(name));
    }

    close(make_large("mapped-large", 512));
    CHECK(!fsync(fd));
    for (unsigned i = 0; i < BLOCKS; i += 64) block_write(fd, i);
    map_large("mapped-large", 9);

    // Several processes at once, each reading what the others' reads take away.
    for (unsigned child = 0; child < 4; ++child) {
        pid_t pid = fork();
        CHECK(pid >= 0);
        if (pid) continue;
        for (unsigned i = 0; i < 1500; ++i) block_write(fd, (i * 37 + child * 2560) % BLOCKS);
        _exit(0);
    }
    for (int result; wait(&result) > 0;) CHECK(!result);
}

// With the store away: writes until there is no room, with nothing left here that is uploaded. What is read then waits
// for the store, and does not fail.
static void starved(void) {
    static char block[BLOCK];
    int fd = open("large", O_RDONLY), more = open("more", O_CREAT | O_WRONLY, 0600);
    CHECK(fd >= 0 && more >= 0);
    puts("open");
    fflush(stdout);
    while (write(more, block, BLOCK) == BLOCK) {}
    CHECK(errno == ENOSPC);
    puts("full");
    fflush(stdout);
    for (unsigned i = 0; i < BLOCKS; i += 64) CHECK(!block_write(fd, i));
    puts("read");
}

static void big(void) { CHECK(!fsync(make_large("large", BLOCKS))); }

// All of the file, the last of it first.
static void backwards(void) {
    int fd = open("large", O_RDONLY);
    CHECK(fd >= 0);
    for (unsigned i = BLOCKS; i-- > 0;) CHECK(!block_write(fd, i));
}

// A block of each of six pieces, and then nothing until it is killed.
static void six(const char *order) {
    static const unsigned here_and_there[] = {3, 30, 11, 20, 37, 7};
    int fd = open("large", O_RDONLY);
    CHECK(fd >= 0);
    for (unsigned i = 0; i < 6; ++i) {
        const unsigned piece = !strcmp(order, "up") ? i + 1 : !strcmp(order, "down") ? BLOCKS / 256 - 2 - i : here_and_there[i];
        CHECK(!block_write(fd, piece * 256 + 5));
    }
    puts("read");
    fflush(stdout);
    pause();
}

static void larger(void) {
    int fd = open("large", O_RDWR), cut = open("cut", O_RDONLY), mapped = open("mapped-large", O_RDONLY);
    CHECK(fd >= 0 && cut >= 0 && mapped >= 0 && access("gone", F_OK));
    for (unsigned i = 0; i < BLOCKS; ++i) CHECK(block_write(fd, i) == (i == 5000 ? 3u : 0u));
    for (unsigned i = 0; i < 2048; ++i) CHECK(block_write(cut, i) == (i >= 700));
    for (unsigned i = 0; i < 512; ++i) CHECK(block_write(mapped, i) == (i == 300 ? 9u : 0u));
}

// Write `n` goes to block target(n), so that a file's blocks say which writes it has.
static unsigned target(unsigned n) { return n * 2654435761u % BLOCKS; }

static unsigned check_churn(int fd, unsigned *last) {
    unsigned count = 0;
    for (unsigned i = 0; i < BLOCKS; ++i)
        if ((last[i] = block_write(fd, i)) > count) count = last[i];
    unsigned *want = calloc(BLOCKS, sizeof(*want));
    for (unsigned n = 1; n <= count; ++n) want[target(n)] = n;
    for (unsigned i = 0; i < BLOCKS; ++i) {
        if (last[i] != want[i]) fprintf(stderr, "after %u writes, block %u has %u, not %u\n", count, i, last[i], want[i]);
        CHECK(last[i] == want[i]);
    }
    free(want);
    return count;
}

static void churn(int forever) {
    static unsigned last[BLOCKS];
    int fd = make_large("churn", BLOCKS);
    unsigned count = check_churn(fd, last);
    if (!forever) printf("%u\n", count);
    while (forever) {
        ++count;
        write_block(fd, target(count), count);
        last[target(count)] = count;
        unsigned other = (count * 40503u) % BLOCKS;
        CHECK(block_write(fd, other) == last[other]);
        if (count % 200) continue;
        CHECK(!fsync(fd));
        printf("%u\n", count);
        fflush(stdout);
    }
}

static _Noreturn void own(void) {
    int fd = open("own", O_RDWR | O_CREAT, 0600);
    CHECK(fd >= 0 && write(fd, "mine", 4) == 4 && !fsync(fd));
    puts("synced");
    fflush(stdout);
    // Until the instance is ended under it, writes failing or not.
    for (;;) {
        if (pwrite(fd, "mine", 4, 4) != 4) CHECK(errno == EIO);
        usleep(10000);
    }
}

// A thread that makes or cuts a file holds the volume as it opens it; one that changes an open file waits for the volume
// inside a system call that holds the process's descriptors, and one that changes those wants them to itself. They may
// not wait for each other in a ring.
enum { THREADS_EACH = 2, THREADS_TIMES = 1000 };

static void *by_path(void *name) {
    for (int i = 0; i < THREADS_TIMES; ++i) {
        int fd = open(name, O_WRONLY | O_CREAT | (i % 2 ? O_TRUNC : O_EXCL), 0644);
        CHECK(fd >= 0 && write(fd, "text", 4) == 4 && !close(fd));
        if (i % 2) CHECK(!unlink(name));
    }
    return NULL;
}

static void *by_descriptor(void *name) {
    int fd = open(name, O_RDWR | O_CREAT, 0644);
    CHECK(fd >= 0);
    for (int i = 0; i < THREADS_TIMES; ++i) CHECK(!fchown(fd, getuid(), getgid()) && !ftruncate(fd, i % 3 * 5000));
    CHECK(!close(fd));
    return NULL;
}

static void *descriptors(void *name) {
    (void)name;
    for (int i = 0; i < THREADS_TIMES; ++i) {
        int fd = dup(0);
        CHECK(fd >= 0 && !close(fd));
    }
    return NULL;
}

static void threads(void) {
    void *(*const kinds[])(void *) = {by_path, by_descriptor, descriptors};
    enum { KINDS = sizeof(kinds) / sizeof(*kinds), COUNT = KINDS * THREADS_EACH };
    pthread_t thread[COUNT];
    char name[COUNT][16];
    for (int i = 0; i < COUNT; ++i) {
        snprintf(name[i], sizeof(name[i]), "thread-%d", i);
        CHECK(!pthread_create(&thread[i], NULL, kinds[i % KINDS], name[i]));
    }
    for (int i = 0; i < COUNT; ++i) CHECK(!pthread_join(thread[i], NULL));
}

// Every name, with the numbers that stat, fstat and the listing give its file.
static int by_text(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static void numbers(void) {
    static char *lines[1024];
    size_t count = 0;
    const char *directories[] = {".", "deep"};
    for (int d = 0; d < 2; ++d) {
        DIR *directory = opendir(directories[d]);
        CHECK(directory);
        for (struct dirent *entry; (entry = readdir(directory));) {
            char path[300], line[600];
            struct stat status, open_status;
            if (!strcmp(entry->d_name, "..") || !strcmp(entry->d_name, "churn")) continue;
            snprintf(path, sizeof(path), "%s/%s", directories[d], entry->d_name);
            CHECK(!lstat(path, &status) && status.st_ino == entry->d_ino);
            int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
            if (fd >= 0) CHECK(!fstat(fd, &open_status) && open_status.st_ino == status.st_ino && open_status.st_dev == status.st_dev);
            if (fd >= 0) close(fd);
            snprintf(line, sizeof(line), "%s %llu %llu", path, (unsigned long long)status.st_dev, (unsigned long long)status.st_ino);
            CHECK(count < 1024 && (lines[count++] = strdup(line)));
        }
        closedir(directory);
    }
    qsort(lines, count, sizeof(*lines), by_text);
    for (size_t i = 0; i < count; ++i) puts(lines[i]);
}

// Some files, whose numbers are told; then a template of them, and changes after it.
static void put_text(const char *path, const char *text) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text) && !close(fd));
}

static void template(void) {
    char answer[512] = "", name[32];
    CHECK(!mkdir("deep", 0755) && !symlink("kept", "link"));
    put_text("kept", "of the template");
    put_text("deep/changed", "of the template");
    CHECK(!link("kept", "deep/hard") && !mkfifo("fifo", 0600));
    // Made and gone, so that a host gives its number again; and mapped, as SQLite's -shm is.
    put_text("gone", "x");
    CHECK(!unlink("gone"));
    for (int i = 0; i < 20; ++i) {
        snprintf(name, sizeof(name), "f%d", i);
        put_text(name, name);
    }
    int large = open("large", O_RDWR | O_CREAT, 0644);
    CHECK(large >= 0 && !ftruncate(large, 3 << 20));
    char *mapped = mmap(NULL, 3 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, large, 0);
    CHECK(mapped != MAP_FAILED);
    for (int i = 0; i < 3 << 20; i += 512) snprintf(mapped + i, 16, "%d", i);
    numbers();
    fflush(stdout);
    int control = open("/dev/vmia", O_RDWR);
    CHECK(control >= 0 && write(control, "commit\n", 7) == 7 && read(control, answer, sizeof(answer) - 1) > 0);
    CHECK(!strncmp(answer, "OK ", 3) && strstr(answer, "template:"));
    fprintf(stderr, "%s", strstr(answer, "template:"));
    put_text("kept", "after it");
    mapped[0] = 'x';
    CHECK(!unlink("deep/changed") && !unlink("f3"));
    put_text("more", "after it");
}

// The files as the template has them; a change of its own makes them this session's.
static void begun(int again) {
    char text[32];
    CHECK(holds("kept", again ? "of its own" : "of the template") && holds("deep/hard", again ? "of its own" : "of the template"));
    CHECK(holds("deep/changed", "of the template") && holds("f3", "f3") && access("more", F_OK));
    int large = open("large", O_RDONLY);
    for (int i = 0; i < 3 << 20; i += 512) {
        char want[16];
        snprintf(want, sizeof(want), "%d", i);
        CHECK(pread(large, text, 16, i) == 16 && !strcmp(text, want));
    }
    if (again) return;
    int fd = open("kept", O_WRONLY | O_TRUNC);
    CHECK(fd >= 0 && write(fd, "of its own", 10) == 10 && !fsync(fd));
}

static int locked_by_another(int fd, off_t at) {
    pid_t child = fork();
    if (!child) {
        struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = at, .l_len = 1};
        _exit(fcntl(fd, F_GETLK, &lock) ? 2 : lock.l_type != F_UNLCK);
    }
    int status;
    CHECK(child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) < 2);
    return WEXITSTATUS(status);
}

static unsigned started_from_a_snapshot(void) {
    unsigned times;
    int fd = open("/dev/sysgenid", O_RDONLY);
    CHECK(fd >= 0 && read(fd, &times, sizeof(times)) == sizeof(times));
    close(fd);
    return times;
}

static void held(void) {
    unsigned written = 0, times = started_from_a_snapshot();
    int log = open("log", O_RDWR | O_CREAT | O_TRUNC | O_APPEND, 0600), shm = open("db-shm", O_RDWR | O_CREAT | O_TRUNC, 0600);
    int gone = open("gone", O_RDWR | O_CREAT | O_TRUNC, 0600);
    struct flock lock = {.l_type = F_RDLCK, .l_whence = SEEK_SET, .l_start = 128, .l_len = 1};
    struct stat before, after;
    CHECK(log >= 0 && shm >= 0 && gone >= 0 && !ftruncate(shm, 32768) && !fcntl(shm, F_SETLK, &lock));
    volatile unsigned *index = mmap(NULL, 32768, PROT_READ | PROT_WRITE, MAP_SHARED, shm, 0);
    CHECK(index != MAP_FAILED && !fstat(shm, &before));
    CHECK(write(gone, "still here", 10) == 10 && !unlink("gone"));
    while (started_from_a_snapshot() == times) {
        CHECK(write(log, &written, sizeof(written)) == sizeof(written));
        index[4096] = ++written; // the second of its pages alone
        if (written == 100) puts("ready"), fflush(stdout);
        usleep(1000);
    }
    // What the files hold is what this memory knows of them, not what was written after it was saved.
    CHECK(!fstat(log, &after) && after.st_size == (off_t)(written * sizeof(written)));
    unsigned last;
    CHECK(pread(log, &last, sizeof(last), after.st_size - (off_t)sizeof(last)) == sizeof(last) && last == written - 1);
    CHECK(index[4096] == written);
    // The mapping is the file, by its name too, and the lock is still held.
    CHECK(!fstat(shm, &after) && after.st_dev == before.st_dev && after.st_ino == before.st_ino);
    CHECK(!stat("db-shm", &after) && after.st_dev == before.st_dev && after.st_ino == before.st_ino && after.st_size == 32768);
    index[0] = 0x5eed;
    CHECK(pread(shm, &last, sizeof(last), 0) == sizeof(last) && last == 0x5eed);
    last = 0xfeed;
    CHECK(pwrite(shm, &last, sizeof(last), 4) == sizeof(last) && index[1] == 0xfeed);
    CHECK(locked_by_another(shm, 128) && !locked_by_another(shm, 129));
    char text[10];
    CHECK(pread(gone, text, 10, 0) == 10 && !memcmp(text, "still here", 10));
    CHECK(write(log, "end", 3) == 3 && !msync((void *)index, 32768, MS_SYNC) && !fsync(shm) && !fsync(log));
    printf("restored %u\n", written);
}

static void held_after(void) {
    unsigned words[2];
    char end[3];
    struct stat status;
    int log = open("log", O_RDONLY), shm = open("db-shm", O_RDONLY);
    CHECK(log >= 0 && shm >= 0 && !fstat(log, &status) && status.st_size % 4 == 3);
    CHECK(pread(log, end, 3, status.st_size - 3) == 3 && !memcmp(end, "end", 3));
    CHECK(pread(shm, words, 8, 0) == 8 && words[0] == 0x5eed && words[1] == 0xfeed);
    CHECK(access("gone", F_OK));
    printf("left %u\n", (unsigned)(status.st_size / 4));
}

int main(int argc, char **argv) {
    CHECK(argc == 3 && !chdir(argv[2]));
    if (!strcmp(argv[1], "files")) files();
    else if (!strcmp(argv[1], "left")) left();
    else if (!strcmp(argv[1], "write")) write_records();
    else if (!strcmp(argv[1], "check")) check_records();
    else if (!strcmp(argv[1], "large")) large();
    else if (!strcmp(argv[1], "larger")) larger();
    else if (!strcmp(argv[1], "big")) big();
    else if (!strcmp(argv[1], "backwards")) backwards();
    else if (!strcmp(argv[1], "up") || !strcmp(argv[1], "down") || !strcmp(argv[1], "here-and-there")) six(argv[1]);
    else if (!strcmp(argv[1], "starved")) starved();
    else if (!strcmp(argv[1], "churn")) churn(1);
    else if (!strcmp(argv[1], "churned")) churn(0);
    else if (!strcmp(argv[1], "own")) own();
    else if (!strcmp(argv[1], "numbers")) numbers();
    else if (!strcmp(argv[1], "threads")) threads();
    else if (!strcmp(argv[1], "template")) template();
    else if (!strcmp(argv[1], "held")) held();
    else if (!strcmp(argv[1], "held-after")) held_after();
    else if (!strcmp(argv[1], "begun")) begun(0);
    else if (!strcmp(argv[1], "begun-again")) begun(1);
    else return 2;
    return 0;
}
