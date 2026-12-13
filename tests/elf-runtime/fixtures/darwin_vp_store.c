// Disposable synthetic records only. No IOKit user client or host credentials.
#include "host/darwin/vp_store.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "VP store check failed at line %d\n", __LINE__); return 1; } } while (0)

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "--seed")) {
        int upper = open(argv[2], O_RDONLY | O_DIRECTORY);
        CHECK(upper >= 0);
        unsigned char key[DARWIN_VP_KEY_SIZE];
        CHECK(fread(key, 1, sizeof(key), stdin) == sizeof(key) && getchar() == EOF);
        DarwinVPStore store;
        uuid_t candidate;
        uuid_generate_random(candidate);
        CHECK(!darwin_vp_store_open(&store, upper, candidate, key));
        for (unsigned i = 0; i < DARWIN_VP_DOMAIN_COUNT; ++i)
            CHECK(!darwin_vp_store_commit(&store, i, 0, &i, sizeof(i)));
        darwin_vp_store_close(&store);
        close(upper);
        return 0;
    }
    CHECK(argc == 3);
    int a = open(argv[1], O_RDONLY | O_DIRECTORY), b = open(argv[2], O_RDONLY | O_DIRECTORY);
    CHECK(a >= 0 && b >= 0);
    uuid_t one, two;
    uuid_generate_random(one);
    uuid_generate_random(two);
    DarwinVPStore first, second, reopened;
    CHECK(!darwin_vp_store_init(&first, a, one) && !darwin_vp_store_init(&second, b, two));
    CHECK(uuid_compare(first.platform, second.platform));
    const unsigned char sample[] = {0, 0x71, 0xfe, 3};
    unsigned char out[16] = {0};
    uint64_t rev = 0;
    size_t n = sizeof(out);
    CHECK(!darwin_vp_store_read(&first, DARWIN_VP_KEYSTORE, &rev, out, &n) && !n && !rev);
    CHECK(!darwin_vp_store_commit(&first, DARWIN_VP_KEYSTORE, 0, sample, sizeof(sample)));
    CHECK(!darwin_vp_store_init(&reopened, a, two) && !uuid_compare(first.platform, reopened.platform));
    n = 1;
    CHECK(darwin_vp_store_read(&reopened, DARWIN_VP_KEYSTORE, &rev, out, &n) == ERANGE && n == sizeof(sample));
    CHECK(!darwin_vp_store_read(&reopened, DARWIN_VP_KEYSTORE, &rev, out, &n));
    CHECK(rev == 1 && n == sizeof(sample) && !memcmp(out, sample, n));
    CHECK(!darwin_vp_store_read(&second, DARWIN_VP_KEYSTORE, &rev, out, &n) && !n && !rev);
    CHECK(!darwin_vp_store_read(&first, DARWIN_VP_CREDENTIAL_MANAGER, &rev, out, &n) && !n && !rev);
    CHECK(darwin_vp_store_commit(&first, DARWIN_VP_KEYSTORE, 0, NULL, 0) == EAGAIN);
    CHECK(darwin_vp_store_commit(&first, DARWIN_VP_DOMAIN_COUNT, 1, NULL, 0) == EINVAL);
    CHECK(darwin_vp_store_commit(&first, DARWIN_VP_KEYSTORE, 1, sample, DARWIN_VP_MAX_SEALED + 1) == EINVAL);
    int winners = 0;
    for (int i = 0; i < 4; ++i) {
        pid_t pid = fork();
        CHECK(pid >= 0);
        if (!pid) {
            int rc = darwin_vp_store_commit(&first, DARWIN_VP_KEYSTORE, 1, &i, sizeof(i));
            _exit(!rc ? 0 : rc == EAGAIN ? 1 : 2);
        }
    }
    for (int i = 0; i < 4; ++i) {
        int status;
        CHECK(wait(&status) > 0 && WIFEXITED(status) && WEXITSTATUS(status) < 2);
        winners += WEXITSTATUS(status) == 0;
    }
    CHECK(winners == 1);
    CHECK(!darwin_vp_store_commit(&first, DARWIN_VP_KEYSTORE, 2, NULL, 0));
    CHECK(!darwin_vp_store_read(&first, DARWIN_VP_KEYSTORE, &rev, out, &n) && !n && rev == 3);
    CHECK(darwin_vp_store_commit(&first, DARWIN_VP_KEYSTORE, 0, sample, sizeof(sample)) == EAGAIN);
    const char *slot = "org.vmia.darwin.vp-keystore";
    unsigned char raw[256];
    ssize_t len = fgetxattr(a, slot, raw, sizeof(raw), 0, 0);
    CHECK(len > 0 && !fsetxattr(b, slot, raw, (size_t)len, 0, XATTR_CREATE));
    CHECK(darwin_vp_store_init(&reopened, b, two) == EINVAL);
    const char *other = "org.vmia.darwin.vp-credential-manager";
    CHECK(!fsetxattr(a, other, raw, (size_t)len, 0, XATTR_CREATE));
    CHECK(darwin_vp_store_init(&reopened, a, one) == EINVAL);
    CHECK(!fremovexattr(a, other, 0));
    CHECK(!darwin_vp_store_commit(&first, DARWIN_VP_CREDENTIAL_MANAGER, 0, sample, sizeof(sample)));
    n = sizeof(out);
    CHECK(!darwin_vp_store_read(&first, DARWIN_VP_CREDENTIAL_MANAGER, &rev, out, &n));
    CHECK(rev == 1 && n == sizeof(sample) && !memcmp(out, sample, n));
    CHECK(!fremovexattr(b, "org.vmia.darwin.platform-uuid", 0));
    CHECK(darwin_vp_store_init(&reopened, b, two) == EINVAL);
    CHECK(fgetxattr(b, "org.vmia.darwin.platform-uuid", NULL, 0, 0, 0) < 0 && errno == ENOATTR);
    CHECK(!fsetxattr(a, slot, sample, sizeof(sample), 0, XATTR_REPLACE));
    CHECK(darwin_vp_store_init(&reopened, a, one) == EINVAL);
    CHECK(darwin_vp_store_commit(&first, DARWIN_VP_KEYSTORE, 3, NULL, 0) == EINVAL);
    CHECK(fgetxattr(a, slot, raw, sizeof(raw), 0, 0) == sizeof(sample) && !memcmp(raw, sample, sizeof(sample)));
    // Even a valid legacy credential record must not be accepted as keyed.
    CHECK(!fremovexattr(a, slot, 0));
    unsigned char key[32], wrong[32];
    arc4random_buf(key, sizeof(key));
    arc4random_buf(wrong, sizeof(wrong));
    CHECK(darwin_vp_store_open(&reopened, a, one, key) == EACCES);
    CHECK(!fremovexattr(a, other, 0));
    CHECK(!darwin_vp_store_open(&first, a, one, key));
    CHECK(!darwin_vp_store_commit(&first, DARWIN_VP_KEYSTORE, 0, sample, sizeof(sample)));
    CHECK(darwin_vp_store_init(&reopened, a, one) == EACCES);
    CHECK(darwin_vp_store_open(&reopened, a, one, wrong) == EACCES);
    CHECK(!darwin_vp_store_open(&reopened, a, one, key));
    n = sizeof(out);
    CHECK(!darwin_vp_store_read(&reopened, DARWIN_VP_KEYSTORE, &rev, out, &n));
    CHECK(n == sizeof(sample) && rev == 1 && !memcmp(out, sample, n));
    len = fgetxattr(a, slot, raw, sizeof(raw), 0, 0);
    CHECK(len > 40 && !memcmp(raw, "VPS2", 4));
    raw[4] = DARWIN_VP_CREDENTIAL_MANAGER;
    CHECK(!fsetxattr(a, other, raw, (size_t)len, 0, XATTR_CREATE));
    CHECK(darwin_vp_store_open(&reopened, a, one, key) == EACCES);
    CHECK(!fremovexattr(a, other, 0));
    raw[4] = DARWIN_VP_KEYSTORE;
    raw[40] ^= 1;
    CHECK(!fsetxattr(a, slot, raw, (size_t)len, 0, XATTR_REPLACE));
    CHECK(darwin_vp_store_open(&reopened, a, one, key) == EACCES);
    raw[40] ^= 1;
    raw[len - 1] ^= 1;
    CHECK(!fsetxattr(a, slot, raw, (size_t)len, 0, XATTR_REPLACE));
    memset(out, 0xab, sizeof(out));
    CHECK(darwin_vp_store_read(&reopened, DARWIN_VP_KEYSTORE, &rev, out, &n) == EACCES && out[0] == 0xab);
    CHECK(darwin_vp_store_commit(&reopened, DARWIN_VP_KEYSTORE, 1, NULL, 0) == EACCES);
    raw[len - 1] ^= 1;
    raw[24] ^= 2; // authenticated revision
    CHECK(!fsetxattr(a, slot, raw, (size_t)len, 0, XATTR_REPLACE));
    CHECK(darwin_vp_store_open(&reopened, a, one, key) == EACCES);
    raw[24] ^= 2;
    CHECK(!fsetxattr(a, slot, raw, (size_t)len, 0, XATTR_REPLACE));
    CHECK(!darwin_vp_store_commit(&first, DARWIN_VP_KEYSTORE, 1, NULL, 0));
    CHECK(!darwin_vp_store_read(&first, DARWIN_VP_KEYSTORE, &rev, NULL, &n) && rev == 2 && !n);
    CHECK(darwin_vp_store_open(&reopened, a, one, wrong) == EACCES);
    darwin_vp_store_close(&first);
    darwin_vp_store_close(&reopened);
    close(a);
    close(b);
    return 0;
}
