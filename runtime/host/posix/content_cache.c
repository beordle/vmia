#include "content_cache.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

enum { PATH_BYTES = 4096 };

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
    char dir[PATH_BYTES], name[65];
    if (directory(kind, dir)) return -1;
    content_cache_name(key, name);
    int length = snprintf(out, PATH_BYTES, "%s/%s", dir, name);
    return length > 0 && length < PATH_BYTES ? 0 : -1;
}

// A loaded entry: its descriptor, and a shared read-only view of all of it. An entry is replaced,
// never changed in place, so what the descriptor reads never changes.
typedef struct {
    int fd;
    void *view;
    size_t size;
} Entry;

static int load(const char *kind, const unsigned char key[32], const void **data, size_t *size, void **handle) {
    char path[PATH_BYTES];
    if (entry_path(kind, key, path)) return -1;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat info;
    Entry *entry = NULL;
    void *view = MAP_FAILED;
    if (!fstat(fd, &info) && S_ISREG(info.st_mode) && info.st_size > 0 && info.st_size <= CONTENT_CACHE_MAX_ENTRY &&
        (entry = malloc(sizeof(*entry))))
        view = mmap(NULL, (size_t)info.st_size, PROT_READ, MAP_SHARED, fd, 0);
    if (view == MAP_FAILED) {
        free(entry);
        close(fd);
        return -1;
    }
    *entry = (Entry){.fd = fd, .view = view, .size = (size_t)info.st_size};
    *data = view;
    *size = entry->size;
    *handle = entry;
    return 0;
}

static void release(void *handle) {
    Entry *entry = handle;
    munmap(entry->view, entry->size);
    close(entry->fd);
    free(entry);
}

// A private mapping of the file: its pages stay the page cache's, shared with every process
// mapping the entry, until something writes one.
static int map(void *handle, uint64_t offset, void *address, size_t size) {
    const Entry *entry = handle;
    void *mapped = mmap(address, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_FIXED, entry->fd,
                        (off_t)offset);
    return mapped == address ? 0 : -1;
}

// A temporary file of this process (mkstemp) renamed over the entry.
static void store(const char *kind, const unsigned char key[32], const void *data, size_t size) {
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

const ContentCache posix_content_cache = {.load = load, .release = release, .map = map, .store = store};
