// Processes that change one name at once: whatever the order, each change has the result it has in
// some order, as the lock of a directory's inode sees to on Linux. Of several calls that take one name
// away, or make it, one is the first; a file that is removed while another process changes its mode
// stays removed; a directory is removed, or has the file that was made in it; and a removed directory has
// no names.
//
//   overlay_race make DIR [ROUNDS]   the files and directories the rounds are about
//   overlay_race run DIR [ROUNDS]
//
// Run natively, DIR is a directory; under vmia it lies in the lower layer of an overlay
// (core/fs/overlayfs.h), and every first change copies it up.

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

enum { WORKERS = 4 };

static struct {
    _Atomic int arrived[4096]; // at each meeting
    _Atomic int results[WORKERS]; // of the calls between two: 0 or errno
    _Atomic int failures;
    _Atomic int unlinked, removed; // rounds
} *shared;
static int meeting, self;

static void meet(void) {
    int at = meeting++;
    atomic_fetch_add(&shared->arrived[at], 1);
    while (atomic_load(&shared->arrived[at]) < WORKERS) sched_yield();
}

// Everyone's result is known; worker 0 checks.
static void done(int result) {
    shared->results[self] = result ? errno : 0;
    meet();
}

static int exists(const char *path) {
    struct stat status;
    return !lstat(path, &status);
}

static int count(int value) {
    int found = 0;
    for (int i = 0; i < WORKERS; ++i) found += shared->results[i] == value;
    return found;
}

#define CHECK(what, ok)                                                                                       \
    do {                                                                                                      \
        if (!self && !(ok) && atomic_fetch_add(&shared->failures, 1) < 10)                                    \
            printf("round %d: %s: results %d %d %d %d\n", round, what, shared->results[0], shared->results[1], \
                   shared->results[2], shared->results[3]);                                                   \
    } while (0)

static int put(const char *path, int flags) {
    int fd = open(path, O_WRONLY | O_CREAT | flags, 0644);
    if (fd >= 0) close(fd);
    return fd < 0 ? -1 : 0;
}

// What a process sees that stands in a directory another call removed: no names, and none can be made,
// also when its name is another directory's by then.
static void look_in(const char *what) {
    char text[4096];
    struct stat status;
    int fd = open(".", O_RDONLY | O_DIRECTORY), right = fd >= 0;
    right &= !exists("old") && errno == ENOENT;
    right &= put("new", O_EXCL) && errno == ENOENT;
    right &= mkdir("newdir", 0755) && errno == ENOENT;
    right &= unlink("old") && errno == ENOENT;
    right &= syscall(SYS_getdents64, fd, text, sizeof text) == -1 && errno == ENOENT;
    right &= !fstat(fd, &status) && !status.st_nlink;
    right &= !stat(".", &status) && !status.st_nlink;
    close(fd);
    if (!right) {
        atomic_fetch_add(&shared->failures, 1);
        printf("in a directory %s: names are left\n", what);
    }
}

static void long_name(char name[256]) {
    memset(name, 'n', 250);
    name[250] = 0;
}

// A listing that was begun does not go on once the directory is removed.
static void listed_in_part(const char *name) {
    char text[4096];
    int fd = open(name, O_RDONLY | O_DIRECTORY), left = 0;
    long got = syscall(SYS_getdents64, fd, text, 32), first = got; // "." and no more
    char path[64];
    for (int i = 0; i < 4; ++i) left |= unlink(strcat(strcpy(path, name), (const char *[]){"/a", "/b", "/c", "/old"}[i]));
    left |= rmdir(name);
    got = syscall(SYS_getdents64, fd, text, sizeof text);
    if (first <= 0 || left || got != -1 || errno != ENOENT) {
        atomic_fetch_add(&shared->failures, 1);
        printf("%s: the listing goes on: %ld, %d, %ld\n", name, first, left, got);
    }
    close(fd);
}

// An open that makes a file beside one that puts a link to nowhere in its place: it ends.
static void open_beside_link(void) {
    pid_t child = fork();
    if (!child) {
        for (int i = 0; i < 2000; ++i) {
            (void)!symlink("/nowhere/at all", "between");
            unlink("between");
        }
        _exit(0);
    }
    alarm(60);
    for (int status; !waitpid(child, &status, WNOHANG);) {
        int fd = open("between", O_WRONLY | O_CREAT, 0644);
        if (fd >= 0) close(fd);
    }
    alarm(0);
    unlink("between");
}

static void removed_directory(void) {
    char here[4096], name[256], up[256];
    listed_in_part("part-a");
    if (mkdir("part-b", 0755) || put("part-b/a", 0) || put("part-b/b", 0) || put("part-b/c", 0) || put("part-b/old", 0))
        perror("part-b");
    listed_in_part("part-b");
    open_beside_link();
    // A name to which hardly anything can be added, and other directories changed since.
    long_name(name);
    if (!getcwd(here, sizeof here) || chdir(name) || unlink("old") || rmdir(strcat(strcpy(up, "../"), name)) ||
        mkdir("../other", 0755) || rename("../other", "../another"))
        perror("a long name");
    look_in("with a long name removed");
    if (chdir(here)) perror(here);
    if (!getcwd(here, sizeof here) || chdir("gone-a") || unlink("old") || rmdir("../gone-a")) perror("gone-a");
    look_in("removed");
    if (chdir(here) || chdir("gone-b") || unlink("old") || rmdir("../gone-b") || mkdir("../gone-b", 0755) ||
        put("../gone-b/old", O_EXCL))
        perror("gone-b");
    look_in("removed and made again");
    if (chdir(here) || mkdir("source", 0755) || put("source/old", O_EXCL) || chdir("gone-c") || unlink("old") ||
        rename("../source", "../gone-c"))
        perror("gone-c");
    look_in("replaced");
    if (chdir(here)) perror(here);
}

