// reboot(2), as Linux's sys_reboot and reboot_pid_ns: Android's init powers off and restarts so
// (runtime/refactor/43-android-devices.md, "reboot(2)").
//
// Without arguments it reboots only PID namespaces of its own: their init ends as killed by SIGHUP
// (a restart) or SIGINT (a halt, a power off), which is safe natively. "instance-poweroff" and
// "instance-restart" reboot the namespace the test is the init of, which must be an instance's
// (vmia ends with status 130 or 129); they refuse to run where the test is not pid 1.
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

enum {
    MAGIC1 = (int)0xfee1dead,
    MAGIC2 = 672274793,
    CMD_RESTART = 0x01234567,
    CMD_HALT = (int)0xCDEF0123,
    CMD_CAD_ON = (int)0x89ABCDEF,
    CMD_CAD_OFF = 0,
    CMD_POWER_OFF = 0x4321FEDC,
    CMD_RESTART2 = (int)0xA1B2C3D4,
    CMD_KEXEC = 0x45584543,
};

static int failures;

#define CHECK(cond, ...)                                                                                     \
    do {                                                                                                    \
        if (!(cond)) {                                                                                      \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                                                    \
            printf(__VA_ARGS__);                                                                            \
            printf(" (errno %d)\n", errno);                                                                 \
            fflush(stdout);                                                                                 \
            ++failures;                                                                                     \
        }                                                                                                   \
    } while (0)

static long sys_reboot(int magic1, int magic2, int cmd, const void *arg) {
    errno = 0;
    return syscall(SYS_reboot, magic1, magic2, cmd, arg);
}

// Runs `body` as the init of a new PID namespace (clone, as fork, with CLONE_NEWPID); returns its
// wait status's signal as 64 + its number, its exit status as itself, or -1 without a namespace.
static int in_namespace(void (*body)(void)) {
    long init = syscall(SYS_clone, CLONE_NEWPID | SIGCHLD, 0, 0, 0, 0);
    if (init < 0) return -1;
    if (!init) {
        body();
        _exit(102); // a reboot does not return
    }
    int status;
    if (waitpid((pid_t)init, &status, 0) != init) return -2;
    return WIFSIGNALED(status) ? 64 + WTERMSIG(status) : WIFEXITED(status) ? WEXITSTATUS(status) : -3;
}

static void errors_then_power_off(void) {
    int bad = 0;
    if (!(sys_reboot(1, MAGIC2, CMD_POWER_OFF, NULL) == -1 && errno == EINVAL)) bad = 1;
    if (!(sys_reboot(MAGIC1, 1, CMD_POWER_OFF, NULL) == -1 && errno == EINVAL)) bad = 2;
    if (!(sys_reboot(MAGIC1, MAGIC2, CMD_CAD_ON, NULL) == -1 && errno == EINVAL)) bad = 3;
    if (!(sys_reboot(MAGIC1, MAGIC2, CMD_CAD_OFF, NULL) == -1 && errno == EINVAL)) bad = 4;
    if (!(sys_reboot(MAGIC1, MAGIC2, CMD_KEXEC, NULL) == -1 && errno == EINVAL)) bad = 5;
    if (!(sys_reboot(MAGIC1, MAGIC2, 12345, NULL) == -1 && errno == EINVAL)) bad = 6;
    if (bad) _exit(10 + bad);
    reboot(RB_POWER_OFF);
}

static void halt(void) { sys_reboot(MAGIC1, 85072278, CMD_HALT, NULL); }
static void restart(void) { reboot(RB_AUTOBOOT); }
// RESTART2's argument is not read in a namespace: a bad one is no EFAULT.
static void restart2(void) { sys_reboot(MAGIC1, 537993216, CMD_RESTART2, (void *)8); }

// Another process of the namespace restarts it: its init goes, and the caller with it.
static void child_restarts(void) {
    pid_t child = fork();
    if (!child) {
        sys_reboot(MAGIC1, MAGIC2, CMD_RESTART, NULL);
        _exit(20); // as do_exit(0) it does not return either; the init's status says what happened
    }
    for (;;) pause();
}

static void unprivileged(void) {
    pid_t child = fork();
    if (!child) {
        if (setgid(65534) || setuid(65534)) _exit(2);
        // EPERM before the magic is looked at: a bad magic keeps this safe whatever happens.
        _exit(sys_reboot(1, 2, CMD_POWER_OFF, NULL) == -1 && errno == EPERM ? 0 : 1);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "an unprivileged reboot is EPERM: %#x", status);
}

static int instance(int restart_it) {
    if (getpid() != 1) {
        printf("FAIL: the instance modes reboot the namespace the test is the init of: run it as pid 1\n");
        return 1;
    }
    CHECK(sys_reboot(MAGIC1, MAGIC2, CMD_CAD_ON, NULL) == 0, "CAD_ON");
    CHECK(sys_reboot(MAGIC1, MAGIC2, CMD_CAD_OFF, NULL) == 0, "CAD_OFF");
    CHECK(sys_reboot(MAGIC1, MAGIC2, CMD_KEXEC, NULL) == -1 && errno == EINVAL, "KEXEC without an image");
    CHECK(sys_reboot(MAGIC1, MAGIC2, CMD_RESTART2, (void *)8) == -1 && errno == EFAULT, "RESTART2's bad argument");
    CHECK(sys_reboot(1, MAGIC2, CMD_POWER_OFF, NULL) == -1 && errno == EINVAL, "a bad magic");
    unprivileged();
    if (failures) return 1;
    printf("REBOOTING\n");
    fflush(stdout);
    if (!restart_it) {
        reboot(RB_POWER_OFF);
        printf("FAIL: the power off returned (errno %d)\n", errno);
        return 1;
    }
    pid_t child = fork();
    if (!child) {
        sys_reboot(MAGIC1, MAGIC2, CMD_RESTART2, "recovery");
        printf("FAIL: the restart returned (errno %d)\n", errno);
        _exit(1);
    }
    for (;;) pause();
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 1 && !strcmp(argv[1], "instance-poweroff")) return instance(0);
    if (argc > 1 && !strcmp(argv[1], "instance-restart")) return instance(1);
    if (getuid() != 0) {
        printf("SKIP: needs root\n");
        return 0;
    }
    unprivileged();
    int status = in_namespace(errors_then_power_off);
    if (status == -1) {
        printf("SKIP: no PID namespace (errno %d)\n", errno);
        return 0;
    }
    CHECK(status == 64 + SIGINT, "a power off ends the namespace's init as SIGINT: %d", status);
    CHECK((status = in_namespace(halt)) == 64 + SIGINT, "a halt: %d", status);
    CHECK((status = in_namespace(restart)) == 64 + SIGHUP, "a restart: %d", status);
    CHECK((status = in_namespace(restart2)) == 64 + SIGHUP, "RESTART2: %d", status);
    CHECK((status = in_namespace(child_restarts)) == 64 + SIGHUP, "a restart by another process: %d", status);
    if (failures) return 1;
    printf("PASSED\n");
    return 0;
}
