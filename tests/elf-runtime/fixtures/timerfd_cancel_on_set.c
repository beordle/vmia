// Run expire with a stable wall clock. Run cancel while a separate harness changes
// the wall clock of a disposable Linux VM after the reader is blocked.
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

static int check_read(const char *label, int fd, int expected_error) {
    uint64_t count = 0;
    ssize_t bytes = read(fd, &count, sizeof(count));
    int error = bytes < 0 ? errno : 0;
    printf("%s bytes=%zd errno=%d count=%llu\n", label, bytes, error, (unsigned long long)count);
    if (expected_error) return bytes != -1 || error != expected_error;
    return bytes != sizeof(count) || count != 1;
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    int cancel = strcmp(argv[1], "cancel") == 0;
    if (!cancel && strcmp(argv[1], "expire") != 0) return 2;
    alarm(15);

    int fd = timerfd_create(CLOCK_REALTIME, TFD_CLOEXEC);
    struct itimerspec expiry = {0};
    if (fd < 0 || clock_gettime(CLOCK_REALTIME, &expiry.it_value) < 0) {
        perror("initialize realtime timerfd");
        return 2;
    }
    expiry.it_value.tv_sec += cancel ? 6 : 1;
    int result = timerfd_settime(fd, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &expiry, NULL);
    printf("SETTIME flags=ABSTIME|CANCEL_ON_SET result=%d errno=%d\n", result, result < 0 ? errno : 0);
    if (result < 0) return 1;
    if (!cancel) return check_read("EXPIRY", fd, 0);

    int ordinary = timerfd_create(CLOCK_REALTIME, TFD_CLOEXEC);
    if (ordinary < 0 || timerfd_settime(ordinary, TFD_TIMER_ABSTIME, &expiry, NULL) < 0) {
        perror("arm ordinary timerfd");
        return 2;
    }
    printf("READY fd=%d\n", fd);
    fflush(stdout);
    int cancelled = check_read("CANCEL", fd, ECANCELED);
    int expired = check_read("ORDINARY", ordinary, 0);
    return cancelled || expired;
}
