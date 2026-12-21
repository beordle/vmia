// The line discipline of a pseudo-terminal, as a program that makes one sees it (the terminal's
// modes, canonical editing, echo, VMIN and VTIME, the signals typed characters send, the window
// size, flow control, hangups) and its device files (/dev/ptmx, /dev/pts/N, /dev/tty). Job control
// on pseudo-terminals is tests/linux/tty.c's. Every expectation is Linux's: tests/linux/run.sh
// runs it on the host kernel first.
//
//   pty     the checks; prints "ok NAME" or "FAIL NAME: what", then PASSED, and exits 0 when all
//           held.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static int failures;

static void report(const char *name, int ok, const char *detail) {
    if (ok) printf("ok %s\n", name);
    else {
        printf("FAIL %s: %s\n", name, detail);
        ++failures;
    }
    fflush(stdout);
}

static long long now_ms(void) {
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    return (long long)time.tv_sec * 1000 + time.tv_nsec / 1000000;
}

static void sleep_ms(int ms) {
    struct timespec time = {ms / 1000, (long)(ms % 1000) * 1000000};
    while (nanosleep(&time, &time) && errno == EINTR) {}
}

typedef struct {
    int master, replica;
    char name[64];
} Pty;

// A new pseudo-terminal with its replica open (O_NOCTTY): 0, or -1.
static int open_pty(Pty *pty) {
    pty->master = posix_openpt(O_RDWR | O_NOCTTY);
    if (pty->master < 0 || grantpt(pty->master) || unlockpt(pty->master)) return -1;
    if (ptsname_r(pty->master, pty->name, sizeof(pty->name))) return -1;
    pty->replica = open(pty->name, O_RDWR | O_NOCTTY);
    return pty->replica < 0 ? -1 : 0;
}

static void close_pty(Pty *pty) {
    if (pty->master >= 0) close(pty->master);
    if (pty->replica >= 0) close(pty->replica);
}

// What `fd` has to read within `ms`, as a string of at most `size` - 1 bytes; waits `quiet` ms
// more after each piece for the rest.
static ssize_t drain(int fd, char *out, size_t size, int ms) {
    size_t length = 0;
    long long until = now_ms() + ms;
    while (length < size - 1) {
        long long left = until - now_ms();
        struct pollfd poller = {.fd = fd, .events = POLLIN};
        if (left <= 0 || poll(&poller, 1, (int)left) != 1 || !(poller.revents & POLLIN)) break;
        ssize_t count = read(fd, out + length, size - 1 - length);
        if (count <= 0) break;
        length += (size_t)count;
        until = now_ms() + 50; // the rest of what was written together
    }
    out[length] = 0;
    return (ssize_t)length;
}

// The bytes of `text` as C escapes, for a report.
static const char *shown(const char *text) {
    static char buffer[4][256];
    static int next;
    char *out = buffer[next++ % 4];
    size_t length = 0;
    for (const unsigned char *p = (const unsigned char *)text; *p && length < 240; ++p)
        length += (size_t)(*p >= 32 && *p < 127 && *p != '\\' ? snprintf(out + length, 8, "%c", *p)
                                                               : snprintf(out + length, 8, "\\x%02x", *p));
    out[length] = 0;
    return out;
}

static int write_text(int fd, const char *text) {
    return write(fd, text, strlen(text)) == (ssize_t)strlen(text);
}

// Types `typed` at the master, then reads one read(2) of the replica and what the master echoed.
static void type_line(const char *name, const char *typed, const char *expect_read, const char *expect_echo) {
    Pty pty;
    char got[256] = "", echo[256] = "", detail[600];
    if (open_pty(&pty)) {
        report(name, 0, "no pseudo-terminal");
        return;
    }
    write_text(pty.master, typed);
    struct pollfd poller = {.fd = pty.replica, .events = POLLIN};
    ssize_t count = poll(&poller, 1, 2000) == 1 ? read(pty.replica, got, sizeof(got) - 1) : -1;
    if (count >= 0) got[count] = 0;
    drain(pty.master, echo, sizeof(echo), 300);
    snprintf(detail, sizeof(detail), "read %zd \"%s\", echo \"%s\"", count, shown(got), shown(echo));
    report(name, count == (ssize_t)strlen(expect_read) && !strcmp(got, expect_read) &&
                     (!expect_echo || !strcmp(echo, expect_echo)),
           detail);
    close_pty(&pty);
}

