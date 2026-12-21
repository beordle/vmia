// A directory made where removed files were, and then used by its handle: a working directory, a
// descriptor, a walk that goes down into it. In vmia's tmpfs (core/fs/tmpfs.c) a removed node's
// record is used again for the next node made, with its generation moved on, and a directory's
// handle carries that generation. vmia.wasm (wasm32) once dropped it (a cast through uintptr_t):
// a directory made in a record that had been used before could be stat'ed but nothing could be
// made, listed or opened in it (ENOENT), as `wine wineboot -i` left C:\windows\system32\drivers.
//
//   reused_node [DIR]   (default: /tmp)
//
// Works in DIR/reused-node, which it makes and removes. Prints one line per round; the host kernel
// runs it natively, which gives the expected lines (tests/linux/run.sh and tests/wasm/run.sh compare
// them with the worker's). Each round, as Wine's client and its server do: one process looks for a
// file in the directory before it is there (ENOENT), a second process makes the directory and a
// file in it, then the first makes files in it by path, by descriptor (openat), as its working
// directory, and a directory below it; it lists it, removes it all, and the next round starts in
// records freed again.

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

enum { CHURN = 64, ROUNDS = 8 };

static char line[1024];
static int failures;

// Adds what a step gave to the line; one that should have worked and did not is a failure.
static void say(const char *what, int error) {
    size_t used = strlen(line);
    snprintf(line + used, sizeof(line) - used, " %s=%s", what, error ? strerror(error) : "ok");
    if (error) ++failures;
}

// 0, or the errno of a call that returned -1.
static int result(int value) { return value < 0 ? errno : 0; }

static int make_file(int dir, const char *name) {
    int fd = openat(dir, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd < 0) return errno;
    int error = result((int)write(fd, name, strlen(name)));
    close(fd);
    return error;
}

static int by_name(const void *left, const void *right) {
    return strcmp(*(char *const *)left, *(char *const *)right);
}

// The names in `path`, sorted, after " list=" (or its error): f, g, h, i and sub.
static void list(const char *path) {
    DIR *dir = opendir(path);
    if (!dir) {
        say("list", errno);
        return;
    }
    char *names[16];
    size_t count = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) && count < 16)
        if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, "..")) names[count++] = strdup(entry->d_name);
    closedir(dir);
    qsort(names, count, sizeof(names[0]), by_name);
    size_t start = strlen(line) + strlen(" list="), used = start - strlen(" list=");
    used += (size_t)snprintf(line + used, sizeof(line) - used, " list=");
    for (size_t index = 0; index < count; ++index) {
        used += (size_t)snprintf(line + used, sizeof(line) - used, "%s%s", index ? "," : "", names[index]);
        free(names[index]);
    }
    if (strcmp(line + start, "f,g,h,i,sub")) ++failures;
}

// Removes `path` and what it holds (one level of directories below, as the rounds make them).
static void remove_tree(const char *path) {
    DIR *dir = opendir(path);
    if (!dir) return;
    struct dirent *entry;
    char below[4096];
    while ((entry = readdir(dir))) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        snprintf(below, sizeof(below), "%s/%s", path, entry->d_name);
        if (unlink(below)) remove_tree(below); // a directory
    }
    closedir(dir);
    rmdir(path);
}

int main(int argc, char **argv) {
    const char *top = argc > 1 ? argv[1] : "/tmp";
    char base[4096], dir[4096], path[4096];
    snprintf(base, sizeof(base), "%s/reused-node", top);
    remove_tree(base);
    if (mkdir(base, 0755)) {
        printf("mkdir %s: %s\n", base, strerror(errno));
        return 1;
    }
    // Records to use again: files and directories made and removed.
    for (int index = 0; index < CHURN; ++index) {
        snprintf(path, sizeof(path), "%s/f%d", base, index);
        int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        if (fd >= 0) close(fd);
        unlink(path);
        snprintf(path, sizeof(path), "%s/d%d", base, index);
        mkdir(path, 0755);
        rmdir(path);
    }
    for (int round = 0; round < ROUNDS; ++round) {
        snprintf(line, sizeof(line), "round %d:", round);
        snprintf(dir, sizeof(dir), "%s/r%d", base, round);
        struct stat status;
        // Not there yet: the first process looks for a file in it.
        snprintf(path, sizeof(path), "%s/f", dir);
        int missing = stat(path, &status) ? errno : 0;
        snprintf(line + strlen(line), sizeof(line) - strlen(line), " miss=%s", missing ? strerror(missing) : "found");
        if (missing != ENOENT) ++failures;
        // A second one makes the directory and a file in it, by path.
        pid_t child = fork();
        if (child == 0) {
            int error = result(mkdir(dir, 0755));
            if (!error) error = make_file(AT_FDCWD, path);
            _exit(error);
        }
        int wait_status = 0;
        waitpid(child, &wait_status, 0);
        say("child", WIFEXITED(wait_status) ? WEXITSTATUS(wait_status) : EINTR);
        // The first makes files in it by path, by descriptor, as its working directory.
        snprintf(path, sizeof(path), "%s/g", dir);
        say("path", make_file(AT_FDCWD, path));
        int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        say("open", result(fd));
        if (fd >= 0) {
            say("openat", make_file(fd, "h"));
            close(fd);
        }
        int cwd = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        int error = result(chdir(dir));
        if (!error) error = make_file(AT_FDCWD, "i");
        say("cwd", error);
        if (cwd >= 0) {
            if (fchdir(cwd)) say("back", errno);
            close(cwd);
        }
        snprintf(path, sizeof(path), "%s/sub", dir);
        say("mkdir", result(mkdir(path, 0755)));
        snprintf(path, sizeof(path), "%s/sub/j", dir);
        say("below", make_file(AT_FDCWD, path));
        list(dir);
        printf("%s\n", line);
        remove_tree(dir);
    }
    remove_tree(base);
    struct stat status;
    int gone = stat(base, &status) ? errno : 0;
    printf("removed: %s\n", gone ? strerror(gone) : "still there");
    if (gone != ENOENT) ++failures;
    printf("%s\n", failures ? "FAILED" : "PASSED");
    return failures != 0;
}
