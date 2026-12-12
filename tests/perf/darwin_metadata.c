// Self-time metadata calls used during application and volume discovery.
// No GUI or running Finder needed. The caller times native and guest separately.
#include <fcntl.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static const char bundle[] = "/System/Library/CoreServices/Finder.app";

static int mount_query(const char *path, unsigned expected) {
    struct attrlist list = {.bitmapcount = ATTR_BIT_MAP_COUNT,
                            .commonattr = ATTR_CMN_DEVID | ATTR_CMN_OBJTYPE | ATTR_CMN_FULLPATH,
                            .dirattr = ATTR_DIR_MOUNTSTATUS};
    struct {
        uint32_t size, device, type;
        attrreference_t ref;
        uint32_t mount;
        char name[1024];
    } out;
    if (getattrlist(path, &list, &out, sizeof(out), FSOPT_NOFOLLOW | FSOPT_ATTR_CMN_EXTENDED)) return 1;
    return out.type != 2 || out.mount != expected || out.ref.attr_dataoffset != 12 ||
           out.ref.attr_length != strlen(path) + 1 || memcmp(path, out.name, strlen(path) + 1);
}

static int root_mount(void) { return mount_query("/", DIR_MNTSTATUS_MNTPOINT); }
static int bundle_mount(void) { return mount_query(bundle, 0); }

static int root_fd;

static int volume_caps(void) {
    struct attrlist list = {.bitmapcount = ATTR_BIT_MAP_COUNT, .volattr = ATTR_VOL_CAPABILITIES};
    struct { uint32_t size; vol_capabilities_attr_t capabilities; } out;
    return fgetattrlist(root_fd, &list, &out, sizeof(out), 0) || out.size != sizeof(out) ||
           !(out.capabilities.capabilities[VOL_CAPABILITIES_INTERFACES] & VOL_CAP_INT_ATTRLIST);
}

static int bundle_stat(void) {
    struct stat st;
    return stat(bundle, &st) || !S_ISDIR(st.st_mode);
}

static const char resources[] = "/System/Library/CoreServices/Finder.app/Contents/Resources";

static int resources_access(void) {
    return access(resources, R_OK | X_OK);
}

static int resources_open(void) {
    int fd = open(resources, O_RDONLY | O_DIRECTORY);
    if (fd < 0) return 1;
    struct stat st;
    int error = fstat(fd, &st) || !S_ISDIR(st.st_mode);
    return close(fd) || error;
}

// A login shell reads the timezone through a chain of system symlinks.
static int timezone_stat(void) {
    struct stat st;
    return stat("/etc/localtime", &st) || !S_ISREG(st.st_mode);
}

static int timezone_open(void) {
    int fd = open("/etc/localtime", O_RDONLY);
    return fd < 0 || close(fd);
}

static const char framework_link[] = "/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation";

static int framework_lstat(void) {
    struct stat st;
    return lstat(framework_link, &st) || !S_ISLNK(st.st_mode);
}

static int framework_readlink(void) {
    char text[256];
    ssize_t n = readlink(framework_link, text, sizeof(text));
    return n <= 0 || (size_t)n >= sizeof(text) || text[0] == '/';
}

static int bundle_info(void) {
    struct attrlist list = {.bitmapcount = ATTR_BIT_MAP_COUNT,
                            .commonattr = ATTR_CMN_DEVID | ATTR_CMN_FILEID | ATTR_CMN_FULLPATH};
    struct {
        uint32_t size, device;
        uint64_t ino;
        attrreference_t ref;
        char name[1024];
    } out;
    return getattrlist(bundle, &list, &out, sizeof(out), 0) || !out.ino ||
           out.ref.attr_dataoffset != sizeof(out.ref) || out.ref.attr_length != sizeof(bundle) ||
           memcmp(out.name, bundle, sizeof(bundle));
}

int main(void) {
    static const struct { const char *name; int (*call)(void); } cases[] = {
        {"root.caps.fd", volume_caps}, {"root.mount", root_mount}, {"bundle.mount", bundle_mount},
        {"bundle.info", bundle_info}, {"bundle.stat", bundle_stat},
        {"resources.access", resources_access}, {"resources.open", resources_open},
        {"timezone.stat", timezone_stat}, {"timezone.open", timezone_open},
        {"framework.lstat", framework_lstat}, {"framework.readlink", framework_readlink},
    };
    root_fd = open("/", O_RDONLY | O_DIRECTORY);
    if (root_fd < 0) return 1;
    enum { COUNT = sizeof(cases) / sizeof(cases[0]), ITERATIONS = 20, BATCHES = 10 };
    uint64_t timings[BATCHES][COUNT];
    // Rotate the first case. Batch zero warms up every path before timing.
    for (int batch = 0; batch <= BATCHES; ++batch) {
        for (int slot = 0; slot < COUNT; ++slot) {
            int i = (batch + slot) % COUNT;
            uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC);
            for (int j = 0; j < ITERATIONS; ++j) {
                if (cases[i].call()) {
                    fprintf(stderr, "%s gave an unexpected result\n", cases[i].name);
                    return 1;
                }
            }
            if (batch) timings[batch - 1][i] = clock_gettime_nsec_np(CLOCK_MONOTONIC) - start;
        }
    }
    for (int i = 0; i < COUNT; ++i) {
        printf("%s", cases[i].name);
        for (int j = 0; j < BATCHES; ++j) printf(" %.2f", (double)timings[j][i] / ITERATIONS);
        puts("");
    }
    return close(root_fd) != 0;
}