static void check_device(void) {
    Pty pty;
    if (open_pty(&pty)) {
        report("device", 0, "no pseudo-terminal");
        return;
    }
    unsigned number = ~0u;
    struct stat status, named;
    char expected[64], *name = ttyname(pty.replica);
    ioctl(pty.master, TIOCGPTN, &number);
    snprintf(expected, sizeof(expected), "/dev/pts/%u", number);
    report("ptsname", !strcmp(pty.name, expected), pty.name);
    report("isatty", isatty(pty.master) && isatty(pty.replica), "not a terminal");
    report("ttyname", name && !strcmp(name, pty.name), name ? name : strerror(errno));
    int stat_ok = !fstat(pty.replica, &status) && S_ISCHR(status.st_mode) && major(status.st_rdev) == 136 &&
                  minor(status.st_rdev) == number && status.st_uid == getuid() && !stat(pty.name, &named) &&
                  named.st_ino == status.st_ino && named.st_rdev == status.st_rdev;
    report("replica-stat", stat_ok, "not char 136:N owned by the caller");
    int master_ok = !fstat(pty.master, &status) && S_ISCHR(status.st_mode) && major(status.st_rdev) == 5 &&
                    minor(status.st_rdev) == 2;
    report("master-stat", master_ok, "not char 5:2");
    int found = 0;
    DIR *directory = opendir("/dev/pts");
    for (struct dirent *entry; directory && (entry = readdir(directory));)
        if (!strcmp(entry->d_name, expected + 9)) found = 1;
    if (directory) closedir(directory);
    report("devpts-listing", found, "/dev/pts does not list it");
    // TIOCGPTPEER opens the replica from the master.
    int peer = ioctl(pty.master, TIOCGPTPEER, O_RDWR | O_NOCTTY);
    char got[64] = "";
    int peer_ok = peer >= 0 && isatty(peer) && write_text(peer, "peer") && drain(pty.master, got, sizeof(got), 1000) &&
                  !strcmp(got, "peer");
    report("ptpeer", peer_ok, peer < 0 ? strerror(errno) : shown(got));
    if (peer >= 0) close(peer);
    close_pty(&pty);

    // A locked replica does not open.
    int master = posix_openpt(O_RDWR | O_NOCTTY), locked = -1;
    ioctl(master, TIOCGPTN, &number);
    snprintf(expected, sizeof(expected), "/dev/pts/%u", number);
    int fd = open(expected, O_RDWR | O_NOCTTY);
    int error = errno;
    ioctl(master, TIOCGPTLCK, &locked);
    report("locked", fd < 0 && error == EIO && locked == 1, "the replica opened before unlockpt");
    if (fd >= 0) close(fd);
    close(master);
    // Nor once its master is gone: the name goes with it.
    report("gone", stat(expected, &named) && errno == ENOENT, "the replica's name stays");
}

