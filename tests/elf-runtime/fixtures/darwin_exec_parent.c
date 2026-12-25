#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

int main(int argc, char *argv[]) {
    static const char expected[] = "Darwin child wrote this\n";
    int channel[2];
    if (argc != 2 || pipe(channel)) return 2;
    pid_t child = fork();
    if (child < 0) return 3;
    if (child == 0) {
        close(channel[0]);
        if (dup2(channel[1], 9) != 9) _exit(124);
        if (channel[1] != 9) close(channel[1]);
        char *args[] = {argv[1], NULL};
        char *env[] = {NULL};
        execve(argv[1], args, env);
        perror("Mach-O execve");
        _exit(125);
    }
    close(channel[1]);
    char buffer[sizeof(expected)] = {0};
    size_t used = 0;
    while (used < sizeof(buffer)) {
        ssize_t count = read(channel[0], buffer + used, sizeof(buffer) - used);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) return 4;
        if (count == 0) break;
        used += (size_t)count;
    }
    close(channel[0]);
    int status;
    if (waitpid(child, &status, 0) != child) return 5;
    if (!WIFEXITED(status) || WEXITSTATUS(status) || used != sizeof(expected) - 1 ||
        memcmp(buffer, expected, used)) {
        fprintf(stderr, "Mach-O child wait status %#x, pipe bytes %zu\n", status, used);
        return 6;
    }
    puts("Darwin fork/exec Mach-O pipe and wait OK");
    return 0;
}
