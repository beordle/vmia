// Terminal job control, checked on pseudo-terminals the program makes itself: the signals typed
// characters send the foreground group, stops that wait reports, /dev/tty, taking a controlling
// terminal on open, the hangups of a session leader, and an orphaned group's reads and stops.
// Every expectation is Linux's: tests/linux/run.sh runs it on the host kernel first.
//
//   tty               the checks; prints "ok NAME" or "FAIL NAME", then PASSED, and exits 0 when
//                     all held. Without pseudo-terminals (wine) it says so and passes.
//   tty foreground    on the controlling terminal it was started with (tests/linux/pty_expect.py
//                     makes one): a foreground job gets the ^C and ^Z typed at it, not this
//                     process, and so does a vfork child in it (a second ^C). Prints "ready" before each character it waits for, then "done".
//
// What a check waits for (a job's end or stop, a byte from another process) it waits for without
// a limit: a slow host must not fail a check, nor skip the ones after it by giving up on a byte
// still to come. A wait that never ends is the harness's to stop (tests/linux/run.sh, EXPECT_HUNG).
//   tty shell SHELL   runs SHELL -i on a pseudo-terminal, as a terminal emulator does: a foreground
//                     "sleep 100" ends with ^C, and the shell goes on to its next command.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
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

static void sleep_ms(int ms) {
    struct timespec time = {ms / 1000, (long)(ms % 1000) * 1000000};
    while (nanosleep(&time, &time) && errno == EINTR) {}
}

// A new pseudo-terminal: its master, and its replica's name in `name`. -1 without one.
static int open_pty(char *name, size_t size) {
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    const char *replica = master >= 0 && !grantpt(master) && !unlockpt(master) ? ptsname(master) : NULL;
    if (!replica || strlen(replica) >= size) {
        if (master >= 0) close(master);
        return -1;
    }
    strcpy(name, replica);
    return master;
}

enum { FOREVER = -1 };

// Reads `fd` until `text` has come, for at most `ms` (FOREVER: until the end of the file): whether
// it came. What came is kept in `seen` (at most `size` - 1 bytes, the latest).
static int read_until(int fd, const char *text, int ms, char *seen, size_t size) {
    size_t length = 0;
    seen[0] = 0;
    for (int waited = 0; ms == FOREVER || waited < ms; waited += 10) {
        struct pollfd poller = {.fd = fd, .events = POLLIN};
        if (poll(&poller, 1, ms == FOREVER ? -1 : 10) <= 0) continue;
        char chunk[256];
        ssize_t count = read(fd, chunk, sizeof(chunk));
        if (count <= 0) return 0;
        for (ssize_t index = 0; index < count; ++index) {
            if (length == size - 1) memmove(seen, seen + 1, --length);
            seen[length++] = chunk[index];
        }
        seen[length] = 0;
        if (strstr(seen, text)) return 1;
    }
    return 0;
}

// One byte from `fd` within `ms` (FOREVER: whenever it comes), or -1 (and at the end of the file).
static int read_byte(int fd, int ms) {
    unsigned char byte;
    if (ms == FOREVER) {
        ssize_t count;
        while ((count = read(fd, &byte, 1)) < 0 && errno == EINTR) {}
        return count == 1 ? byte : -1;
    }
    struct pollfd poller = {.fd = fd, .events = POLLIN};
    return poll(&poller, 1, ms) == 1 && read(fd, &byte, 1) == 1 ? byte : -1;
}

static volatile sig_atomic_t caught[NSIG];
static int news = -1; // where a handler writes what it caught (hangup checks)

static void count_signal(int signal) {
    ++caught[signal];
    if (news >= 0) {
        char letter = signal == SIGHUP ? 'H' : signal == SIGCONT ? 'C' : '?';
        if (write(news, &letter, 1) != 1) _exit(3);
    }
}

static void catch(int signal) {
    struct sigaction action = {.sa_handler = count_signal};
    sigaction(signal, &action, NULL);
}

// waitpid(pid, status, options) that gives up after `ms` (FOREVER: never): whether `pid` came.
static int wait_within(pid_t pid, int *status, int options, int ms) {
    if (ms == FOREVER) {
        pid_t got;
        while ((got = waitpid(pid, status, options)) < 0 && errno == EINTR) {}
        return got == pid;
    }
    for (int waited = 0; waited < ms; waited += 10) {
        pid_t got = waitpid(pid, status, options | WNOHANG);
        if (got == pid) return 1;
        if (got < 0 && errno != EINTR) return 0;
        sleep_ms(10);
    }
    return 0;
}