static void work(int rounds) {
    char name[64], other[64], inside[64];
    for (int round = 0; round < rounds; ++round) {
        // One file renamed by everyone.
        snprintf(name, sizeof name, "moved%d", round);
        snprintf(other, sizeof other, "moved%d-%d", round, self);
        meet();
        done(rename(name, other));
        CHECK("one rename takes the file", count(0) == 1 && count(ENOENT) == WORKERS - 1 && !exists(name));
        meet();
        // A file removed while others change it.
        snprintf(name, sizeof name, "gone%d", round);
        meet();
        done(self % 2 ? unlink(name) : chmod(name, 0600));
        CHECK("a removed file stays removed", !exists(name));
        CHECK("one unlink takes the file", (!shared->results[1]) + (!shared->results[3]) == 1);
        meet();
        // A directory removed while others make a file in it.
        snprintf(name, sizeof name, "dir%d", round);
        snprintf(inside, sizeof inside, "dir%d/new", round);
        meet();
        done(self % 2 ? rmdir(name) : put(inside, O_EXCL));
        int removed = !shared->results[1] || !shared->results[3];
        int made = !shared->results[0] || !shared->results[2];
        CHECK("a directory is removed or has the file", removed != made && exists(name) == made && exists(inside) == made);
        meet();
        // One name made by everyone.
        snprintf(name, sizeof name, "made%d", round);
        meet();
        done(self % 2 ? put(name, O_EXCL) : mkdir(name, 0755));
        CHECK("one call makes the name", count(0) == 1 && count(EEXIST) == WORKERS - 1);
        meet();
        // A directory moved over an empty one while others remove that.
        snprintf(name, sizeof name, "over%d", round);
        snprintf(other, sizeof other, "source%d", round);
        if (!self) mkdir(other, 0755), put(strcat(strcpy(inside, other), "/kept"), 0);
        meet();
        done(self ? self % 2 ? rmdir(name) : put(name, 0) : rename(other, name));
        snprintf(inside, sizeof inside, "over%d/kept", round);
        CHECK("a rename puts the directory there", shared->results[0] ? exists(other) : exists(inside));
        meet();
        // A file removed, then its directory, while others look for the file: it is gone from the
        // moment its unlink returned, whatever becomes of the directory.
        snprintf(name, sizeof name, "late%d", round);
        snprintf(inside, sizeof inside, "late%d/old", round);
        meet();
        int result = 0;
        if (!self) {
            result = unlink(inside);
            atomic_store(&shared->unlinked, round + 1);
            if (!result) result = rmdir(name);
            atomic_store(&shared->removed, round + 1);
        } else {
            while (atomic_load(&shared->unlinked) <= round) {}
            for (int last = 0; !last && !result;) {
                last = atomic_load(&shared->removed) > round;
                int fd = open(inside, O_RDONLY);
                result = fd >= 0 || exists(inside);
                if (fd >= 0) close(fd);
            }
            errno = EEXIST; // what it saw
        }
        done(result);
        CHECK("a removed file is not found again", count(0) == WORKERS);
        meet();
    }
    if (!self) removed_directory();
}

static int make(int rounds) {
    char name[64];
    for (int round = 0; round < rounds; ++round) {
        snprintf(name, sizeof name, "moved%d", round);
        if (put(name, 0)) return 1;
        snprintf(name, sizeof name, "gone%d", round);
        if (put(name, 0)) return 1;
        snprintf(name, sizeof name, "dir%d", round);
        if (mkdir(name, 0755)) return 1;
        snprintf(name, sizeof name, "over%d", round);
        if (mkdir(name, 0755)) return 1;
        snprintf(name, sizeof name, "late%d", round);
        if (mkdir(name, 0755) || put(strcat(name, "/old"), 0)) return 1;
    }
    static const char *const gone[] = {"gone-a/old", "gone-b/old", "gone-c/old"};
    for (int i = 0; i < 3; ++i) {
        snprintf(name, sizeof name, "%.6s", gone[i]);
        if (mkdir(name, 0755) || put(gone[i], 0)) return 1;
    }
    char directory[256];
    long_name(directory);
    if (mkdir(directory, 0755) || chdir(directory) || put("old", 0) || chdir("..")) return 1;
    if (mkdir("part-a", 0755) || put("part-a/a", 0) || put("part-a/b", 0) || put("part-a/c", 0) || put("part-a/old", 0))
        return 1;
    return 0;
}

int main(int argc, char **argv) {
    int rounds = argc > 3 ? atoi(argv[3]) : 40;
    if (argc < 3 || rounds * 18 > 4096 || chdir(argv[2])) return 2;
    if (!strcmp(argv[1], "make")) return make(rounds);
    setvbuf(stdout, NULL, _IOLBF, 0);
    shared = mmap(NULL, sizeof *shared, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shared == MAP_FAILED) return 2;
    pid_t children[WORKERS];
    for (self = 0; self < WORKERS; ++self) {
        children[self] = fork();
        if (children[self] < 0) return 2;
        if (!children[self]) {
            work(rounds);
            return 0;
        }
    }
    int failed = 0, status;
    for (int i = 0; i < WORKERS; ++i) failed |= waitpid(children[i], &status, 0) != children[i] || status;
    failed |= shared->failures;
    printf("overlay_race %s\n", failed ? "FAILED" : "ok");
    return failed;
}
