// Runs a program as systemd's RestrictSUIDSGID=yes runs a service (the CI runner's,
// .github/runner/service.conf): a seccomp filter makes every call that would give a file a
// set-user-ID or set-group-ID bit fail with EPERM: chmod, fchmod, fchmodat, fchmodat2, mkdir,
// mkdirat, mknod, mknodat, open, openat and creat with S_ISUID or S_ISGID in their mode. (systemd
// looks at open's mode only with O_CREAT; this looks at it always, which is stricter.) For
// tests/linux/run.sh, built for the host:
//
//   restrict_suid PROGRAM [ARG...]
#include <errno.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <stddef.h>
#include <stdio.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef SYS_fchmodat2
#define SYS_fchmodat2 452
#endif

int main(int argc, char **argv) {
    static const struct {
        int number, mode; // the call, and which argument is its mode
    } calls[] = {
        {SYS_chmod, 1}, {SYS_fchmod, 1}, {SYS_fchmodat, 2}, {SYS_fchmodat2, 2}, {SYS_mkdir, 1}, {SYS_mkdirat, 2},
        {SYS_mknod, 1}, {SYS_mknodat, 2}, {SYS_open, 2},    {SYS_openat, 3},    {SYS_creat, 1},
    };
    enum { CALLS = sizeof(calls) / sizeof(calls[0]), EACH = 4 };
    struct sock_filter filter[3 + CALLS * EACH + 2];
    unsigned at = 0;
    filter[at++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch));
    filter[at++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_X86_64, 1, 0);
    filter[at++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW);
    for (unsigned index = 0; index < CALLS; ++index) {
        // Not this call: the next one. This call with a set-ID bit: past the other calls and the
        // allow, to EPERM.
        unsigned after = (CALLS - index - 1) * EACH;
        filter[at++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
        filter[at++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (unsigned)calls[index].number, 0, 2);
        filter[at++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
                                                    offsetof(struct seccomp_data, args[calls[index].mode]));
        filter[at++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, S_ISUID | S_ISGID, after + 1, 0);
    }
    filter[at++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW);
    filter[at++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM);
    struct sock_fprog program = {(unsigned short)at, filter};
    if (argc < 2) {
        fprintf(stderr, "usage: restrict_suid PROGRAM [ARG...]\n");
        return 2;
    }
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) || prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program)) {
        perror("restrict_suid: seccomp");
        return 125;
    }
    execvp(argv[1], argv + 1);
    perror("restrict_suid: exec");
    return 126;
}
