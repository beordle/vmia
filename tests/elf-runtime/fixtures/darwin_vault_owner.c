// Shadow only, in a private upper. An ordinary caller owns the directory
// but has no signed storage entitlement, even when the label matches.
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/attr.h>
#include <sys/stat.h>
#include <unistd.h>

extern int __mac_syscall(const char *policy, int call, void *request);
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "vault check failed at line %d, errno %d\n", __LINE__, errno); return 1; } } while (0)

int main(void) {
    enum { vault = 0x80 };
    const char *label = "test.example.dv";
    int parent = open("/private/var/folders/xx/vmia/0", O_SEARCH | O_CLOEXEC);
    CHECK(parent >= 0);
    CHECK(!mkdirat(parent, label, 0700));
    int fd = openat(parent, label, O_SEARCH | O_CLOEXEC);
    CHECK(fd >= 0);
    struct attrlist list = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_FLAGS};
    const char *path = "/private/var/folders/xx/vmia/0/test.example.dv";
    uint32_t bits = vault;
    struct { uint32_t length, flags; } result = {0};
    CHECK(!setattrlist(path, &list, &bits, sizeof(bits), FSOPT_NOFOLLOW));
    CHECK(!getattrlist(path, &list, &result, sizeof(result), 0));
    CHECK(result.length == sizeof(result) && result.flags == vault);
    bits = 0;
    CHECK(!fsetattrlist(fd, &list, &bits, sizeof(bits), 0));
    CHECK(!getattrlist(path, &list, &result, sizeof(result), 0) && !result.flags);
    CHECK(!fchown(parent, 501, 20) && !fchown(fd, 501, 20) && !seteuid(501));
    struct stat status;
    CHECK(!fstat(fd, &status) && status.st_uid == geteuid() && geteuid() != 0);
    struct { uint64_t fd; const char *label; } request = {fd, label};
    CHECK(__mac_syscall("Sandbox", 0x105, &request) == -1 && errno == EPERM);
    request.label = "different.example";
    CHECK(__mac_syscall("Sandbox", 0x105, &request) == -1 && errno == EPERM);
    uint64_t directory = (uint64_t)fd;
    CHECK(__mac_syscall("Sandbox", 0x4b, &directory) == -1 && errno == EPERM);
    directory = UINT64_MAX;
    CHECK(__mac_syscall("Sandbox", 0x4b, &directory) == -1 && errno == EBADF);
    char text[33] = "0123456789abcdef0123456789abcdef";
    struct { const char *name; uint64_t kind; const char *path; uint64_t flags; char *output; uint64_t pid, version; }
        issue = {"com.apple.sandbox.container", 0, "/Users/test/Library/Containers/com.example.app/Data",
                 0x30020, text, (uint64_t)getpid(), 1};
    CHECK(__mac_syscall("Sandbox", 5, &issue) == -1 && errno == EPERM);
    uint64_t handle = 0;
    struct { const char *text; uint64_t length; uint64_t *output; } consume = {text, sizeof(text), &handle};
    CHECK(__mac_syscall("Sandbox", 6, &consume) == -1 && errno == EPERM);
    CHECK(handle == 0);
    consume.output = NULL;
    CHECK(__mac_syscall("Sandbox", 6, &consume) == -1 && errno == EFAULT);
    uint64_t release[3] = {1, 0, 0};
    CHECK(__mac_syscall("Sandbox", 7, release) == -1 && errno == EINVAL);
    bits = vault;
    CHECK(setattrlist(path, &list, &bits, sizeof(bits), 0) == -1 && errno == EPERM);
    CHECK(fsetattrlist(fd, &list, &bits, sizeof(bits), 0) == -1 && errno == EPERM);
    CHECK(fchflags(fd, vault) == -1 && errno == EPERM);
    CHECK(fchflags(fd, SF_NOUNLINK | vault) == -1 && errno == EPERM);
    CHECK(!fstat(fd, &status) && !(status.st_flags & (SF_NOUNLINK | vault)));
    CHECK(!close(fd) && !unlinkat(parent, label, AT_REMOVEDIR) && !close(parent));
    return 0;
}
