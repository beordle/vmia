#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

static int install_seccomp_deny_getgid(void) {
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
        perror("PR_SET_NO_NEW_PRIVS");
        return -1;
    }
    struct sock_filter filter[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (offsetof(struct seccomp_data, nr))),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_getgid, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog prog = {
        .len = (unsigned short)(sizeof(filter) / sizeof(filter[0])),
        .filter = filter,
    };
    if (prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) != 0) {
        perror("PR_SET_SECCOMP");
        return -1;
    }
    return 0;
}

int main(void) {
    // 1. Unlinked open regular file with data and non-zero offset.
    int ufd = open("/tmp/unlinked_snap.dat", O_CREAT | O_RDWR | O_TRUNC, 0600);
    if (ufd < 0) { perror("open unlinked"); return 1; }
    if (write(ufd, "UNLINKED_HELLO", 14) != 14) { perror("write unlinked"); return 2; }
    if (unlink("/tmp/unlinked_snap.dat") != 0) { perror("unlink"); return 3; }
    if (lseek(ufd, 9, SEEK_SET) != 9) { perror("lseek unlinked"); return 4; }

    // 2. AF_UNIX connected socketpair with unread queued bytes.
    int sp[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sp) != 0) { perror("socketpair"); return 5; }
    if (write(sp[0], "UNIX_PAIR_MSG", 13) != 13) { perror("write sp[0]"); return 6; }

    // 3. AF_UNIX half-closed socketpair (peer closed before snapshot, leaving unread data).
    int hc[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, hc) != 0) { perror("socketpair hc"); return 7; }
    if (write(hc[0], "HALF_CLOSED", 11) != 11) { perror("write hc[0]"); return 8; }
    close(hc[0]);

    // 4. AF_UNIX bound + listening abstract socket.
    int lsock = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (lsock < 0) { perror("socket abstract"); return 9; }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    const char *aname = "vmia_snap_unix_test";
    size_t alen = strlen(aname);
    memcpy(addr.sun_path + 1, aname, alen);
    socklen_t addrlen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + alen);
    if (bind(lsock, (struct sockaddr *)&addr, addrlen) != 0) { perror("bind abstract"); return 10; }
    if (listen(lsock, 8) != 0) { perror("listen abstract"); return 11; }

    // 5. chroot into /subroot (which holds /marker.txt).
    if (chroot("/subroot") != 0) { perror("chroot"); return 12; }
    if (chdir("/") != 0) { perror("chdir /"); return 13; }

    // 6. Install seccomp-BPF filter blocking SYS_getgid with EPERM.
    if (install_seccomp_deny_getgid() != 0) return 14;
    errno = 0;
    if (syscall(SYS_getgid) != -1 || errno != EPERM) {
        fprintf(stderr, "FAIL: pre-snapshot seccomp did not block getgid (errno=%d)\n", errno);
        return 15;
    }

    printf("READY\n");
    fflush(stdout);

    // Wait for host harness to snapshot, write /subroot/go, and restore.
    while (access("/go", F_OK) != 0) usleep(20000);

    // --- Post-restore verification ---

    // Verify 1: seccomp-BPF filter survived restore.
    errno = 0;
    if (syscall(SYS_getgid) != -1 || errno != EPERM) {
        fprintf(stderr, "FAIL: post-restore seccomp did not block getgid (errno=%d)\n", errno);
        return 20;
    }

    // Verify 2: chroot survived restore.
    int mfd = open("/marker.txt", O_RDONLY);
    if (mfd < 0) { perror("FAIL: open /marker.txt after chroot restore"); return 21; }
    char mbuf[64] = {0};
    ssize_t mn = read(mfd, mbuf, sizeof(mbuf) - 1);
    close(mfd);
    if (mn <= 0 || strstr(mbuf, "CHROOT_MARKER_OK") == NULL) {
        fprintf(stderr, "FAIL: chroot marker mismatch: '%s'\n", mbuf);
        return 22;
    }

    // Verify 3: unlinked open file survived restore with exact offset, content, and writability.
    char ubuf[32] = {0};
    if (read(ufd, ubuf, 5) != 5 || memcmp(ubuf, "HELLO", 5) != 0) {
        fprintf(stderr, "FAIL: unlinked offset/read mismatch: '%s'\n", ubuf);
        return 23;
    }
    if (lseek(ufd, 0, SEEK_SET) != 0) { perror("lseek 0"); return 24; }
    memset(ubuf, 0, sizeof(ubuf));
    if (read(ufd, ubuf, 14) != 14 || memcmp(ubuf, "UNLINKED_HELLO", 14) != 0) {
        fprintf(stderr, "FAIL: unlinked full read mismatch: '%s'\n", ubuf);
        return 25;
    }
    if (write(ufd, "!", 1) != 1) { perror("FAIL: unlinked write after restore"); return 26; }

    // Verify 4a: AF_UNIX socketpair unread bytes + bidirectional traffic after restore.
    char sbuf[32] = {0};
    if (read(sp[1], sbuf, 13) != 13 || memcmp(sbuf, "UNIX_PAIR_MSG", 13) != 0) {
        fprintf(stderr, "FAIL: sp[1] unread bytes mismatch: '%s'\n", sbuf);
        return 27;
    }
    if (write(sp[1], "AFTER_RESTORE", 13) != 13) { perror("FAIL: write sp[1]"); return 28; }
    memset(sbuf, 0, sizeof(sbuf));
    if (read(sp[0], sbuf, 13) != 13 || memcmp(sbuf, "AFTER_RESTORE", 13) != 0) {
        fprintf(stderr, "FAIL: sp[0] read after restore mismatch: '%s'\n", sbuf);
        return 29;
    }

    // Verify 4b: AF_UNIX half-closed unread bytes followed by EOF.
    memset(sbuf, 0, sizeof(sbuf));
    if (read(hc[1], sbuf, 11) != 11 || memcmp(sbuf, "HALF_CLOSED", 11) != 0) {
        fprintf(stderr, "FAIL: hc[1] unread bytes mismatch: '%s'\n", sbuf);
        return 30;
    }
    if (read(hc[1], sbuf, 1) != 0) {
        fprintf(stderr, "FAIL: hc[1] did not return EOF\n");
        return 31;
    }

    // Verify 4c: AF_UNIX listening abstract socket accepts a new client after restore.
    int csock = socket(AF_UNIX, SOCK_STREAM, 0);
    if (csock < 0) { perror("socket client"); return 32; }
    if (connect(csock, (struct sockaddr *)&addr, addrlen) != 0) {
        perror("FAIL: connect restored abstract listener");
        return 33;
    }
    int asock = accept(lsock, NULL, NULL);
    if (asock < 0) { perror("FAIL: accept restored abstract listener"); return 34; }
    if (write(csock, "PING", 4) != 4) { perror("write csock"); return 35; }
    memset(sbuf, 0, sizeof(sbuf));
    if (read(asock, sbuf, 4) != 4 || memcmp(sbuf, "PING", 4) != 0) {
        fprintf(stderr, "FAIL: accepted socket read mismatch: '%s'\n", sbuf);
        return 36;
    }

    close(asock);
    close(csock);
    close(lsock);
    close(hc[1]);
    close(sp[0]);
    close(sp[1]);
    close(ufd);

    printf("SNAPSHOT_BOUNDARY_ALL_OK\n");
    return 0;
}