static void check_modes(void) {
    Pty pty;
    if (open_pty(&pty)) {
        report("modes", 0, "no pseudo-terminal");
        return;
    }
    struct termios modes;
    char detail[256];
    tcgetattr(pty.replica, &modes);
    snprintf(detail, sizeof(detail), "iflag %#x oflag %#x cflag %#x lflag %#x", modes.c_iflag, modes.c_oflag,
             modes.c_cflag, modes.c_lflag);
    report("default-modes",
           modes.c_iflag == (ICRNL | IXON) && modes.c_oflag == (OPOST | ONLCR) &&
               modes.c_lflag == (ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL | ECHOKE | IEXTEN) &&
               (modes.c_cflag & (CSIZE | CREAD)) == (CS8 | CREAD),
           detail);
    report("default-characters",
           modes.c_cc[VINTR] == 3 && modes.c_cc[VQUIT] == 034 && modes.c_cc[VERASE] == 0177 &&
               modes.c_cc[VKILL] == 025 && modes.c_cc[VEOF] == 4 && modes.c_cc[VMIN] == 1 && modes.c_cc[VTIME] == 0 &&
               modes.c_cc[VSUSP] == 032 && modes.c_cc[VWERASE] == 027 && modes.c_cc[VLNEXT] == 026,
           "not Linux's");
    // The master's modes are its replica's.
    struct termios master;
    modes.c_lflag &= ~ECHO;
    tcsetattr(pty.replica, TCSANOW, &modes);
    tcgetattr(pty.master, &master);
    report("master-modes", !(master.c_lflag & ECHO), "the master has modes of its own");
    close_pty(&pty);
}

// termios2 (TCGETS2, TCSETS2): the speeds a pseudo-terminal keeps, Linux's c_ispeed and c_ospeed.
// struct termios2 and its requests are <asm/termbits.h>'s, which <termios.h> cannot sit beside.
typedef struct {
    tcflag_t iflag, oflag, cflag, lflag;
    cc_t line, cc[19];
    speed_t ispeed, ospeed;
} Termios2;
enum { TCGETS2_ = 0x802c542a, TCSETS2_ = 0x402c542b, BOTHER_ = 010000, IBSHIFT_ = 16 };

static void check_speeds(void) {
    Pty pty;
    if (open_pty(&pty)) {
        report("speeds", 0, "no pseudo-terminal");
        return;
    }
    Termios2 modes;
    char detail[128];
    int got = !ioctl(pty.replica, TCGETS2_, &modes);
    snprintf(detail, sizeof(detail), "ispeed %u ospeed %u", modes.ispeed, modes.ospeed);
    report("speeds-default", got && modes.ispeed == 38400 && modes.ospeed == 38400, detail);
    // A speed of its own (BOTHER), for both: CIBAUD's B0 gives the input the output's.
    modes.cflag = (modes.cflag & ~(tcflag_t)CBAUD) | BOTHER_;
    modes.ospeed = 123456, modes.ispeed = 7;
    got = !ioctl(pty.replica, TCSETS2_, &modes) && !ioctl(pty.replica, TCGETS2_, &modes);
    snprintf(detail, sizeof(detail), "ispeed %u ospeed %u", modes.ispeed, modes.ospeed);
    report("speeds-own", got && modes.ospeed == 123456 && modes.ispeed == 123456, detail);
    // TCSETS with the BOTHER code keeps them; a code of its own replaces them.
    struct termios plain;
    tcgetattr(pty.replica, &plain);
    got = !tcsetattr(pty.replica, TCSANOW, &plain) && !ioctl(pty.replica, TCGETS2_, &modes);
    report("speeds-kept", got && modes.ospeed == 123456, "TCSETS lost the speed of its own");
    cfsetospeed(&plain, B9600);
    cfsetispeed(&plain, B9600);
    got = !tcsetattr(pty.replica, TCSANOW, &plain) && !ioctl(pty.master, TCGETS2_, &modes);
    snprintf(detail, sizeof(detail), "ispeed %u ospeed %u", modes.ispeed, modes.ospeed);
    report("speeds-code", got && modes.ospeed == 9600 && modes.ispeed == 9600, detail);
    close_pty(&pty);
}

