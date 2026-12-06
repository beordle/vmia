#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

static int waited(pid_t child, int code) {
    int status;
    return waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == code;
}

int main(void) {
    pid_t child = fork();
    if (child < 0) return 2;
    if (!child) {
        execl("/usr/bin/false", "false", (char *)NULL);
        _exit(126);
    }
    if (!waited(child, 1)) return 3;

    char *const args[] = {"true", NULL};
    char *const env[] = {NULL};
    if (posix_spawn(&child, "/usr/bin/true", NULL, NULL, args, env) || !waited(child, 0)) return 4;

    static const char message[] = "Darwin child wrote this\n";
    return write(9, message, sizeof(message) - 1) == sizeof(message) - 1 ? 0 : 1;
}
