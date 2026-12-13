// apk starts its trigger in a child, using an open root directory before exec.
#define _POSIX_C_SOURCE 200809L
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void) {
    int root = open("/", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    int bin = open("/usr/bin", O_DIRECTORY | O_RDONLY);
    int alias = dup(bin);
    if (root < 0 || bin < 0 || alias < 0) return 1;
    pid_t pid = fork();
    if (pid < 0) return 2;
    if (!pid) {
        char path[64];
        if (close(bin) || fchdir(alias) || !getcwd(path, sizeof(path)) || strcmp(path, "/usr/bin")) _exit(3);
        if (fchdir(root) || !getcwd(path, sizeof(path)) || strcmp(path, "/")) _exit(4);
        int file = openat(alias, "counter", O_RDONLY);
        if (file < 0 || close(file)) _exit(5);
        _exit(0);
    }
    int status;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) return 6;
    if (WEXITSTATUS(status)) return WEXITSTATUS(status);
    puts("Overlay directory descriptors survived fork");
    return 0;
}