static void check_canonical(void) {
    type_line("canonical", "abc\n", "abc\n", "abc\r\n");
    type_line("canonical-cr", "abc\r", "abc\n", "abc\r\n");
    type_line("erase", "abx\177c\n", "abc\n", "abx\b \bc\r\n");
    type_line("erase-control", "a\001\177b\n", "ab\n", "a^A\b \b\b \bb\r\n");
    type_line("kill", "foo\025bar\n", "bar\n", "foo\b \b\b \b\b \bbar\r\n");
    type_line("word-erase", "one two\027three\n", "one three\n", NULL);
    type_line("literal-next", "a\026\003b\n", "a\003b\n", NULL);
    type_line("eof-partial", "ab\004", "ab", "ab");
    type_line("eof-empty", "\004", "", "");
    // One read takes one line.
    Pty pty;
    if (open_pty(&pty)) return;
    write_text(pty.master, "one\ntwo\n");
    char got[64] = "";
    sleep_ms(50);
    ssize_t first = read(pty.replica, got, sizeof(got) - 1);
    report("one-line-a-read", first == 4 && !memcmp(got, "one\n", 4), shown(got));
    first = read(pty.replica, got, 2);
    ssize_t rest = read(pty.replica, got + 2, sizeof(got) - 3);
    report("partial-line-read", first == 2 && rest == 2 && !memcmp(got, "two\n", 4), "a line split badly");
    // A line not ended is not there to read.
    write_text(pty.master, "half");
    sleep_ms(50);
    int flags = fcntl(pty.replica, F_GETFL);
    fcntl(pty.replica, F_SETFL, flags | O_NONBLOCK);
    errno = 0;
    ssize_t none = read(pty.replica, got, sizeof(got));
    int error = errno, pending = -1;
    struct pollfd poller = {.fd = pty.replica, .events = POLLIN};
    int ready = poll(&poller, 1, 50);
    ioctl(pty.replica, FIONREAD, &pending);
    report("unfinished-line", none < 0 && error == EAGAIN && ready == 0 && pending == 0, "readable before its end");
    write_text(pty.master, "\n");
    sleep_ms(50);
    ioctl(pty.replica, FIONREAD, &pending);
    ready = poll(&poller, 1, 1000);
    report("finished-line", ready == 1 && pending == 5, "not readable at its end");
    fcntl(pty.replica, F_SETFL, flags);
    close_pty(&pty);
}

static void set_raw(int fd, int min, int time) {
    struct termios modes;
    tcgetattr(fd, &modes);
    cfmakeraw(&modes);
    modes.c_cc[VMIN] = (cc_t)min;
    modes.c_cc[VTIME] = (cc_t)time;
    tcsetattr(fd, TCSANOW, &modes);
}

static void check_raw(void) {
    Pty pty;
    if (open_pty(&pty)) return;
    set_raw(pty.replica, 1, 0);
    write_text(pty.master, "x\r");
    char got[64] = "", echo[64] = "";
    struct pollfd poller = {.fd = pty.replica, .events = POLLIN};
    sleep_ms(50);
    ssize_t count = poll(&poller, 1, 1000) == 1 ? read(pty.replica, got, sizeof(got)) : -1;
    drain(pty.master, echo, sizeof(echo), 100);
    report("raw", count == 2 && !memcmp(got, "x\r", 2) && !echo[0], "not as typed, or echoed");
    // VMIN 0, VTIME 0: what there is, at once.
    set_raw(pty.replica, 0, 0);
    long long start = now_ms();
    count = read(pty.replica, got, sizeof(got));
    report("vmin0-vtime0", count == 0 && now_ms() - start < 100, "waited");
    // VMIN 0, VTIME 2: 0 after 0.2 s.
    set_raw(pty.replica, 0, 2);
    start = now_ms();
    count = read(pty.replica, got, sizeof(got));
    long long took = now_ms() - start;
    char detail[64];
    snprintf(detail, sizeof(detail), "%zd after %lld ms", count, took);
    report("vmin0-vtime", count == 0 && took >= 150 && took < 2000, detail);
    // A byte that comes within VTIME ends it.
    pid_t child = fork();
    if (child == 0) {
        sleep_ms(50);
        _exit(!write_text(pty.master, "y"));
    }
    set_raw(pty.replica, 0, 50);
    start = now_ms();
    count = read(pty.replica, got, sizeof(got));
    took = now_ms() - start;
    waitpid(child, NULL, 0);
    snprintf(detail, sizeof(detail), "%zd after %lld ms", count, took);
    report("vtime-byte", count == 1 && got[0] == 'y' && took < 2000, detail);
    // VMIN 3: not readable before three.
    set_raw(pty.replica, 3, 0);
    write_text(pty.master, "ab");
    int before = poll(&poller, 1, 100);
    write_text(pty.master, "c");
    int after = poll(&poller, 1, 1000);
    count = read(pty.replica, got, sizeof(got));
    report("vmin", before == 0 && after == 1 && count == 3, "readable before VMIN bytes");
    // FIONREAD in raw mode counts what is there.
    int pending = -1;
    write_text(pty.master, "12345");
    sleep_ms(50);
    ioctl(pty.replica, FIONREAD, &pending);
    report("raw-fionread", pending == 5, "not the bytes there");
    tcflush(pty.replica, TCIFLUSH);
    ioctl(pty.replica, FIONREAD, &pending);
    report("tcflush", pending == 0, "input left");
    close_pty(&pty);
}