static void reap_all(void) {
    while (waitpid(-1, NULL, WNOHANG) > 0) {}
}

// ---- A shell's foreground job ------------------------------------------------------------------

enum {
    BAD_ACQUIRE = 1, BAD_INT = 2, BAD_QUIT = 4, BAD_STOP = 8, BAD_CONT = 16, BAD_SHELL = 32, BAD_TTY = 64,
    BAD_VFORK = 128,
};

// A job in a group of its own, the terminal's foreground group: it tells `ready` (a pipe) it has
// its signals' default actions, then waits for them. Returns its pid.
static pid_t start_job(int terminal, const int ready[2]) {
    pid_t job = fork();
    if (job == 0) {
        setpgid(0, 0);
        signal(SIGINT, SIG_DFL), signal(SIGQUIT, SIG_DFL), signal(SIGTSTP, SIG_DFL), signal(SIGTTOU, SIG_DFL);
        if (write(ready[1], "j", 1) != 1) _exit(3);
        for (;;) pause();
    }
    if (job > 0) {
        setpgid(job, job);
        tcsetpgrp(terminal, job);
        if (read_byte(ready[0], FOREVER) != 'j') job = -1;
    }
    return job;
}

// A job like start_job's whose process catches SIGINT and vforks: its child, which is in the job's
// group with the default action, tells `ready` it waits, and waits. A ^C typed then ends the child,
// and the job's handler runs as vfork returns (the SIGINT was pending in the job since the ^C).
// The job exits with 0 when both held: 1 when the child did not die of SIGINT, 2 when the handler
// had not run by the time the child was waited for.
static pid_t start_vfork_job(int terminal, const int ready[2]) {
    pid_t job = fork();
    if (job == 0) {
        setpgid(0, 0);
        catch(SIGINT);
        pid_t child = vfork();
        if (child == 0) {
            signal(SIGINT, SIG_DFL);
            if (write(ready[1], "j", 1) != 1) _exit(3);
            for (;;) pause();
        }
        int status = 0;
        pid_t got;
        while ((got = waitpid(child, &status, 0)) < 0 && errno == EINTR) {}
        int bad = got != child || !WIFSIGNALED(status) || WTERMSIG(status) != SIGINT ? 1 : 0;
        _exit(bad | (caught[SIGINT] ? 0 : 2));
    }
    if (job > 0) {
        setpgid(job, job);
        tcsetpgrp(terminal, job);
        if (read_byte(ready[0], FOREVER) != 'j') job = -1;
    }
    return job;
}

