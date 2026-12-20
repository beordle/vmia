// Terminals (core/tty): the line discipline alone (core/tty/line.h), on what tests/linux/pty.c
// cannot reach from a guest in one go (a full buffer, every output mode, a change of ICANON with
// input there), and the instance's pseudo-terminals (core/tty/pty.h) through their files: the lock,
// the hangup of the master's close, and the number that comes back for the next one.

#include "check.h"
#include "instance.h"
#include "core/linux_errno.h"
#include "core/tty/line.h"
#include "core/tty/pty.h"

#include <string.h>

static KernelTtyLine line;

static size_t type(const char *text, KernelTtyEffects *effects) {
    KernelTtyEffects ignored = {0};
    return kernel_tty_receive(&line, (const uint8_t *)text, strlen(text), effects ? effects : &ignored);
}

// What the output holds, taken, as a string.
static const char *taken(void) {
    static char out[KERNEL_TTY_OUTPUT + 1];
    size_t count = kernel_tty_take_output(&line, (uint8_t *)out, KERNEL_TTY_OUTPUT);
    out[count] = 0;
    return out;
}

static const char *read_once(int timed_out) {
    static char out[KERNEL_TTY_INPUT + 1];
    int64_t count = kernel_tty_read(&line, (uint8_t *)out, KERNEL_TTY_INPUT, timed_out);
    if (count < 0) return count == -LINUX_EAGAIN ? "<wait>" : "<error>";
    out[count] = 0;
    return out;
}

static const char *escaped(const char *text) {
    static char buffers[2][512];
    static int next;
    char *out = buffers[next++ % 2];
    size_t length = 0;
    for (; *text && length < 500; ++text)
        length += (size_t)((unsigned char)*text >= 32 && *text != 127 ? snprintf(out + length, 8, "%c", *text)
                                                                     : snprintf(out + length, 8, "\\%03o", (unsigned char)*text));
    out[length] = 0;
    return out;
}

#define CHECK_STR(actual, expected)                                                               \
    do {                                                                                          \
        const char *a_ = (actual), *e_ = (expected);                                              \
        if (strcmp(a_, e_)) {                                                                     \
            fprintf(stderr, "%s:%d: %s is \"%s\", expected \"%s\"\n", __FILE__, __LINE__, #actual, escaped(a_), \
                    escaped(e_));                                                                 \
            ++check_failures;                                                                     \
        }                                                                                         \
    } while (0)

static void test_canonical(void) {
    kernel_tty_line_init(&line);
    KernelTtyEffects effects = {0};
    CHECK_EQ(type("ab", &effects), 2);
    CHECK(!effects.readable);
    CHECK_STR(read_once(0), "<wait>");
    CHECK_EQ(type("\tc\177\177", NULL), 4); // a tab, erased as the columns it took
    CHECK_STR(taken(), "ab\tc\b \b\b\b\b\b\b\b"); // the tab took 6 columns
    CHECK_EQ(type("\n", &effects), 1);
    CHECK(effects.readable);
    CHECK_STR(taken(), "\r\n");
    CHECK_STR(read_once(0), "ab\n");
    // ^D on an empty line is the end of file; after text it ends the line unread.
    type("x\004\004", NULL);
    CHECK_STR(read_once(0), "x");
    CHECK_STR(read_once(0), "");
    CHECK_STR(read_once(0), "<wait>");
}

static void test_full(void) {
    kernel_tty_line_init(&line);
    char text[KERNEL_TTY_INPUT + 10];
    memset(text, 'a', sizeof(text));
    text[sizeof(text) - 1] = 0;
    // A line longer than the buffer loses what does not fit, and can still end.
    CHECK_EQ(type(text, NULL), sizeof(text) - 1);
    CHECK_EQ(type("\n", NULL), 1);
    CHECK_EQ(kernel_tty_input_pending(&line), KERNEL_TTY_INPUT);
    // A full buffer of whole lines takes nothing more: the writer waits.
    CHECK_EQ(type("b", NULL), 1); // lost, as a line too long
    CHECK_EQ(type("\n", NULL), 0);
    CHECK(!kernel_tty_input_room(&line));
    CHECK_EQ(strlen(read_once(0)), KERNEL_TTY_INPUT);
    CHECK(kernel_tty_input_room(&line));
    // Noncanonical: full is full.
    KernelTermios modes = line.termios;
    modes.lflag &= ~(uint32_t)(KTTY_ICANON | KTTY_ECHO);
    kernel_tty_set_termios(&line, &modes);
    CHECK_EQ(type(text, NULL), KERNEL_TTY_INPUT);
    kernel_tty_flush(&line, 1, 1);
    CHECK_EQ(kernel_tty_input_pending(&line), 0);
}