static void check_echo(void) {
    Pty pty;
    if (open_pty(&pty)) return;
    struct termios modes;
    char echo[64];
    // ECHOCTL in noncanonical mode.
    tcgetattr(pty.replica, &modes);
    modes.c_lflag &= ~ICANON;
    tcsetattr(pty.replica, TCSANOW, &modes);
    write_text(pty.master, "\001z");
    drain(pty.master, echo, sizeof(echo), 300);
    report("echoctl", !strcmp(echo, "^Az"), shown(echo));
    tcflush(pty.replica, TCIFLUSH);
    // ECHO off, ECHONL on: only the newline.
    modes.c_lflag |= ICANON | ECHONL;
    modes.c_lflag &= ~ECHO;
    tcsetattr(pty.replica, TCSANOW, &modes);
    write_text(pty.master, "secret\n");
    drain(pty.master, echo, sizeof(echo), 300);
    report("echonl", !strcmp(echo, "\r\n"), shown(echo));
    tcflush(pty.replica, TCIFLUSH);
    // Output: ONLCR, and nothing without OPOST.
    write_text(pty.replica, "a\nb");
    drain(pty.master, echo, sizeof(echo), 300);
    report("onlcr", !strcmp(echo, "a\r\nb"), shown(echo));
    modes.c_oflag &= ~OPOST;
    tcsetattr(pty.replica, TCSANOW, &modes);
    write_text(pty.replica, "a\nb");
    drain(pty.master, echo, sizeof(echo), 300);
    report("no-opost", !strcmp(echo, "a\nb"), shown(echo));
    // FIONREAD on the master: what the replica wrote.
    int pending = -1;
    write_text(pty.replica, "four");
    sleep_ms(50);
    ioctl(pty.master, FIONREAD, &pending);
    report("master-fionread", pending == 4, "not the bytes written");
    drain(pty.master, echo, sizeof(echo), 100);
    close_pty(&pty);
}

static volatile sig_atomic_t caught[NSIG];
static void count_signal(int signal) { ++caught[signal]; }

