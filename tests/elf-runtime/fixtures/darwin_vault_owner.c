// Shadow only, in a private upper. An ordinary caller owns the directory
// but has no signed storage entitlement, even when the label matches.
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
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
    CHECK(!fchown(parent, 501, 20) && !fchown(fd, 501, 20) && !seteuid(501));
    struct stat status;
    CHECK(!fstat(fd, &status) && status.st_uid == geteuid() && geteuid() != 0);
    struct { uint64_t fd; const char *label; } request = {fd, label};
    CHECK(__mac_syscall("Sandbox", 0x105, &request) == -1 && errno == EPERM);
    CHECK(fchflags(fd, vault) == -1 && errno == EPERM);
    CHECK(fchflags(fd, SF_NOUNLINK | vault) == -1 && errno == EPERM);
    CHECK(!fstat(fd, &status) && !(status.st_flags & (SF_NOUNLINK | vault)));
    CHECK(!close(fd) && !unlinkat(parent, label, AT_REMOVEDIR) && !close(parent));
    return 0;
}
