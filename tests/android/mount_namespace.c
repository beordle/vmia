#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: ", __LINE__); perror(#expr); exit(1); } } while (0)

static _Atomic unsigned *steps;
enum { START_THREAD, DONE_THREAD, UP, DOWN, LANES };
static char base[] = "/dev/vmia-mount-ns.XXXXXX", local[96], later[96], shared[96], tag[104];
static char before[64];

static void send_step(unsigned lane) {
    atomic_fetch_add_explicit(&steps[lane], 1, memory_order_release);
}

static void wait_step(unsigned lane, unsigned step) {
    while (atomic_load_explicit(&steps[lane], memory_order_acquire) < step) sched_yield();
}

static void ns(char *out) {
    ssize_t n = readlink("/proc/thread-self/ns/mnt", out, 63);
    CHECK(n > 0 && n < 63);
    out[n] = 0;
}

static void *old_namespace(void *arg) {
    (void)arg;
    wait_step(START_THREAD, 1);
    char name[64];
    ns(name);
    CHECK(!strcmp(name, before));
    char private_tag[104];
    snprintf(private_tag, sizeof(private_tag), "%s/private", local);
    CHECK(access(private_tag, F_OK) < 0);
    send_step(DONE_THREAD);
    return NULL;
}

int main(void) {
    CHECK(mkdtemp(base));
    CHECK(!mount("tmpfs", base, "tmpfs", 0, "mode=0755"));
    CHECK(!mount(NULL, base, NULL, MS_SHARED, NULL));
    snprintf(local, sizeof(local), "%s/local", base);
    snprintf(later, sizeof(later), "%s/later", base);
    snprintf(shared, sizeof(shared), "%s/shared", base);
    snprintf(tag, sizeof(tag), "%s/tag", later);
    CHECK(!mkdir(local, 0755) && !mkdir(later, 0755) && !mkdir(shared, 0755));
    steps = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(steps != MAP_FAILED);
    ns(before);

    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        pthread_t sibling;
        CHECK(!pthread_create(&sibling, NULL, old_namespace, NULL));
        CHECK(!unshare(CLONE_NEWNS));
        char after[64];
        ns(after);
        CHECK(strcmp(before, after));
        CHECK(!mount("tmpfs", shared, "tmpfs", 0, "mode=0755"));
        send_step(UP);
        wait_step(DOWN, 1);
        CHECK(!mount(NULL, base, NULL, MS_REC | MS_SLAVE, NULL));
        CHECK(!mount("tmpfs", local, "tmpfs", 0, "mode=0755"));
        char private_tag[104];
        snprintf(private_tag, sizeof(private_tag), "%s/private", local);
        CHECK(!mkdir(private_tag, 0755));
        CHECK(!mount(private_tag, shared, NULL, MS_BIND, NULL));
        CHECK(!chdir(shared));
        CHECK(!mkdir("through-alias", 0755));
        char through_source[128];
        snprintf(through_source, sizeof(through_source), "%s/through-alias", private_tag);
        CHECK(!access(through_source, F_OK));
        CHECK(!chdir("/") && !umount2(shared, MNT_DETACH));
        send_step(START_THREAD);
        wait_step(DONE_THREAD, 1);
        CHECK(!pthread_join(sibling, NULL));
        send_step(UP);
        wait_step(DOWN, 2);
        CHECK(!access(tag, F_OK));
        _exit(0);
    }

    wait_step(UP, 1);
    char shared_tag[104];
    snprintf(shared_tag, sizeof(shared_tag), "%s/shared-data", shared);
    CHECK(!mkdir(shared_tag, 0755));
    CHECK(!umount2(shared, MNT_DETACH));
    send_step(DOWN);
    wait_step(UP, 2);
    CHECK(!mount("tmpfs", later, "tmpfs", 0, "mode=0755"));
    CHECK(!mkdir(tag, 0755));
    send_step(DOWN);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(!umount2(later, MNT_DETACH) && !umount2(base, MNT_DETACH) && !rmdir(base));
    puts("mount namespaces: per-thread filesystem context, shared peers and one-way propagation passed");
    return 0;
}
