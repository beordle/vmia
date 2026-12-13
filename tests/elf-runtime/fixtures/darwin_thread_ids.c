// Only the disposable guest exercises the privileged branch.
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/kauth.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "thread IDs line %d errno %d\n", __LINE__, errno); return 1; } } while (0)

static int unset(void) {
    uid_t uid;
    gid_t gid;
    return pthread_getugid_np(&uid, &gid) == -1 && errno == ESRCH;
}

static void *check_sibling(void *result) {
    *(int *)result = unset() && !getuid() && !geteuid();
    return NULL;
}

static int restricted_thread(void) {
    CHECK(unset());
    CHECK(!pthread_setugid_np(503, 20));
    uid_t uid;
    gid_t gid;
    CHECK(!pthread_getugid_np(&uid, &gid) && uid == 503 && gid == 20);
    CHECK(getuid() == 503 && geteuid() == 503 && getgid() == 20 && getegid() == 20);
    gid_t groups[16];
    int n = getgroups(16, groups);
    CHECK(n >= 0 && n <= 1 && (!n || groups[0] == 20));
    CHECK(pthread_setugid_np(503, 20) == -1 && errno == EPERM);
    CHECK(open("/thread-ids-private", O_RDONLY) == -1 && errno == EACCES);
    int unchanged = 0;
    pthread_t sibling;
    CHECK(!pthread_create(&sibling, NULL, check_sibling, &unchanged));
    CHECK(!pthread_join(sibling, NULL) && unchanged);
    CHECK(geteuid() == 503);
    CHECK(!pthread_setugid_np(KAUTH_UID_NONE, KAUTH_GID_NONE));
    CHECK(unset() && !geteuid());
    int fd = open("/thread-ids-private", O_RDONLY);
    CHECK(fd >= 0 && !close(fd));
    return 0;
}

static void *worker(void *result) {
    *(int *)result = restricted_thread();
    return NULL;
}

int main(int argc, char **argv) {
    CHECK(unset());
    CHECK(pthread_setugid_np(KAUTH_UID_NONE, KAUTH_GID_NONE) == -1 && errno == EPERM);
    if (geteuid()) {
        CHECK(pthread_setugid_np(getuid(), getgid()) == -1 && errno == EPERM);
        CHECK(unset());
    } else if (argc == 2 && !strcmp(argv[1], "--guest")) {
        int fd = open("/thread-ids-private", O_WRONLY | O_CREAT | O_EXCL, 0600);
        CHECK(fd >= 0 && !close(fd));
        pthread_t thread;
        int result = -1;
        CHECK(!pthread_create(&thread, NULL, worker, &result));
        CHECK(!pthread_join(thread, NULL) && !result);
        CHECK(unset() && !geteuid());
        CHECK(!unlink("/thread-ids-private"));
    }
    puts("Darwin thread IDs passed");
    return 0;
}
