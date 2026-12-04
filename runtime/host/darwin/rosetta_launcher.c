#include <limits.h>
#include <mach/machine.h>
#include <mach-o/dyld.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern char **environ;

int main(int argc, char **argv) {
    (void)argc;
    char executable[PATH_MAX];
    uint32_t size = sizeof(executable);
    if (_NSGetExecutablePath(executable, &size)) {
        fputs("elfrun: cannot resolve the executable path\n", stderr);
        return 126;
    }

    posix_spawnattr_t attributes;
    int error = posix_spawnattr_init(&attributes);
    if (!error) {
        cpu_type_t preference = CPU_TYPE_X86_64;
        size_t count = 0;
        error = posix_spawnattr_setbinpref_np(&attributes, 1, &preference, &count);
        if (!error && count == 1) error = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETEXEC);
        if (!error && count == 1) error = posix_spawn(NULL, executable, NULL, &attributes, argv, environ);
        posix_spawnattr_destroy(&attributes);
    }
    if (error) fprintf(stderr, "elfrun: cannot start the Rosetta slice: %s\n", strerror(error));
    else fputs("elfrun: cannot select the x86_64 slice\n", stderr);
    return 126;
}
