// Compare a resolved path query by PID and by task audit token across a policy change.
#include <dlfcn.h>
#include <mach/mach.h>
#include <stdio.h>
#include <unistd.h>

extern int sandbox_check(pid_t, const char *, int, ...);
extern int sandbox_check_by_audit_token(audit_token_t, const char *, int, ...);

static int check_read(audit_token_t token, const char *path, int expected) {
    enum { FILTER_PATH = 1 };
    int pid_result = sandbox_check(getpid(), "file-read-data", FILTER_PATH, path);
    int token_result = sandbox_check_by_audit_token(token, "file-read-data", FILTER_PATH, path);
    printf("%s pid=%d token=%d\n", path, pid_result, token_result);
    return pid_result != expected || token_result != expected;
}

int main(void) {
    audit_token_t token;
    mach_msg_type_number_t count = TASK_AUDIT_TOKEN_COUNT;
    if (task_info(mach_task_self(), TASK_AUDIT_TOKEN, (task_info_t)&token, &count) != KERN_SUCCESS ||
        count != TASK_AUDIT_TOKEN_COUNT) return 1;
    if (check_read(token, "/usr/share", 0)) return 2;

    void *library = dlopen("/usr/lib/libsandbox.1.dylib", RTLD_LAZY);
    if (!library) return 3;
    int (*install)(const char *, uint64_t, char **) = dlsym(library, "sandbox_init");
    const char *profile = "(version 1) (allow default) (allow file-write-setugid job-creation system-kas-info) "
                          "(deny file-read-data (literal \"/usr/share\"))";
    if (!install || install(profile, 0, NULL)) return 4;
    if (check_read(token, "/usr/share", 1) || check_read(token, "/System/Library", 0)) return 5;
    return 0;
}