// Types ^C (through `type`) at a job of start_vfork_job: whether it held.
static int vfork_job_interrupted(int terminal, const int ready[2], int (*type)(void *), void *context) {
    pid_t job = start_vfork_job(terminal, ready);
    int status = 0, ended = job > 0 && type(context) && wait_within(job, &status, 0, FOREVER);
    if (job > 0 && !ended) {
        kill(job, SIGKILL);
        waitpid(job, NULL, 0);
    }
    tcsetpgrp(terminal, getpgrp());
    return ended && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static int ask_for_interrupt(void *context) {
    return write(*(int *)context, "\003", 1) == 1;
}

static int announce_ready(void *context) {
    (void)context;
    printf("ready\n");
    fflush(stdout);
    return 1;
}

// The shell: a session leader that takes the replica `name` by opening it, runs a job for each of
// ^C, ^\ and ^Z, which the parent types when asked (`ask`), and checks that only the job got
// them. Then it writes to /dev/tty, asks the parent to read it from the master (T), and waits for
// its answer. Exits with the BAD_* bits of what did not hold.
static _Noreturn void shell(const char *name, int ask, int answer) {
    int bad = 0;
    setsid();
    int terminal = open(name, O_RDWR);
    if (terminal < 0 || tcgetsid(terminal) != getpid() || tcgetpgrp(terminal) != getpid()) bad |= BAD_ACQUIRE;
    signal(SIGTTOU, SIG_IGN);
    catch(SIGINT), catch(SIGQUIT), catch(SIGTSTP);
    int ready[2];
    if (pipe(ready)) _exit(127);
    const struct {
        char typed;
        int signal, bit;
    } jobs[] = {{'\003', SIGINT, BAD_INT}, {'\034', SIGQUIT, BAD_QUIT}, {'\032', SIGTSTP, BAD_STOP}};
    for (size_t index = 0; index < sizeof(jobs) / sizeof(jobs[0]); ++index) {
        pid_t job = start_job(terminal, ready);
        int status = 0;
        if (job < 0 || write(ask, &jobs[index].typed, 1) != 1 || !wait_within(job, &status, WUNTRACED, FOREVER)) {
            bad |= jobs[index].bit;
        } else if (jobs[index].signal == SIGTSTP) {
            if (!WIFSTOPPED(status) || WSTOPSIG(status) != SIGTSTP) bad |= BAD_STOP;
            kill(job, SIGCONT);
            if (!wait_within(job, &status, WCONTINUED, FOREVER) || !WIFCONTINUED(status)) bad |= BAD_CONT;
        } else if (!WIFSIGNALED(status) || WTERMSIG(status) != jobs[index].signal) {
            bad |= jobs[index].bit;
        }
        if (job > 0) {
            kill(job, SIGKILL);
            waitpid(job, NULL, 0);
        }
        tcsetpgrp(terminal, getpid());
    }
    // ^C reaches a vfork child in the foreground group too, not only the process that vforked it.
    if (!vfork_job_interrupted(terminal, ready, ask_for_interrupt, &ask)) bad |= BAD_VFORK;
    sleep_ms(200); // a signal that went astray has arrived by now
    if (caught[SIGINT] || caught[SIGQUIT] || caught[SIGTSTP]) bad |= BAD_SHELL;
    // /dev/tty is the controlling terminal: what goes to it comes out of the master.
    int tty = open("/dev/tty", O_RDWR);
    if (tty < 0 || tcgetsid(tty) != getpid() || write(tty, "<tty>", 5) != 5 || write(ask, "T", 1) != 1) bad |= BAD_TTY;
    read_byte(answer, FOREVER);
    _exit(bad);
}

static void check_foreground_job(void) {
    char name[64], seen[256];
    int master = open_pty(name, sizeof(name));
    int ask[2], answer[2];
    if (master < 0 || pipe(ask) || pipe(answer)) {
        report("foreground-job", 0, "no pseudo-terminal or pipe");
        return;
    }
    pid_t pid = fork();
    if (pid == 0) {
        close(ask[0]);
        close(master);
        shell(name, ask[1], answer[0]);
    }
    close(ask[1]);
    int tty_seen = 0;
    // Until the shell ends, which closes its end of `ask`.
    for (int byte; (byte = read_byte(ask[0], FOREVER)) >= 0;) {
        if (byte == 'T') {
            tty_seen = read_until(master, "<tty>", FOREVER, seen, sizeof(seen));
            if (write(answer[1], "k", 1) != 1) tty_seen = 0;
            break;
        }
        char typed = (char)byte;
        if (write(master, &typed, 1) != 1) break;
    }
    int status = -1;
    waitpid(pid, &status, 0);
    int bad = WIFEXITED(status) ? WEXITSTATUS(status) : 255;
    report("acquire-on-open", !(bad & BAD_ACQUIRE), "the session leader did not take the replica it opened");
    report("foreground-sigint", !(bad & BAD_INT), "^C did not end the foreground job");
    report("foreground-sigquit", !(bad & BAD_QUIT), "^\\ did not end the foreground job");
    report("foreground-sigtstp", !(bad & (BAD_STOP | BAD_CONT)), "^Z did not stop the job, or SIGCONT did not continue it");
    report("foreground-vfork", !(bad & BAD_VFORK), "^C did not end a vfork child in the foreground job");
    report("foreground-only", !(bad & BAD_SHELL), "the shell, in the background, got a typed signal");
    report("dev-tty", !(bad & BAD_TTY) && tty_seen, "/dev/tty is not the controlling terminal");
    close(ask[0]), close(answer[0]), close(answer[1]);
    close(master);
}

// ---- Controlling terminals ---------------------------------------------------------------------

static void check_acquire(void) {
    char name[64];
    int master = open_pty(name, sizeof(name));
    if (master < 0) {
        report("acquire-rules", 0, "no pseudo-terminal");
        return;
    }
    pid_t pid = fork();
    if (pid == 0) {
        int bad = 0;
        setsid();
        // Without a controlling terminal, /dev/tty is ENXIO.
        if (open("/dev/tty", O_RDWR) != -1 || errno != ENXIO) bad |= 1;
        // O_NOCTTY takes nothing.
        int quiet = open(name, O_RDWR | O_NOCTTY);
        if (quiet < 0 || tcgetsid(quiet) != -1) bad |= 2;
        // Nor does a process that does not lead its session.
        pid_t member = fork();
        if (member == 0) {
            int fd = open(name, O_RDWR);
            _exit(fd >= 0 && tcgetsid(fd) == -1 && errno == ENOTTY ? 0 : 1);
        }
        int status;
        if (waitpid(member, &status, 0) != member || !WIFEXITED(status) || WEXITSTATUS(status)) bad |= 4;
        // The leader does.
        int fd = open(name, O_RDWR);
        if (fd < 0 || tcgetsid(fd) != getpid() || tcgetsid(quiet) != getpid()) bad |= 8;
        _exit(bad);
    }
    int status = -1;
    waitpid(pid, &status, 0);
    int bad = WIFEXITED(status) ? WEXITSTATUS(status) : 255;
    report("dev-tty-none", !(bad & 1), "/dev/tty without a controlling terminal is not ENXIO");
    report("acquire-rules", !(bad & ~1), "O_NOCTTY or a non-leader took the terminal, or the leader did not");
    close(master);
}

// A session leader with the replica `name` as its controlling terminal and a job in the
// foreground that reports the SIGHUP and SIGCONT it gets on `to` (H, C), then D once its session
// has lost the terminal. The leader then lets go of the terminal (TIOCNOTTY) or ends.
static _Noreturn void hangup_session(const char *name, int to, int detach) {
    setsid();
    int terminal = open(name, O_RDWR);
    int ready[2];
    if (terminal < 0 || pipe(ready)) _exit(1);
    pid_t job = fork();
    if (job == 0) {
        setpgid(0, 0);
        news = to;
        catch(SIGHUP), catch(SIGCONT);
        if (write(ready[1], "j", 1) != 1) _exit(3);
        for (int waited = 0; !caught[SIGHUP] && waited < 1000; ++waited) sleep_ms(10);
        sleep_ms(100);
        if (tcgetsid(terminal) == -1 && write(to, "D", 1) != 1) _exit(3);
        _exit(0);
    }
    setpgid(job, job);
    tcsetpgrp(terminal, job);
    if (read_byte(ready[0], 5000) != 'j') _exit(1);
    if (detach) {
        ioctl(terminal, TIOCNOTTY);
        waitpid(job, NULL, 0);
    }
    _exit(0);
}

static void check_hangup(int detach) {
    const char *test = detach ? "tiocnotty-hangup" : "leader-exit-hangup";
    char name[64];
    int master = open_pty(name, sizeof(name));
    int heard[2];
    if (master < 0 || pipe(heard)) {
        report(test, 0, "no pseudo-terminal or pipe");
        return;
    }
    pid_t leader = fork();
    if (leader == 0) hangup_session(name, heard[1], detach);
    close(heard[1]);
    int hup = 0, cont = 0, lost = 0;
    for (int byte; (byte = read_byte(heard[0], 5000)) >= 0 && !lost;) {
        hup |= byte == 'H';
        cont |= byte == 'C';
        lost |= byte == 'D';
    }
    waitpid(leader, NULL, 0);
    sleep_ms(50);
    reap_all(); // the job, which came to this subreaper
    // Linux sends SIGCONT for TIOCNOTTY, and only SIGHUP when the leader of a pseudo-terminal's
    // session ends.
    report(test, hup && lost && (cont || !detach), detach ? "no SIGHUP and SIGCONT, or the session kept the terminal"
                                                          : "no SIGHUP, or the session kept the terminal");
    close(heard[0]);
    close(master);
}

// ---- Orphaned groups ---------------------------------------------------------------------------

// A session leader on the replica `name` (TOSTOP set) whose grandchild, in a group of its own,
// is orphaned when its parent ends: in the background, it reads and writes the terminal, and
// tells `to` whether both failed with EIO. The leader waits for a byte on `hold` before it ends.
// The grandchild reads only once its parent has ended, which it knows by its parent's id, taken
// before it was forked: getppid() in the grandchild may already be the subreaper's. Before, its
// group is not orphaned, and SIGTTIN would stop it. However long that takes: the caller's read of
// the verdict is the watchdog.
static _Noreturn void orphan_reader(const char *name, int to, int hold) {
    setsid();
    int terminal = open(name, O_RDWR);
    struct termios modes;
    if (terminal < 0 || tcgetattr(terminal, &modes)) _exit(1);
    modes.c_lflag |= TOSTOP;
    tcsetattr(terminal, TCSANOW, &modes);
    pid_t middle = fork();
    if (middle == 0) {
        pid_t parent = getpid();
        pid_t reader = fork();
        if (reader == 0) {
            setpgid(0, 0);
            while (getppid() == parent) sleep_ms(10);
            char byte;
            int read_eio = read(terminal, &byte, 1) == -1 && errno == EIO;
            int write_eio = write(terminal, "x", 1) == -1 && errno == EIO;
            char verdict = read_eio && write_eio ? 'E' : read_eio ? 'r' : write_eio ? 'w' : 'n';
            if (write(to, &verdict, 1) != 1) _exit(3);
            _exit(0);
        }
        setpgid(reader, reader);
        _exit(0);
    }
    waitpid(middle, NULL, 0);
    read_byte(hold, 10000);
    _exit(0);
}

// A grandchild in a group of its own stops; its parent ends, which orphans the group: it gets
// SIGHUP and SIGCONT, and tells `to` (H, C).
static _Noreturn void orphan_stopped(int to, int hold) {
    setsid();
    pid_t middle = fork();
    if (middle == 0) {
        pid_t stopped = fork();
        if (stopped == 0) {
            setpgid(0, 0);
            news = to;
            catch(SIGHUP), catch(SIGCONT);
            raise(SIGSTOP);
            for (int waited = 0; !caught[SIGHUP] && waited < 500; ++waited) sleep_ms(10);
            _exit(0);
        }
        setpgid(stopped, stopped);
        int status;
        if (waitpid(stopped, &status, WUNTRACED) != stopped || !WIFSTOPPED(status)) {
            kill(stopped, SIGKILL);
            _exit(1);
        }
        _exit(0);
    }
    waitpid(middle, NULL, 0);
    read_byte(hold, 10000);
    _exit(0);
}

static void check_orphans(void) {
    char name[64];
    int master = open_pty(name, sizeof(name));
    int heard[2], hold[2];
    if (master < 0 || pipe(heard) || pipe(hold)) {
        report("orphaned-background-eio", 0, "no pseudo-terminal or pipe");
        return;
    }
    pid_t leader = fork();
    if (leader == 0) orphan_reader(name, heard[1], hold[0]);
    int verdict = read_byte(heard[0], 10000);
    if (write(hold[1], "q", 1) != 1) verdict = -1;
    waitpid(leader, NULL, 0);
    sleep_ms(50);
    reap_all();
    report("orphaned-background-eio", verdict == 'E',
           verdict == 'r' ? "the write was not EIO" : verdict == 'w' ? "the read was not EIO" : "no EIO");

    leader = fork();
    if (leader == 0) orphan_stopped(heard[1], hold[0]);
    int hup = 0, cont = 0;
    for (int byte; !(hup && cont) && (byte = read_byte(heard[0], 5000)) >= 0;) {
        hup |= byte == 'H';
        cont |= byte == 'C';
    }
    if (write(hold[1], "q", 1) != 1) hup = 0;
    waitpid(leader, NULL, 0);
    sleep_ms(50);
    reap_all();
    report("orphaned-stopped-hangup", hup && cont, "the stopped orphaned group got no SIGHUP and SIGCONT");
    close(heard[0]), close(heard[1]), close(hold[0]), close(hold[1]);
    close(master);
}

// ---- On the terminal it was started with -------------------------------------------------------

static int foreground(void) {
    if (tcgetpgrp(0) != getpgrp()) {
        printf("FAIL foreground: not the terminal's foreground group\n");
        return 1;
    }
    signal(SIGTTOU, SIG_IGN);
    catch(SIGINT), catch(SIGTSTP);
    int ready[2];
    if (pipe(ready)) return 1;
    // ^C ends a job, and ^Z stops one, which SIGCONT continues.
    pid_t job = start_job(0, ready);
    printf("ready\n");
    fflush(stdout);
    int status = 0, ended = job > 0 && wait_within(job, &status, 0, FOREVER);
    report("terminal-sigint", ended && WIFSIGNALED(status) && WTERMSIG(status) == SIGINT,
           "^C did not end the foreground job");
    if (job > 0 && !ended) {
        kill(job, SIGKILL);
        waitpid(job, NULL, 0);
    }
    tcsetpgrp(0, getpgrp());
    job = start_job(0, ready);
    printf("ready\n");
    fflush(stdout);
    int stopped = job > 0 && wait_within(job, &status, WUNTRACED, FOREVER) && WIFSTOPPED(status) &&
                  WSTOPSIG(status) == SIGTSTP;
    if (job > 0) {
        kill(job, SIGCONT);
        stopped = stopped && wait_within(job, &status, WCONTINUED, FOREVER) && WIFCONTINUED(status);
        kill(job, SIGKILL);
        waitpid(job, NULL, 0);
    }
    report("terminal-sigtstp", stopped, "^Z did not stop the foreground job");
    tcsetpgrp(0, getpgrp());
    // And ^C reaches a vfork child in the foreground job, not only the process that vforked it.
    report("terminal-vfork", vfork_job_interrupted(0, ready, announce_ready, NULL),
           "^C did not end a vfork child in the foreground job");
    sleep_ms(200);
    report("terminal-foreground-only", !caught[SIGINT] && !caught[SIGTSTP], "this process got a typed signal");
    printf("done\n");
    return failures != 0;
}

// ---- A shell on a pseudo-terminal --------------------------------------------------------------

static int run_shell(const char *path) {
    char name[64], seen[4096];
    int master = open_pty(name, sizeof(name));
    if (master < 0) {
        printf("skip shell: no pseudo-terminals (errno %d)\n", errno);
        return 0;
    }
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        int terminal = open(name, O_RDWR);
        if (terminal < 0) _exit(127);
        // The default actions, as a terminal emulator starts its shell with, whatever this process
        // inherited (a background job of a shell without job control ignores SIGINT and SIGQUIT).
        signal(SIGINT, SIG_DFL), signal(SIGQUIT, SIG_DFL), signal(SIGTSTP, SIG_DFL);
        dup2(terminal, 0), dup2(terminal, 1), dup2(terminal, 2);
        if (terminal > 2) close(terminal);
        close(master);
        execl(path, path, "-i", (char *)NULL);
        _exit(127);
    }
    const char *prompt = getuid() ? "$ " : "# ";
    int ok = read_until(master, prompt, 10000, seen, sizeof(seen));
    // The job says when it runs in the foreground: "25ready", which the echo of the line does not show.
    const char *job = "(echo $((5*5))ready; exec sleep 100)\n";
    ok = ok && write(master, job, strlen(job)) == (ssize_t)strlen(job) &&
         read_until(master, "25ready", 10000, seen, sizeof(seen));
    ok = ok && write(master, "\003", 1) == 1;
    // The shell survives: it prompts again within seconds, and runs the next command.
    ok = ok && read_until(master, prompt, 10000, seen, sizeof(seen));
    report("shell-prompt-after-interrupt", ok, seen);
    const char *echo = "echo alive$((40+2))\n";
    ok = ok && write(master, echo, strlen(echo)) == (ssize_t)strlen(echo) &&
         read_until(master, "alive42", 10000, seen, sizeof(seen));
    report("shell-survives-interrupt", ok, seen);
    if (write(master, "exit\n", 5) != 5) ok = 0;
    int status = -1;
    for (int waited = 0; waited < 500 && waitpid(pid, &status, WNOHANG) == 0; ++waited) sleep_ms(10);
    if (status == -1) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
    }
    report("shell-exit", WIFEXITED(status) && WEXITSTATUS(status) == 0, "the shell did not end with exit");
    close(master);
    return failures != 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 1 && !strcmp(argv[1], "foreground")) return foreground();
    if (argc > 2 && !strcmp(argv[1], "shell")) return run_shell(argv[2]);
    char name[64];
    int probe = open_pty(name, sizeof(name));
    if (probe < 0) {
        printf("skip tty: no pseudo-terminals (errno %d)\nPASSED\n", errno);
        return 0;
    }
    close(probe);
    // The jobs whose parents end come here, to be reaped.
    prctl(PR_SET_CHILD_SUBREAPER, 1);
    check_foreground_job();
    check_acquire();
    check_hangup(1);
    check_hangup(0);
    check_orphans();
    printf(failures ? "FAILED\n" : "PASSED\n");
    return failures != 0;
}
