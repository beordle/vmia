// A freshly created anonymous pipe can be opened through procfs by its unprivileged owner.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/fsuid.h>
#include <sys/stat.h>
#include <unistd.h>

enum { CREATOR_UID = 1234, CREATOR_GID = 5678, NONOWNER = 65534 };

static int fail(const char *operation) {
    perror(operation);
    return 1;
}

static int check_owner(void) {
    int ends[2];
    if (pipe(ends) < 0) return fail("pipe");
    if (close(ends[1]) < 0) return fail("close writer");

    char path[64];
    snprintf(path, sizeof(path), "/proc/self/fd/%d", ends[0]);
    struct stat status;
    if (stat(path, &status) < 0) return fail("stat procfd");
    printf("pipe owner %u:%u caller %u:%u mode %04o\n",
           (unsigned)status.st_uid, (unsigned)status.st_gid, (unsigned)geteuid(), (unsigned)getegid(),
           (unsigned)(status.st_mode & 0777));
    if (!S_ISFIFO(status.st_mode) || status.st_uid != geteuid() || status.st_gid != getegid() ||
        (status.st_mode & 0777) != 0600) return 1;

    int reopened = open(path, O_RDONLY | O_CLOEXEC);
    if (reopened < 0) return fail("open procfd");
    if (close(ends[0]) < 0) return fail("close original");
    char byte;
    if (read(reopened, &byte, sizeof(byte)) != 0) return fail("read EOF");
    return close(reopened) < 0 ? fail("close reopened") : 0;
}

static int reopen_reader(int source, int flags) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/self/fd/%d", source);
    return open(path, O_RDONLY | flags);
}

static int check_reopen(int change_creds, const char *gate) {
    if (change_creds) {
        // The creator's filesystem credentials differ from its effective and post-restore IDs.
        setfsgid(CREATOR_GID);
        setfsuid(CREATOR_UID);
        if (setfsuid(-1) != CREATOR_UID || setfsgid(-1) != CREATOR_GID)
            return fail("set creator filesystem credentials");
    }
    int ends[2];
    if (pipe2(ends, O_NONBLOCK) < 0) return fail("pipe2");
    if (change_creds) {
        setfsuid(geteuid());
        setfsgid(getegid());
    }
    if (gate && fcntl(ends[1], F_SETPIPE_SZ, 4096) != 4096) return fail("set portable pipe capacity");
    int first = reopen_reader(ends[0], O_CLOEXEC);
    if (first < 0) return fail("reopen from reader");
    int second = reopen_reader(ends[1], O_NONBLOCK);
    if (second < 0) return fail("reopen from writer");

    struct stat owner;
    if (fstat(first, &owner) < 0) return fail("fstat reopened pipe");
    if (write(ends[1], "abc", 3) != 3) return fail("write original");
    if (change_creds) {
        if (owner.st_uid != CREATOR_UID || owner.st_gid != CREATOR_GID) {
            fprintf(stderr, "pipe owner after resetting filesystem credentials is %u:%u\n",
                    (unsigned)owner.st_uid, (unsigned)owner.st_gid);
            return 1;
        }
        if (setgid(NONOWNER) < 0 || setuid(NONOWNER) < 0) return fail("drop privileges");
        printf("ready: owner %u:%u caller %u:%u\n",
               (unsigned)owner.st_uid, (unsigned)owner.st_gid, (unsigned)geteuid(), (unsigned)getegid());
        fflush(stdout);
        if (gate) while (access(gate, F_OK)) usleep(10000);
        const int descriptions[] = {ends[0], ends[1], first, second};
        struct stat inode;
        if (fstat(ends[1], &inode) < 0) return fail("fstat original writer");
        for (unsigned i = 0; i < sizeof(descriptions) / sizeof(descriptions[0]); ++i) {
            struct stat current;
            if (fstat(descriptions[i], &current) < 0) return fail("fstat pipe description");
            if (!S_ISFIFO(current.st_mode) || (current.st_mode & 0777) != 0600 ||
                current.st_ino != inode.st_ino || current.st_dev != inode.st_dev ||
                current.st_uid != CREATOR_UID || current.st_gid != CREATOR_GID) {
                fprintf(stderr, "pipe fd %d has unexpected inode, mode or owner %u:%u\n", descriptions[i],
                        (unsigned)current.st_uid, (unsigned)current.st_gid);
                return 1;
            }
        }
        if (geteuid() != NONOWNER || getegid() != NONOWNER) return 1;
        if (reopen_reader(second, O_NONBLOCK) != -1 || errno != EACCES)
            return fail("reopen by nonowner");
        printf("%s owner %u:%u\n", gate ? "restored" : "retained", (unsigned)inode.st_uid, (unsigned)inode.st_gid);
    }

    int original_flags = fcntl(ends[0], F_GETFL);
    int first_flags = fcntl(first, F_GETFL);
    int second_flags = fcntl(second, F_GETFL);
    printf("original=%#o reopened=%#o reopened-from-writer=%#o\n", original_flags, first_flags, second_flags);
    if (original_flags < 0 || first_flags < 0 || second_flags < 0 ||
        !(original_flags & O_NONBLOCK) || (first_flags & O_NONBLOCK) ||
        (second_flags & (O_ACCMODE | O_NONBLOCK)) != (O_RDONLY | O_NONBLOCK) ||
        fcntl(first, F_GETFD) != FD_CLOEXEC) return 1;
    if (fcntl(second, F_SETFL, 0) < 0) return fail("clear reopened O_NONBLOCK");
    if (fcntl(ends[0], F_GETFL) != original_flags || fcntl(first, F_GETFL) != first_flags ||
        fcntl(second, F_GETFL) != (second_flags & ~O_NONBLOCK)) return 1;

    if (close(ends[0]) < 0 || close(ends[1]) < 0) return fail("close original pair");
    char byte = 0;
    if (read(first, &byte, 1) != 1 || byte != 'a') return fail("first reopened read");
    char tail[2];
    if (read(second, tail, sizeof(tail)) != sizeof(tail) || memcmp(tail, "bc", sizeof(tail)))
        return fail("second reopened read");
    if (read(first, &byte, 1) != 0 || read(second, &byte, 1) != 0) return fail("reopened EOF");
    puts("one queue shared by two independently opened descriptions");
    if (close(first) < 0 || close(second) < 0) return fail("close reopened descriptions");
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 1) return check_owner();
    if (argc == 2 && !strcmp(argv[1], "reopen")) return check_reopen(0, NULL);
    if (argc == 2 && !strcmp(argv[1], "creator")) return check_reopen(1, NULL);
    if (argc == 3 && !strcmp(argv[1], "snapshot")) return check_reopen(1, argv[2]);
    return 2;
}
