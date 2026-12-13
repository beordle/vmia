/* Monotonic counter guest for live snapshot/restore migration checks (hv <-> shadow). */
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>
#include <sys/wait.h>

int main(int argc, char **argv) {
    pid_t child = 0;
    if (argc == 2 && !strcmp(argv[1], "--fork")) {
        int ready[2];
        if (pipe(ready)) return 1;
        child = fork();
        if (child < 0) return 2;
        unsigned char byte;
        if (!child) {
            close(ready[0]);
            if (write(ready[1], "r", 1) != 1) _exit(3);
            close(ready[1]);
            usleep(1500000);
            int fd = open("/usr/bin/counter", O_RDONLY);
            _exit(fd < 0 || read(fd, &byte, 1) != 1 || byte != 127 ? 4 : 0);
        }
        close(ready[1]);
        if (read(ready[0], &byte, 1) != 1 || read(ready[0], &byte, 1) != 0) return 5;
        close(ready[0]);
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    for (int i = 1; i <= 12; ++i) {
        printf("tick %d\n", i);
        usleep(250000);
    }
    int status;
    if (child && (waitpid(child, &status, 0) != child || status)) return 6;
    printf("DONE\n");
    return 0;
}
