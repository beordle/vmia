#include "content_cache.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum { PATH_BYTES = 4096, MAX_ENTRY_BYTES = 1 << 30 };

// Creates each missing directory of `path`, which ends in a directory name.
static int make_directories(char *path) {
    for (char *slash = strchr(path + 1, '/');; slash = strchr(slash + 1, '/')) {
        if (slash) *slash = 0;
        int failed = mkdir(path, 0700) && errno != EEXIST;
        if (slash) *slash = '/';
        if (failed) return -1;
        if (!slash) return 0;
    }
}

static int directory(const char *kind, char out[PATH_BYTES]) {
    const char *base = getenv("ELFRUN_CACHE_DIR"), *xdg = getenv("XDG_CACHE_HOME"), *home = getenv("HOME");
    int length;
    if (base) {
        if (!*base) return -1;
        length = snprintf(out, PATH_BYTES, "%s/%s", base, kind);
    } else if (xdg && *xdg == '/') {
        length = snprintf(out, PATH_BYTES, "%s/elfrun/%s", xdg, kind);
    } else if (home && *home == '/') {
        length = snprintf(out, PATH_BYTES, "%s/.cache/elfrun/%s", home, kind);
    } else {
        return -1;
    }
    return length > 0 && length < PATH_BYTES ? 0 : -1;
}

static int entry_path(const char *kind, const unsigned char key[32], char out[PATH_BYTES]) {
    char dir[PATH_BYTES], hex[65];
    if (directory(kind, dir)) return -1;
    for (int i = 0; i < 32; ++i) snprintf(hex + 2 * i, 3, "%02x", key[i]);
    int length = snprintf(out, PATH_BYTES, "%s/%s", dir, hex);
    return length > 0 && length < PATH_BYTES ? 0 : -1;
}

int posix_content_cache_load(const char *kind, const unsigned char key[32], void **data, size_t *size) {
    char path[PATH_BYTES];
    if (entry_path(kind, key, path)) return -1;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat info;
    unsigned char *buffer = NULL;
    if (!fstat(fd, &info) && S_ISREG(info.st_mode) && info.st_size > 0 && info.st_size <= MAX_ENTRY_BYTES)
        buffer = malloc((size_t)info.st_size);
    size_t done = 0;
    while (buffer && done < (size_t)info.st_size) {
        ssize_t n = read(fd, buffer + done, (size_t)info.st_size - done);
        if (n <= 0 && !(n < 0 && errno == EINTR)) break;
        if (n > 0) done += (size_t)n;
    }
    close(fd);
    if (!buffer || done != (size_t)info.st_size) {
        free(buffer);
        return -1;
    }
    *data = buffer;
    *size = done;
    return 0;
}

void posix_content_cache_store(const char *kind, const unsigned char key[32], const void *data, size_t size) {
    char dir[PATH_BYTES], path[PATH_BYTES], temporary[PATH_BYTES];
    if (directory(kind, dir) || make_directories(dir) || entry_path(kind, key, path)) return;
    int length = snprintf(temporary, sizeof(temporary), "%s.XXXXXX", path);
    if (length <= 0 || length >= (int)sizeof(temporary)) return;
    int fd = mkstemp(temporary);
    if (fd < 0) return;
    const unsigned char *bytes = data;
    size_t done = 0;
    while (done < size) {
        ssize_t n = write(fd, bytes + done, size - done);
        if (n <= 0 && !(n < 0 && errno == EINTR)) break;
        if (n > 0) done += (size_t)n;
    }
    if (close(fd) || done != size || rename(temporary, path)) unlink(temporary);
}
