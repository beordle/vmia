// Query the signed executable independently of the process's platform status.
#include <errno.h>
#include <libproc.h>
#include <mach/mach.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern int csops(pid_t, unsigned, void *, size_t);
extern int csops_audittoken(pid_t, unsigned, void *, size_t, audit_token_t *);
enum { OP_STATUS = 0, OP_CDHASH = 5, OP_ENTITLEMENTS = 7, OP_IDENTITY = 11, OP_TEAMID = 14 };
typedef struct {
    uint32_t magic, length;
    char name[128];
} Identity;

static int check(pid_t pid, int guest) {
    Identity id = {0};
    const char expected[] = "com.apple.sleep";
    uint32_t flags = 0;
    if (csops(pid, OP_STATUS, &flags, sizeof(flags))) return 2;
    if (csops(pid, OP_IDENTITY, &id, 8) != -1 || errno != ERANGE || id.magic ||
        __builtin_bswap32(id.length) != 8 + sizeof(expected)) return 3;
    if (csops(pid, OP_IDENTITY, &id, sizeof(id)) || memcmp(id.name, expected, sizeof(expected))) return 4;
    if (!(flags & 0x20000000u) || csops(pid, OP_TEAMID, &id, sizeof(id)) != -1 || errno != ENOENT) return 5;
    if (guest && ((flags & 0x04004000u) || csops(pid, OP_ENTITLEMENTS, &id, sizeof(id)) != -1 || errno != EINVAL))
        return 10;
    uint8_t cdhash[20] = {0};
    if (csops(pid, OP_CDHASH, cdhash, sizeof(cdhash))) return 12;
    for (size_t i = 0; i < sizeof(cdhash); ++i) printf("%02x", (unsigned)cdhash[i]);
    putchar('\n');
    uint32_t platform = 0;
    if (proc_pidinfo(pid, 30, 0, &platform, sizeof(platform)) != sizeof(platform) || platform != 1) return 11;
    return 0;
}

int main(int argc, char **argv) {
    int guest = argc > 1 && !strcmp(argv[1], "guest");
    // The DYLD environment makes this executable ineligible for VMIA platform status.
    char *args[] = {"/bin/sleep", "1", NULL};
    char *env[] = {"DYLD_SHARED_REGION=use", NULL};
    pid_t pid;
    if (posix_spawn(&pid, args[0], NULL, NULL, args, env)) return 1;
    int result = check(pid, guest);
    int status;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status)) return 6;
    if (result || !guest) return result;
    // The ad-hoc test binary has no authenticated identity. Its token must
    // still be checked before the kernel considers any signing information.
    Identity id = {0};
    audit_token_t token;
    mach_msg_type_number_t count = TASK_AUDIT_TOKEN_COUNT;
    if (task_info(mach_task_self(), TASK_AUDIT_TOKEN, (task_info_t)&token, &count)) return 7;
    if (csops_audittoken(getpid(), OP_IDENTITY, &id, sizeof(id), &token) != -1 || errno != EINVAL) return 8;
    ++token.val[7];
    if (csops_audittoken(getpid(), OP_IDENTITY, &id, sizeof(id), &token) != -1 || errno != ESRCH) return 9;
    return 0;
}
