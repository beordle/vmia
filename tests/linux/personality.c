// personality(2) and arch_prctl's CPUID codes for an x86-64 program (runtime/refactor/57-ia32.md,
// "personality"): the execution domain is the process's, kept by a child and by exec, and
// PER_LINUX32 makes uname's machine i686.
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/personality.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;

static void check(int ok, const char *what) {
    printf("%s %s\n", ok ? "ok" : "FAILED", what);
    if (!ok) ++failures;
}

static int machine_is(const char *name) {
    struct utsname u;
    return uname(&u) == 0 && !strcmp(u.machine, name);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc > 1) // run again by exec: what it was given
        return (unsigned long)personality(0xffffffff) == strtoul(argv[1], NULL, 0) ? 0 : 1;
    int old = personality(0xffffffff);
    check(old >= 0 && (old & PER_MASK) == PER_LINUX, "personality: PER_LINUX to begin with");
    check(machine_is("x86_64"), "uname: x86_64");
    unsigned long linux32 = (old & ~PER_MASK) | PER_LINUX32 | ADDR_NO_RANDOMIZE;
    check(personality(linux32) == old && (unsigned long)personality(0xffffffff) == linux32,
          "personality: PER_LINUX32 and ADDR_NO_RANDOMIZE set, the old value returned");
    check(machine_is("i686"), "uname under PER_LINUX32: i686");
    pid_t child = fork();
    if (!child) {
        char value[32];
        snprintf(value, sizeof(value), "%#lx", linux32);
        execl("/proc/self/exe", argv[0], value, (char *)NULL);
        _exit(127);
    }
    int status = 0;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
          "personality: kept by a child and by its exec");
    check(personality(linux32 | READ_IMPLIES_EXEC) == (int)linux32, "personality: READ_IMPLIES_EXEC set");
    child = fork();
    if (!child) {
        char value[32];
        snprintf(value, sizeof(value), "%#lx", linux32);
        execl("/proc/self/exe", argv[0], value, (char *)NULL);
        _exit(127);
    }
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
          "personality: exec of an x86-64 program clears READ_IMPLIES_EXEC");
    personality(old);
    check(machine_is("x86_64") && personality(0xffffffff) == old, "personality: back to PER_LINUX");
    check(syscall(SYS_arch_prctl, 0x1011, 0) == 1, "arch_prctl: ARCH_GET_CPUID");
    // Linux answers ENODEV, even to leave CPUID enabled, on a CPU without CPUID faulting.
    long set = syscall(SYS_arch_prctl, 0x1012, 1);
    check(set == 0 || (set == -1 && errno == ENODEV), "arch_prctl: ARCH_SET_CPUID 1, or ENODEV without CPUID faulting");
    printf(failures ? "FAILED %d\n" : "PASSED\n", failures);
    return failures != 0;
}