static void test_modes(void) {
    kernel_tty_line_init(&line);
    // Input there when ICANON comes back on is one line.
    KernelTermios modes = line.termios;
    modes.lflag &= ~(uint32_t)KTTY_ICANON;
    kernel_tty_set_termios(&line, &modes);
    type("raw", NULL);
    taken();
    modes.lflag |= KTTY_ICANON;
    kernel_tty_set_termios(&line, &modes);
    CHECK(kernel_tty_readable(&line));
    CHECK_STR(read_once(0), "raw");
    // VMIN and VTIME.
    modes.lflag &= ~(uint32_t)(KTTY_ICANON | KTTY_ECHO);
    modes.cc[KTTY_VMIN] = 0;
    modes.cc[KTTY_VTIME] = 3;
    kernel_tty_set_termios(&line, &modes);
    CHECK_EQ(kernel_tty_read_timeout(&line), 3);
    CHECK_STR(read_once(0), "<wait>");
    CHECK_STR(read_once(1), "");
    modes.cc[KTTY_VMIN] = 2;
    kernel_tty_set_termios(&line, &modes);
    CHECK_EQ(kernel_tty_read_timeout(&line), 0); // VTIME runs from the first byte
    type("1", NULL);
    CHECK_EQ(kernel_tty_read_timeout(&line), 3);
    CHECK_STR(read_once(0), "<wait>");
    CHECK_STR(read_once(1), "1");
    // Output modes: tabs to spaces, CR to NL, no CR at column 0.
    kernel_tty_write(&line, (const uint8_t *)"\r", 1);
    taken();
    modes.oflag = KTTY_OPOST | KTTY_XTABS | KTTY_OCRNL;
    kernel_tty_set_termios(&line, &modes);
    CHECK_EQ(kernel_tty_write(&line, (const uint8_t *)"ab\tc\r", 5), 5);
    CHECK_STR(taken(), "ab      c\n");
    modes.oflag = KTTY_OPOST | KTTY_ONOCR;
    kernel_tty_set_termios(&line, &modes);
    kernel_tty_write(&line, (const uint8_t *)"x\r\r", 3);
    CHECK_STR(taken(), "x\r");
    // Flow control: VSTOP stops the output until VSTART.
    modes.iflag |= KTTY_IXON;
    kernel_tty_set_termios(&line, &modes);
    type("\023", NULL);
    CHECK_EQ(kernel_tty_write(&line, (const uint8_t *)"z", 1), 0);
    CHECK(!kernel_tty_write_room(&line));
    KernelTtyEffects effects = {0};
    type("\021", &effects);
    CHECK(effects.output);
    CHECK_EQ(kernel_tty_write(&line, (const uint8_t *)"z", 1), 1);
}

static void test_signals(void) {
    kernel_tty_line_init(&line);
    KernelTtyEffects effects = {0};
    type("abc\003", &effects);
    CHECK_EQ(effects.signals, 1u << 1); // SIGINT
    CHECK_STR(taken(), "^C");           // the echo of "abc" went with the flush
    CHECK_EQ(kernel_tty_input_pending(&line), 0);
    effects = (KernelTtyEffects){0};
    type("\034\032", &effects);
    CHECK_EQ(effects.signals, (1u << 2) | (1u << 19)); // SIGQUIT, SIGTSTP
    // A literal ^C is a character.
    type("\026\003\n", NULL);
    CHECK_STR(read_once(0), "\003\n");
}

