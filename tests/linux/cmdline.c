// /proc/PID/cmdline and /proc/PID/environ read the process's memory now, as Linux's get_mm_cmdline
// does: a program that writes over its arguments (Android's zygote names each app so, ps and pidof
// find it by that) shows what it wrote, to itself and to every other process; one that writes over
// their last NUL (setproctitle) shows what it wrote on into its environment, to the first NUL.
// Run natively and under vmia; the outputs are compared.
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;

static void check(int ok, const char *what) {
    printf("%s %s\n", ok ? "ok" : "FAILED", what);
    if (!ok) ++failures;
}

// The file's bytes: their count, or -1.
static long slurp(const char *path, char *buffer, size_t capacity) {
    FILE *file = fopen(path, "r");
    if (!file) return -1;
    size_t got = fread(buffer, 1, capacity, file);
    fclose(file);
    return (long)got;
}

static long field_of_stat(const char *path, int field) {
    char text[4096];
    long got = slurp(path, text, sizeof(text) - 1);
    if (got <= 0) return -1;
    text[got] = 0;
    char *at = strrchr(text, ')'); // field 2 may hold spaces
    if (!at) return -1;
    int index = 2;
    for (char *word = strtok(at + 1, " "); word; word = strtok(NULL, " "))
        if (++index == field) return (long)strtoul(word, NULL, 10);
    return -1;
}

int main(int argc, char **argv, char **envp) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc < 3 || !envp[0]) {
        // Again, with arguments and an environment of known size.
        char *args[] = {argv[0], "second-argument", "third", NULL};
        char *env[] = {"CMDLINE_TEST=environment-string", "OTHER=x", NULL};
        execve("/proc/self/exe", args, env);
        perror("execve");
        return 125;
    }
    char *area = argv[0], *end = argv[argc - 1] + strlen(argv[argc - 1]) + 1;
    size_t size = (size_t)(end - area);
    char buffer[8192];

    long got = slurp("/proc/self/cmdline", buffer, sizeof(buffer));
    check(got == (long)size && !memcmp(buffer, area, size), "cmdline: the arguments as exec placed them");
    check(field_of_stat("/proc/self/stat", 48) == (long)(unsigned long)area &&
              field_of_stat("/proc/self/stat", 49) == (long)(unsigned long)end &&
              field_of_stat("/proc/self/stat", 50) == (long)(unsigned long)envp[0],
          "stat: arg_start, arg_end, env_start");

    int ready[2], done[2];
    if (pipe(ready) || pipe(done)) return 125;
    pid_t child = fork();
    if (!child) {
        // As zygote does: the whole area cleared, the new name at its start.
        memset(area, 0, size);
        strcpy(area, "com.example.renamed");
        if (write(ready[1], "r", 1) != 1) _exit(1);
        char byte;
        if (read(done[0], &byte, 1) != 1) _exit(1);
        // As setproctitle does: past the last NUL of the arguments, into the environment.
        memset(area, 'x', size);
        memcpy(area, "title:", 6);
        if (write(ready[1], "t", 1) != 1) _exit(1);
        if (read(done[0], &byte, 1) != 1) _exit(1);
        strcpy(envp[0], "CMDLINE_TEST=changed");
        if (write(ready[1], "e", 1) != 1) _exit(1);
        if (read(done[0], &byte, 1) != 1) _exit(1);
        _exit(0);
    }
    char byte, path[64], environ_path[64];
    snprintf(path, sizeof(path), "/proc/%d/cmdline", (int)child);
    snprintf(environ_path, sizeof(environ_path), "/proc/%d/environ", (int)child);
    check(read(ready[0], &byte, 1) == 1, "the child renamed itself");
    memset(buffer, 1, sizeof(buffer));
    got = slurp(path, buffer, sizeof(buffer));
    int zeros = 1;
    for (long index = (long)strlen("com.example.renamed"); index < got; ++index) zeros &= buffer[index] == 0;
    check(got == (long)size && !strcmp(buffer, "com.example.renamed") && zeros,
          "another's cmdline: the name it wrote, then the NULs it wrote");

    check(write(done[1], "d", 1) == 1 && read(ready[0], &byte, 1) == 1, "the child wrote a title");
    got = slurp(path, buffer, sizeof(buffer));
    // Its arguments, all 'x' after "title:", then the environment's first string to its NUL.
    size_t title = size + strlen(envp[0]) + 1;
    int shape = got == (long)title && !memcmp(buffer, "title:", 6) && buffer[got - 1] == 0 &&
                !strcmp(buffer + size, envp[0]);
    for (size_t index = 6; shape && index < size; ++index) shape = buffer[index] == 'x';
    check(shape, "setproctitle: on into the environment, to its first NUL");

    check(write(done[1], "d", 1) == 1 && read(ready[0], &byte, 1) == 1, "the child changed its environment");
    got = slurp(environ_path, buffer, sizeof(buffer));
    check(got > 0 && !strcmp(buffer, "CMDLINE_TEST=changed") && !strcmp(buffer + strlen(buffer) + 1, "ent-string"),
          "another's environ: what is in its memory now");
    check(write(done[1], "d", 1) == 1, "the child goes");
    int status;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status), "the child ended well");

    printf(failures ? "FAILED %d\n" : "PASSED\n", failures);
    return failures != 0;
}
