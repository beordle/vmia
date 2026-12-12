/* Monotonic counter guest for live snapshot/restore migration checks (hv <-> shadow). */
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <errno.h>

int main(int argc, char **argv) {
    // The controller requests a clean finish only after the last return.
    // A wall-clock timeout or a fixed tick count cannot prove that every
    // migration ran the same parent and child.
    if (argc == 2 && !strcmp(argv[1], "--finish")) {
        int fd = open("/finish", O_CREAT | O_EXCL | O_WRONLY, 0600);
        return fd < 0 || close(fd);
    }
    int soak = argc == 4 && !strcmp(argv[3], "--soak");
    pid_t child = 0;
    int inherited = -1, independent = -1, journal = -1;
    unsigned char *view = MAP_FAILED;
    if (argc >= 2 && !strcmp(argv[1], "--fork")) {
        // Same inode, two independent opens, and a dup inherited across fork. Only
        // the first description must follow the seek and F_SETFL in the child.
        inherited = open("/usr/bin/counter", O_RDONLY);
        if (argc >= 3 && !strcmp(argv[2], "--shared-image")) {
            view = mmap(NULL, 4096, PROT_READ, MAP_SHARED, inherited, 0);
            if (view == MAP_FAILED || view[0] != 127 ||
                !mprotect(view, 4096, PROT_WRITE) || errno != EACCES) return 15;
        }
        int alias = dup(inherited);
        unsigned char byte;
        if (alias < 0 || read(inherited, &byte, 1) != 1 || byte != 127) return 7;
        journal = open("/migration.log", O_CREAT | O_EXCL | O_RDWR, 0600);
        if (journal < 0 || write(journal, "S", 1) != 1) return 11;
        int ready[2];
        if (pipe(ready)) return 1;
        child = fork();
        if (child < 0) return 2;
        if (!child) {
            close(inherited);
            close(ready[0]);
            if (write(ready[1], "r", 1) != 1) _exit(3);
            close(ready[1]);
            // Keep the peer live through repeated moves regardless of the time
            // spent frozen. The parent's positioned write must not move our cursor.
            for (unsigned tries = 0; ; ++tries) {
                int n = (int)pread(journal, &byte, 1, 64);
                if (n == 1 && byte == 'R') break;
                if (n != 0 || tries >= (soak ? 90000u : 500u)) _exit(13);
                usleep(20000);
            }
            if (pread(alias, &byte, 1, 3) != 1 || byte != 'F' ||
                read(alias, &byte, 1) != 1 || byte != 'E' ||
                fcntl(alias, F_SETFL, O_NONBLOCK) < 0 || write(journal, "C", 1) != 1) _exit(4);
            _exit(0);
        }
        close(ready[1]);
        if (read(ready[0], &byte, 1) != 1 || read(ready[0], &byte, 1) != 0) return 5;
        close(ready[0]);
        close(alias);
        independent = open("/usr/bin/counter", O_RDONLY);
        if (independent < 0) return 8;
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    if (soak) {
        int fd = open("/ticks", O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd < 0 || !child) return 17;
        int i = 0;
        while (access("/finish", F_OK)) {
            if (errno != ENOENT || ++i > 18000) return 18;
            if (lseek(fd, 0, SEEK_CUR) != (i - 1) * (off_t)sizeof(int) ||
                write(fd, &i, sizeof(i)) != sizeof(i) || fsync(fd)) return 19;
            printf("tick %d\n", i);
            usleep(100000);
        }
        if (lseek(fd, 0, SEEK_SET)) return 20;
        int value;
        for (int n = 1; n <= i; ++n)
            if (read(fd, &value, sizeof(value)) != sizeof(value) || value != n) return 21;
        if (read(fd, &value, sizeof(value)) || close(fd)) return 22;
        if (pwrite(journal, "R", 1, 64) != 1) return 14;
    } else {
        for (int i = 1; i <= 12; ++i) {
            if (child && i == 10 && pwrite(journal, "R", 1, 64) != 1) return 14;
            printf("tick %d\n", i);
            usleep(250000);
        }
    }
    int status;
    if (child && (waitpid(child, &status, 0) != child || status)) return 6;
    if (child) {
        char log[3];
        if (write(journal, "P", 1) != 1 || pread(journal, log, sizeof(log), 0) != 3 ||
            memcmp(log, "SCP", 3)) return 12;
        unsigned char b;
        int n = (int)read(inherited, &b, 1);
        if (n != 1 || b != 'L' || !(fcntl(inherited, F_GETFL) & O_NONBLOCK)) {
            fprintf(stderr, "inherited read=%d byte=%d flags=%d pos=%lld\n", n, b, fcntl(inherited, F_GETFL),
                    (long long)lseek(inherited, 0, SEEK_CUR));
            return 9;
        }
        if (read(independent, &b, 1) != 1 || b != 127 || (fcntl(independent, F_GETFL) & O_NONBLOCK)) return 10;
    }
    if (view != MAP_FAILED && (view[0] != 127 || !mprotect(view, 4096, PROT_WRITE) || errno != EACCES))
        return 16;
    printf("DONE\n");
    return 0;
}