// A session leader whose controlling terminal is the replica `name`: it says 'r' on `to` once it
// catches SIGINT and SIGWINCH, then reports each it gets ('I', 'W', 'H' for SIGHUP), and what a
// read of the replica gives after a hangup ('0' end of file, 'E' EIO, '?').
static _Noreturn void leader(const char *name, int master, int to) {
    close(master); // the master's last close is the parent's
    setsid();
    int terminal = open(name, O_RDWR);
    if (terminal < 0 || tcgetpgrp(terminal) != getpid()) _exit(2);
    struct sigaction action = {.sa_handler = count_signal};
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGWINCH, &action, NULL);
    sigaction(SIGHUP, &action, NULL);
    if (write(to, "r", 1) != 1) _exit(3);
    int seen[NSIG] = {0};
    for (long long until = now_ms() + 10000; now_ms() < until;) {
        const struct {
            int signal;
            char letter;
        } kinds[] = {{SIGINT, 'I'}, {SIGWINCH, 'W'}, {SIGHUP, 'H'}};
        for (size_t index = 0; index < 3; ++index)
            if (caught[kinds[index].signal] > seen[kinds[index].signal]) {
                seen[kinds[index].signal] = caught[kinds[index].signal];
                if (write(to, &kinds[index].letter, 1) != 1) _exit(3);
                if (kinds[index].signal == SIGHUP) {
                    char byte;
                    errno = 0;
                    ssize_t count = read(terminal, &byte, 1);
                    char result = count == 0 ? '0' : count < 0 && errno == EIO ? 'E' : '?';
                    ssize_t wrote = write(terminal, "x", 1);
                    char write_result = wrote < 0 && errno == EIO ? 'E' : wrote == 1 ? '1' : '?';
                    if (write(to, &result, 1) != 1 || write(to, &write_result, 1) != 1) _exit(3);
                    _exit(0);
                }
            }
        sleep_ms(5);
    }
    _exit(4);
}

static int next_letter(int fd, int ms) {
    struct pollfd poller = {.fd = fd, .events = POLLIN};
    char letter;
    return poll(&poller, 1, ms) == 1 && read(fd, &letter, 1) == 1 ? letter : -1;
}

static void check_session(void) {
    Pty pty;
    if (open_pty(&pty)) return;
    close(pty.replica);
    pty.replica = -1;
    int pipe_fds[2];
    if (pipe(pipe_fds)) return;
    pid_t child = fork();
    if (child == 0) {
        close(pipe_fds[0]);
        leader(pty.name, pty.master, pipe_fds[1]);
    }
    close(pipe_fds[1]);
    int ready = next_letter(pipe_fds[0], 5000) == 'r';
    // ^C: SIGINT to the foreground group, "^C" echoed, the line typed so far gone, and so is the echo
    // of it that the master had not read yet.
    write_text(pty.master, "abc\003");
    int interrupted = ready && next_letter(pipe_fds[0], 5000) == 'I';
    char echo[64];
    drain(pty.master, echo, sizeof(echo), 200);
    report("interrupt", interrupted && !strcmp(echo, "^C"), shown(echo));
    write_text(pty.master, "d\n");
    char line[16] = "";
    int replica_now = open(pty.name, O_RDWR | O_NOCTTY);
    ssize_t count = replica_now < 0 ? -1 : read(replica_now, line, sizeof(line) - 1);
    report("interrupt-flushes", count == 2 && !strcmp(line, "d\n"), shown(line));
    drain(pty.master, echo, sizeof(echo), 100);
    // A new window size: SIGWINCH to the foreground group, and the replica reads it.
    struct winsize size = {.ws_row = 33, .ws_col = 101}, read_size = {0};
    ioctl(pty.master, TIOCSWINSZ, &size);
    int resized = next_letter(pipe_fds[0], 5000) == 'W';
    int replica = replica_now;
    ioctl(replica, TIOCGWINSZ, &read_size);
    report("winsize", resized && read_size.ws_row == 33 && read_size.ws_col == 101, "no SIGWINCH, or not the size");
    // The same size again sends nothing.
    ioctl(pty.master, TIOCSWINSZ, &size);
    report("winsize-same", next_letter(pipe_fds[0], 300) == -1, "SIGWINCH for no change");
    // Flow control: ^S stops what the replica writes, ^Q lets it go.
    fcntl(replica, F_SETFL, O_NONBLOCK);
    write_text(pty.master, "\023");
    sleep_ms(50);
    errno = 0;
    ssize_t stopped = write(replica, "z", 1);
    int error = errno;
    write_text(pty.master, "\021");
    sleep_ms(50);
    ssize_t going = write(replica, "z", 1);
    drain(pty.master, echo, sizeof(echo), 200);
    report("ixon", stopped < 0 && error == EAGAIN && going == 1 && !strcmp(echo, "z"), shown(echo));
    close(replica);
    // The master closes: the leader gets SIGHUP, its terminal reads end of file and writes fail.
    close(pty.master);
    int hung = next_letter(pipe_fds[0], 5000);
    int read_result = next_letter(pipe_fds[0], 5000), write_result = next_letter(pipe_fds[0], 5000);
    char detail[64];
    snprintf(detail, sizeof(detail), "signal %c, read %c, write %c", hung, read_result, write_result);
    report("hangup", hung == 'H' && read_result == '0' && write_result == 'E', detail);
    int status = 0;
    waitpid(child, &status, 0);
    close(pipe_fds[0]);
}