static void test_pty(void) {
    TestInstance test;
    test_instance_start(&test, 1);
    Instance *instance = &test.local.instance;
    GuestFdResource master, replica, again;
    CHECK_EQ(kernel_pty_open_master(instance, KOPEN_RDWR, &master), 0);
    CHECK_EQ(kernel_pty_file(&master), 2);
    uint32_t number = 99, unlock = 0;
    CHECK_EQ(master.ops->ioctl(master.metadata, KERNEL_TIOCGPTN, &number), 0);
    CHECK_EQ(number, 0);
    CHECK_EQ(kernel_pty_open_replica(instance, 0, KOPEN_RDWR, &replica), -LINUX_EIO);
    CHECK_EQ(master.ops->ioctl(master.metadata, KERNEL_TIOCSPTLCK, &unlock), 0);
    CHECK_EQ(kernel_pty_open_replica(instance, 0, KOPEN_RDWR, &replica), 0);
    uint32_t numbers[4];
    CHECK_EQ(kernel_pty_list(instance, numbers, 4), 1);
    char out[64];
    CHECK_EQ(master.ops->write(master.metadata, "hi\n", 3, 0), 3);
    CHECK_EQ(replica.ops->read(replica.metadata, out, sizeof(out), 0), 3);
    CHECK_EQ(master.ops->read(master.metadata, out, sizeof(out), 0), 4); // "hi\r\n"
    CHECK_EQ(master.ops->read(master.metadata, out, sizeof(out), 0), -LINUX_EAGAIN);
    CHECK_EQ(replica.ops->write(replica.metadata, "ok", 2, 0), 2);
    CHECK_EQ(master.ops->read(master.metadata, out, sizeof(out), 0), 2);
    // The master goes: the replica is hung up, and its number is not listed.
    guest_resource_close(master);
    CHECK_EQ(replica.ops->read(replica.metadata, out, sizeof(out), 0), 0);
    CHECK_EQ(replica.ops->write(replica.metadata, "x", 1, 0), -LINUX_EIO);
    CHECK_EQ(kernel_pty_list(instance, numbers, 4), 0);
    CHECK_EQ(kernel_pty_open_replica(instance, 0, KOPEN_RDWR, &again), -LINUX_ENOENT);
    // The next terminal takes number 0 once the replica is gone too.
    CHECK_EQ(kernel_pty_open_master(instance, KOPEN_RDWR, &again), 0);
    CHECK_EQ(again.ops->ioctl(again.metadata, KERNEL_TIOCGPTN, &number), 0);
    CHECK_EQ(number, 1);
    guest_resource_close(replica);
    guest_resource_close(again);
    CHECK_EQ(kernel_pty_open_master(instance, KOPEN_RDWR, &again), 0);
    CHECK_EQ(again.ops->ioctl(again.metadata, KERNEL_TIOCGPTN, &number), 0);
    CHECK_EQ(number, 0);
    guest_resource_close(again);
    kernel_local_instance_destroy(&test.local);
}

// termios2's speeds, as Linux keeps them: what the codes say, a speed of its own for BOTHER
// (TCSETS2), the output's for an input code of B0, and a TCSETS that leaves a BOTHER code keeps
// what TCSETS2 gave.
static void test_speeds(void) {
    enum { CBAUD = 010017, BOTHER = 010000, B9600 = 015, B115200 = 010002, IBSHIFT = 16 };
    KernelTtyLine line;
    kernel_tty_line_init(&line);
    KernelTermios2 modes;
    kernel_tty_termios2(&line, &modes);
    CHECK_EQ(modes.ispeed, 38400);
    CHECK_EQ(modes.ospeed, 38400);
    modes.termios.cflag = (modes.termios.cflag & ~(uint32_t)CBAUD) | BOTHER;
    modes.ispeed = 7, modes.ospeed = 123456;
    kernel_tty_set_termios2(&line, &modes);
    kernel_tty_termios2(&line, &modes);
    CHECK_EQ(modes.ospeed, 123456);
    CHECK_EQ(modes.ispeed, 123456); // CIBAUD is B0: the output's
    modes.termios.cflag |= (uint32_t)BOTHER << IBSHIFT;
    modes.ispeed = 4321;
    kernel_tty_set_termios2(&line, &modes);
    KernelTermios plain = modes.termios;
    kernel_tty_set_termios(&line, &plain);
    kernel_tty_termios2(&line, &modes);
    CHECK_EQ(modes.ispeed, 4321);
    CHECK_EQ(modes.ospeed, 123456);
    plain.cflag = (plain.cflag & ~(uint32_t)CBAUD & ~((uint32_t)CBAUD << IBSHIFT)) | B115200 | (uint32_t)B9600 << IBSHIFT;
    kernel_tty_set_termios(&line, &plain);
    kernel_tty_termios2(&line, &modes);
    CHECK_EQ(modes.ospeed, 115200);
    CHECK_EQ(modes.ispeed, 9600);
}

int main(void) {
    test_canonical();
    test_full();
    test_modes();
    test_signals();
    test_pty();
    test_speeds();
    return check_result();
}
