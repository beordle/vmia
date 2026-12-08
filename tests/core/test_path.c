// Guest path normalisation (kernel_path_normalize). Stage 3 builds path resolution on it.

#include "check.h"
#include "linux_errno.h"
#include "../../runtime/core/fd/files.h"

#include <string.h>

static int same(const char *cwd, const char *path, const char *expected, int expect_dir) {
    char out[256];
    int dir = -1;
    int err = kernel_path_normalize(cwd, path, out, sizeof(out), &dir);
    if (err || strcmp(out, expected) || dir != expect_dir) {
        fprintf(stderr, "normalize(%s, %s) = %d \"%s\" dir=%d, expected \"%s\" dir=%d\n",
                cwd ? cwd : "NULL", path, err, err ? "" : out, dir, expected, expect_dir);
        return 0;
    }
    return 1;
}

int main(void) {
    CHECK(same("/", "/", "/", 1));
    CHECK(same("/", "/usr/bin", "/usr/bin", 0));
    CHECK(same("/home/u", "file", "/home/u/file", 0));
    CHECK(same("/home/u", "./a/./b", "/home/u/a/b", 0));
    CHECK(same("/home/u", "../v", "/home/v", 0));
    CHECK(same("/", "a//b///c", "/a/b/c", 0));
    CHECK(same("/", "/usr/lib/", "/usr/lib", 1));
    CHECK(same("/", "dir/.", "/dir", 0));
    CHECK(same("/a/b", "..", "/a", 0));
    // ".." never climbs above the root.
    CHECK(same("/", "../../etc", "/etc", 0));
    CHECK(same("/a", "../../../..", "/", 0));
    CHECK(same("/", "/proc/../../proc/self", "/proc/self", 0));
    // A relative path without a usable cwd starts at the root.
    CHECK(same(NULL, "x", "/x", 0));
    CHECK(same("relative", "x", "/x", 0));

    char out[256];
    CHECK_EQ(kernel_path_normalize("/", "", out, sizeof(out), NULL), -LINUX_ENOENT);
    char small[4];
    CHECK_EQ(kernel_path_normalize("/", "/abcdef", small, sizeof(small), NULL), -LINUX_ENAMETOOLONG);
    return check_result();
}
