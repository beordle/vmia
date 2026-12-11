// Guest test for lossless cross-OS live PTY snapshot & restore (KERNEL_SNAPSHOT_FILE_PTY).
// Opens /dev/ptmx + /dev/pts/N, sets custom winsize + termios, buffers unread input & output,
// ticks so the harness can snapshot & migrate it to another OS, then verifies every piece of
// PTY state survived and live I/O still works after restore.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static void die(const char *what) {
    fprintf(stderr, "pty_migrate_test: %s: errno=%d (%s)\n", what, errno, strerror(errno));
    exit(1);
}

int main(void) {
    int master = open("/dev/ptmx", O_RDWR | O_NOCTTY);
    if (master < 0) die("open /dev/ptmx");

    int unlock = 0;
    if (ioctl(master, TIOCSPTLCK, &unlock) != 0) die("TIOCSPTLCK");

    unsigned int ptn = 0;
    if (ioctl(master, TIOCGPTN, &ptn) != 0) die("TIOCGPTN");

    char path[64];
    snprintf(path, sizeof(path), "/dev/pts/%u", ptn);
    int replica = open(path, O_RDWR | O_NOCTTY);
    if (replica < 0) die("open /dev/pts/N");

    struct winsize ws = {.ws_row = 37, .ws_col = 111};
    if (ioctl(master, TIOCSWINSZ, &ws) != 0) die("TIOCSWINSZ");

    struct termios tio;
    if (tcgetattr(replica, &tio) != 0) die("tcgetattr");
    tio.c_lflag &= ~(tcflag_t)ECHO;
    tio.c_lflag |= (tcflag_t)ICANON;
    if (tcsetattr(replica, TCSANOW, &tio) != 0) die("tcsetattr");

    const char *in_msg = "HELLO_BEFORE_SNAP\n";
    if (write(master, in_msg, strlen(in_msg)) != (ssize_t)strlen(in_msg)) die("write master");

    const char *out_msg = "SCREEN_BEFORE_SNAP\n";
    if (write(replica, out_msg, strlen(out_msg)) != (ssize_t)strlen(out_msg)) die("write replica");

    // Tick while holding the open PTY so the harness can snapshot after tick 1.
    for (int i = 1; i <= 4; ++i) {
        printf("tick %d\n", i);
        fflush(stdout);
        struct timespec ts = {.tv_sec = 0, .tv_nsec = 250000000L};
        nanosleep(&ts, NULL);
    }

    // Verify all PTY state survived snapshot & restore!
    struct winsize ws2 = {0};
    if (ioctl(replica, TIOCGWINSZ, &ws2) != 0) die("TIOCGWINSZ after");
    if (ws2.ws_row != 37 || ws2.ws_col != 111) {
        fprintf(stderr, "pty_migrate_test: winsize mismatch: got %ux%u want 111x37\n", ws2.ws_col, ws2.ws_row);
        return 2;
    }

    struct termios tio2;
    if (tcgetattr(replica, &tio2) != 0) die("tcgetattr after");
    if ((tio2.c_lflag & ECHO) != 0 || (tio2.c_lflag & ICANON) == 0) {
        fprintf(stderr, "pty_migrate_test: termios mismatch: lflag=0x%x\n", (unsigned)tio2.c_lflag);
        return 3;
    }

    char buf[128] = {0};
    ssize_t n = read(replica, buf, sizeof(buf) - 1);
    if (n <= 0 || strcmp(buf, in_msg) != 0) {
        fprintf(stderr, "pty_migrate_test: input buffer mismatch: n=%zd got=%s\n", n, buf);
        return 4;
    }

    memset(buf, 0, sizeof(buf));
    n = read(master, buf, sizeof(buf) - 1);
    if (n <= 0 || strstr(buf, "SCREEN_BEFORE_SNAP") == NULL) {
        fprintf(stderr, "pty_migrate_test: output buffer mismatch: n=%zd got=%s\n", n, buf);
        return 5;
    }

    // Verify live I/O still works after migration.
    const char *post_msg = "AFTER_MIGRATE\n";
    if (write(master, post_msg, strlen(post_msg)) != (ssize_t)strlen(post_msg)) die("write master after");
    memset(buf, 0, sizeof(buf));
    n = read(replica, buf, sizeof(buf) - 1);
    if (n <= 0 || strcmp(buf, post_msg) != 0) {
        fprintf(stderr, "pty_migrate_test: post-migrate I/O mismatch: n=%zd got=%s\n", n, buf);
        return 6;
    }

    close(replica);
    close(master);
    puts("PTY_MIGRATE_OK");
    return 0;
}
