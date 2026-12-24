#include "host/posix/cache_directory.h"

#include "core/util/cache_budget.h"

#include <dirent.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

typedef char CacheName[256];

int posix_cache_directory_trim(int directory, const char *keep, uint64_t fixed, const char *own) {
    int listed = openat(directory, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR *dir = listed < 0 ? NULL : fdopendir(listed);
    if (!dir) {
        if (listed >= 0) close(listed);
        return 0;
    }
    CacheBudgetFile *files = NULL;
    CacheName *names = NULL;
    size_t count = 0, capacity = 0, kept = (size_t)-1;
    uint64_t files_bytes = 0;
    for (struct dirent *entry; (entry = readdir(dir));) {
        struct stat status;
        size_t length = strlen(entry->d_name);
        if (entry->d_name[0] == '.' || length >= sizeof(CacheName) ||
            fstatat(dirfd(dir), entry->d_name, &status, AT_SYMLINK_NOFOLLOW) || !S_ISREG(status.st_mode))
            continue;
        if (count == capacity) {
            size_t more = capacity ? capacity * 2 : 64;
            CacheBudgetFile *more_files = realloc(files, more * sizeof(*files));
            if (more_files) files = more_files;
            CacheName *more_names = more_files ? realloc(names, more * sizeof(*names)) : NULL;
            if (!more_names) break; // judge what was listed
            names = more_names;
            capacity = more;
        }
        memcpy(names[count], entry->d_name, length + 1);
        // What it takes on the disk, which is what the budget is of.
        files[count] = (CacheBudgetFile){.bytes = (uint64_t)status.st_blocks * 512, .taken = (int64_t)status.st_mtime,
                                         .unfinished = strstr(entry->d_name, ".tmp.") != NULL,
                                         .foreign = own && strncmp(entry->d_name, own, strlen(own)) != 0};
        if (keep && !strcmp(keep, entry->d_name)) kept = count;
        files_bytes += files[count].bytes;
        ++count;
    }
    struct statvfs disk;
    uint64_t free_bytes = fstatvfs(dirfd(dir), &disk) ? 0 : (uint64_t)disk.f_bavail * disk.f_frsize;
    uint64_t budget = cache_budget_bytes(fixed, files_bytes, free_bytes);
    cache_budget_trim(files, count, kept == (size_t)-1 ? count : kept, budget, (int64_t)time(NULL));
    int result = 0;
    for (size_t i = 0; i < count; ++i) {
        if (!files[i].remove) continue;
        unlinkat(dirfd(dir), names[i], 0);
        if (i == kept) result = -1;
    }
    free(files);
    free(names);
    closedir(dir);
    return result;
}

uint64_t posix_cache_directory_budget(int directory, uint64_t fixed, const char *except) {
    if (fixed) return cache_budget_bytes(fixed, 0, 0);
    int listed = openat(directory, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR *dir = listed < 0 ? NULL : fdopendir(listed);
    if (!dir) {
        if (listed >= 0) close(listed);
        return cache_budget_bytes(0, 0, 0);
    }
    uint64_t files_bytes = 0;
    for (struct dirent *entry; (entry = readdir(dir));) {
        struct stat status;
        if (entry->d_name[0] != '.' && !(except && !strcmp(except, entry->d_name)) &&
            !fstatat(dirfd(dir), entry->d_name, &status, AT_SYMLINK_NOFOLLOW) && S_ISREG(status.st_mode))
            files_bytes += (uint64_t)status.st_blocks * 512;
    }
    struct statvfs disk;
    uint64_t free_bytes = fstatvfs(dirfd(dir), &disk) ? 0 : (uint64_t)disk.f_bavail * disk.f_frsize;
    closedir(dir);
    return cache_budget_bytes(0, files_bytes, free_bytes);
}