static void check_replica_closed(void) {
    Pty pty;
    if (open_pty(&pty)) return;
    write_text(pty.replica, "bye");
    close(pty.replica);
    pty.replica = -1;
    char got[16] = "";
    struct pollfd poller = {.fd = pty.master, .events = POLLIN};
    int ready = poll(&poller, 1, 1000);
    int hangup = ready == 1 && (poller.revents & POLLHUP);
    ssize_t count = read(pty.master, got, sizeof(got) - 1);
    errno = 0;
    ssize_t after = read(pty.master, got, 1);
    char detail[96];
    snprintf(detail, sizeof(detail), "revents %#x, read %zd then %zd (%s)", poller.revents, count, after,
             strerror(errno));
    report("replica-closed", hangup && count == 3 && after < 0 && errno == EIO, detail);
    close_pty(&pty);
}

static void check_dev_tty(void) {
    Pty pty;
    if (open_pty(&pty)) return;
    pid_t child = fork();
    if (child == 0) {
        setsid();
        if (ioctl(pty.replica, TIOCSCTTY, 0)) _exit(2);
        int tty = open("/dev/tty", O_RDWR);
        _exit(tty < 0 ? 3 : write_text(tty, "via tty") ? 0 : 4);
    }
    int status = -1;
    waitpid(child, &status, 0);
    char got[64] = "";
    drain(pty.master, got, sizeof(got), 500);
    report("dev-tty", WIFEXITED(status) && WEXITSTATUS(status) == 0 && !strcmp(got, "via tty"), shown(got));
    // Without a controlling terminal, /dev/tty does not open.
    child = fork();
    if (child == 0) {
        setsid();
        _exit(open("/dev/tty", O_RDWR) < 0 && errno == ENXIO ? 0 : 1);
    }
    waitpid(child, &status, 0);
    report("no-dev-tty", WIFEXITED(status) && WEXITSTATUS(status) == 0, "opened without a terminal");
    close_pty(&pty);
}

// A child writes more than the terminal holds; the master reads it all.
static void check_bulk(void) {
    Pty pty;
    if (open_pty(&pty)) return;
    set_raw(pty.replica, 1, 0);
    enum { TOTAL = 200000 };
    pid_t child = fork();
    if (child == 0) {
        char block[1000];
        memset(block, 'q', sizeof(block));
        for (int done = 0; done < TOTAL; done += (int)sizeof(block))
            if (write(pty.replica, block, sizeof(block)) != (ssize_t)sizeof(block)) _exit(1);
        _exit(0);
    }
    long total = 0;
    char buffer[4096];
    while (total < TOTAL) {
        struct pollfd poller = {.fd = pty.master, .events = POLLIN};
        if (poll(&poller, 1, 5000) != 1) break;
        ssize_t count = read(pty.master, buffer, sizeof(buffer));
        if (count <= 0) break;
        total += count;
    }
    int status = -1;
    waitpid(child, &status, 0);
    report("bulk-output", total == TOTAL && WIFEXITED(status) && WEXITSTATUS(status) == 0, "lost or stuck");
    close_pty(&pty);
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    check_device();
    check_modes();
    check_speeds();
    check_canonical();
    check_raw();
    check_echo();
    check_session();
    check_replica_closed();
    check_dev_tty();
    check_bulk();
    if (!failures) printf("PASSED\n");
    return failures != 0;
}
