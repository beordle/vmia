// The state directory's files on a POSIX host (core/instance/launch.h, refactor/31-cli.md
// section 6.1): directories, and the default environment's image fetched with curl and unpacked
// with tar, the host's own tools. Embedding the image in the executable (vmia compile) is what
// replaces both; until then a host without them is told to fetch the archive itself and import it.

#include "core/instance/launch.h"

#include <errno.h>
#include <ftw.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

int instance_path_exists(const char *path) {
    struct stat status;
    return !lstat(path, &status);
}

int instance_make_directory(const char *path) {
    char partial[4096];
    if (snprintf(partial, sizeof(partial), "%s", path) >= (int)sizeof(partial)) {
        fprintf(stderr, "vmia: %s: the path is too long\n", path);
        return INSTANCE_FAILED;
    }
    // Each directory on the way, then the last.
    for (char *slash = partial + 1;; ++slash) {
        slash = strchr(slash, '/');
        if (slash) *slash = 0;
        if (*partial && mkdir(partial, 0700) && errno != EEXIST) {
            fprintf(stderr, "vmia: cannot make the directory %s: %s\n", partial, strerror(errno));
            return INSTANCE_FAILED;
        }
        if (!slash) break;
        *slash = '/';
    }
    struct stat status;
    if (stat(path, &status) || !S_ISDIR(status.st_mode)) {
        fprintf(stderr, "vmia: %s is not a directory\n", path);
        return INSTANCE_FAILED;
    }
    return 0;
}

// Runs the host program argv[0], found in the caller's PATH, and waits for it. Returns its exit
// status, 127 when it cannot be started, or -1 when it died of a signal.
static int run_tool(char *const argv[]) {
    pid_t child;
    int error = posix_spawnp(&child, argv[0], NULL, NULL, argv, environ);
    if (error) return 127;
    int status;
    while (waitpid(child, &status, 0) < 0)
        if (errno != EINTR) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

// A name next to `path` for its contents while they are made: this process's own.
static int partial_name(const char *path, char *out, size_t size) {
    return snprintf(out, size, "%s.partial-%ld", path, (long)getpid()) < (int)size ? 0 : -1;
}

int instance_fetch(const char *url, const char *file) {
    char partial[4096];
    if (partial_name(file, partial, sizeof(partial))) {
        fprintf(stderr, "vmia: %s: the path is too long\n", file);
        return INSTANCE_FAILED;
    }
    char *argv[] = {"curl", "--fail", "--silent", "--show-error", "--location", "--proto", "=https",
                    "--output", partial, (char *)url, NULL};
    int status = run_tool(argv);
    if (!status && !rename(partial, file)) return 0;
    unlink(partial);
    if (status == 127)
        fprintf(stderr, "vmia: cannot fetch %s: curl is not installed. Fetch it yourself and run vmia import FILE\n", url);
    else fprintf(stderr, "vmia: cannot fetch %s\n", url);
    return INSTANCE_FAILED;
}

static int remove_one(const char *path, const struct stat *status, int kind, struct FTW *walk) {
    (void)status, (void)walk;
    return kind == FTW_DP ? rmdir(path) : unlink(path);
}

// Removes the directory `path` and what it holds, as far as it can.
static void remove_tree(const char *path) { nftw(path, remove_one, 16, FTW_DEPTH | FTW_PHYS); }

int instance_unpack(const char *archive, const char *directory) {
    char partial[4096];
    if (partial_name(directory, partial, sizeof(partial))) {
        fprintf(stderr, "vmia: %s: the path is too long\n", directory);
        return INSTANCE_FAILED;
    }
    remove_tree(partial);
    if (mkdir(partial, 0755)) {
        fprintf(stderr, "vmia: cannot make the directory %s: %s\n", partial, strerror(errno));
        return INSTANCE_FAILED;
    }
    // GNU tar and bsdtar both see a gzip archive for what it is when they read a file.
    char *argv[] = {"tar", "-x", "-f", (char *)archive, "-C", partial, NULL};
    int status = run_tool(argv);
    if (!status) {
        if (!rename(partial, directory)) return 0;
        int error = errno;
        remove_tree(partial);
        // Another vmia unpacked it first.
        if (error == EEXIST || error == ENOTEMPTY) return 0;
        fprintf(stderr, "vmia: cannot put %s in place: %s\n", directory, strerror(error));
        return INSTANCE_FAILED;
    }
    remove_tree(partial);
    if (status == 127) fprintf(stderr, "vmia: cannot unpack %s: tar is not installed\n", archive);
    else fprintf(stderr, "vmia: cannot unpack %s\n", archive);
    return INSTANCE_FAILED;
}
