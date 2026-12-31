// A volume that cloudfs keeps (-v STORE:GUEST:cloudfs=SIZE), as its guest sees it: cloudfs.sh runs this
// and what happens to the instance and to the store around it.
//
//   cloudfs files DIR   what files do, up to the volume's limit (which is 16M)
//   cloudfs left DIR    what `files` left, in an instance after it
//   cloudfs write DIR   appends records until it is killed; says on stdout which are synced
//   cloudfs check DIR   that the records are whole and in order; prints the last
//   cloudfs own DIR     writes until writing fails, then checks that everything but reading does
#include <errno.h>
#include <fcntl.h>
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

    // The limit. A removed file counts until it is closed; what is written over takes nothing.
    unsigned long long before = available();
    fd = open("big", O_RDWR | O_CREAT, 0600);
    memset(block, 'b', sizeof(block));
    unsigned long long written = 0;
    for (;;) {
        ssize_t size = write(fd, block, sizeof(block));
        if (size < 0) break;
        written += (unsigned long long)size;
        CHECK(written <= 16 << 20);
    }
    CHECK(errno == ENOSPC && written > before - (1 << 17) && written <= before);
    CHECK(pwrite(fd, block, sizeof(block), 0) == sizeof(block) && !fsync(fd));
    CHECK(!unlink("big") && !fstat(fd, &status) && !status.st_nlink && pread(fd, block, 1, 9) == 1 && block[0] == 'b');
    CHECK(open("another", O_WRONLY | O_CREAT, 0600) < 0 && errno == ENOSPC);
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

static void own(void) {
    int fd = open("own", O_RDWR | O_CREAT, 0600);
    CHECK(fd >= 0 && write(fd, "mine", 4) == 4 && !fsync(fd));
    puts("synced");
    fflush(stdout);
    while (pwrite(fd, "mine", 4, 4) == 4) usleep(10000);
    CHECK(errno == EIO && fsync(fd) && errno == EIO && ftruncate(fd, 0) && errno == EIO);
    CHECK(open("other", O_WRONLY | O_CREAT, 0600) < 0 && errno == EIO && unlink("own") && errno == EIO);
    CHECK(rename("own", "other") && errno == EIO && mkdir("d", 0700) && errno == EIO);
    char four[4];
    CHECK(pread(fd, four, 4, 0) == 4 && !memcmp(four, "mine", 4));
    puts("stopped");
}

int main(int argc, char **argv) {
    CHECK(argc == 3 && !chdir(argv[2]));
    if (!strcmp(argv[1], "files")) files();
    else if (!strcmp(argv[1], "left")) left();
    else if (!strcmp(argv[1], "write")) write_records();
    else if (!strcmp(argv[1], "check")) check_records();
    else if (!strcmp(argv[1], "own")) own();
    else return 2;
    return 0;
}
