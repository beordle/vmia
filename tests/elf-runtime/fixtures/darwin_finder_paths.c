// Live guest only. Exercise the same DesktopServices URL -> node -> path
// conversion Finder uses, without requiring a GUI domain or launching Finder.
#include <CoreFoundation/CoreFoundation.h>
#include <dirent.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>

typedef void *(*CopyNode)(CFURLRef, void *, unsigned);
typedef int (*CopyPath)(void *, int, void *, void **);

static int check_path(const char *path, CopyNode copy_node, CopyPath copy_path) {
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), true);
    if (!url) return 1;
    fprintf(stderr, "Resolving DesktopServices path %s\n", path);
    void *node = copy_node(url, NULL, 0);
    CFRelease(url);
    void *result = NULL;
    // The private API returns opaque objects. This process exits after one
    // bounded set of paths and does not assume a release or string ABI.
    return !node || copy_path(node, 1, NULL, &result) != 0 || !result;
}

int main(void) {
    void *library = dlopen("/System/Library/PrivateFrameworks/DesktopServicesPriv.framework/DesktopServicesPriv",
                           RTLD_LAZY);
    if (!library) return 2;
    CopyNode copy_node = dlsym(library, "NodeCopyFromURL");
    CopyPath copy_path = dlsym(library, "NodeCopyPathName");
    if (!copy_node || !copy_path) return 3;
    if (check_path("/", copy_node, copy_path)) return 4;
    // Discover candidates independently of getfsstat, since an incomplete
    // mount list is the condition being tested.
    DIR *dir = opendir("/System/Volumes");
    if (!dir) return 5;
    int count = 0;
    for (struct dirent *entry; (entry = readdir(dir));) {
        if (entry->d_name[0] == '.') continue;
        char path[1024];
        int len = snprintf(path, sizeof(path), "/System/Volumes/%s", entry->d_name);
        struct stat st;
        struct statfs fs;
        if (len < 0 || len >= (int)sizeof(path) || lstat(path, &st) || !S_ISDIR(st.st_mode) ||
            statfs(path, &fs) || strcmp(path, fs.f_mntonname)) continue;
        if (check_path(path, copy_node, copy_path)) return 6;
        ++count;
    }
    closedir(dir);
    if (!count) {
        fputs("No nested system volume to test\n", stderr);
        return 7;
    }
    printf("DesktopServices resolved the root and %d nested volumes\n", count);
    return 0;
}
