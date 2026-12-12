// Guest side of the ConPTY check. Each response precedes the next input, with no Enter key.
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

static volatile sig_atomic_t interrupted, resized;
static void changed(int sig) {
    if (sig == SIGINT) interrupted = 1;
    if (sig == SIGWINCH) resized = 1;
}

static int expect(const char *text) {
    while (*text) {
        char c;
        ssize_t n = read(0, &c, 1);
        if (n < 0 && errno == EINTR) continue;
        if (n != 1 || c != *text++) {
            printf("unexpected input n=%ld byte=%02x\n", (long)n, n == 1 ? (unsigned char)c : 0);
            return 1;
        }
    }
    return 0;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    struct termios mode;
    struct winsize size;
    struct sigaction sa = {.sa_handler = changed};
    sigemptyset(&sa.sa_mask);
    if (!isatty(0) || !isatty(1) || !isatty(2) || tcgetattr(0, &mode) || ioctl(0, TIOCGWINSZ, &size)) return 1;
    printf("SIZE=%ux%u\n", size.ws_col, size.ws_row);
    mode.c_lflag = (mode.c_lflag | ISIG) & ~(ICANON | ECHO);
    mode.c_cc[VMIN] = 1;
    mode.c_cc[VTIME] = 0;
    if (sigaction(SIGINT, &sa, NULL) || sigaction(SIGWINCH, &sa, NULL) || tcsetattr(0, TCSANOW, &mode)) return 2;
    puts("KEY_READY");
    if (expect("k")) return 3;
    puts("KEY_OK");
    if (expect("\033[A\t")) return 4;
    puts("ARROW_TAB_OK");
    if (expect("\xe4\xb8\xad\xe6\x96\x87")) return 5;
    puts("UTF8=\xe4\xb8\xad\xe6\x96\x87");
    for (int i = 0; i < 800 && !interrupted; i++) poll(NULL, 0, 10);
    if (!interrupted) return 6;
    puts("INT_OK");
    for (int i = 0; i < 800 && !resized; i++) poll(NULL, 0, 10);
    if (!resized || ioctl(0, TIOCGWINSZ, &size)) return 7;
    printf("RESIZED=%ux%u\n", size.ws_col, size.ws_row);
    if (expect("q")) return 8;
    puts("TTY_DONE");
    return 0;
}
