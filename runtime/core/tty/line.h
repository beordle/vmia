#ifndef ELF_RUNTIME_CORE_TTY_LINE_H
#define ELF_RUNTIME_CORE_TTY_LINE_H

// A terminal's line discipline, Linux's n_tty as far as programs observe it (refactor/39-terminals.md):
// the terminal's modes (termios), what it does with each character typed at it (the input modes,
// canonical editing, the characters that are signals, flow control, echo) and with each written to
// it (the output modes), and when a read of it returns (a line, or VMIN and VTIME).
//
// Pure: the state is one pointer-free record, which a pseudo-terminal keeps in the instance's
// memory (core/tty/pty.h), and nothing here locks, waits or signals: what an input asks for (a
// signal to the foreground group, a wake-up of readers) comes back to the caller.

#include <stddef.h>
#include <stdint.h>

enum {
    KERNEL_TTY_INPUT = 4096,   // what a reader has not read yet, as Linux's N_TTY_BUF_SIZE
    KERNEL_TTY_OUTPUT = 16384, // what the other end (a pseudo-terminal's master) has not read yet
    KERNEL_TTY_NCCS = 19,
};

// struct termios as TCGETS gives it (Linux's struct termios, x86-64 and AArch64 alike).
typedef struct {
    uint32_t iflag, oflag, cflag, lflag;
    uint8_t line;
    uint8_t cc[KERNEL_TTY_NCCS];
} KernelTermios;
_Static_assert(sizeof(KernelTermios) == 36, "struct termios is 36 bytes");

// struct termios2 (TCGETS2): struct termios, then the input and output speeds in bits a second.
typedef struct {
    KernelTermios termios;
    uint32_t ispeed, ospeed;
} KernelTermios2;
_Static_assert(sizeof(KernelTermios2) == 44, "struct termios2 is 44 bytes");

// struct winsize.
typedef struct {
    uint16_t rows, cols, xpixel, ypixel;
} KernelWinsize;

// The flags and characters, by Linux's numbers.
enum {
    KTTY_IGNBRK = 01, KTTY_ISTRIP = 040, KTTY_INLCR = 0100, KTTY_IGNCR = 0200, KTTY_ICRNL = 0400,
    KTTY_IUCLC = 01000, KTTY_IXON = 02000, KTTY_IXANY = 04000, KTTY_IXOFF = 010000, KTTY_IUTF8 = 040000,
    KTTY_OPOST = 01, KTTY_OLCUC = 02, KTTY_ONLCR = 04, KTTY_OCRNL = 010, KTTY_ONOCR = 020, KTTY_ONLRET = 040,
    KTTY_TABDLY = 014000, KTTY_XTABS = 014000,
    KTTY_B38400 = 017, KTTY_CS8 = 060, KTTY_CREAD = 0200, KTTY_HUPCL = 02000,
    KTTY_ISIG = 01, KTTY_ICANON = 02, KTTY_ECHO = 010, KTTY_ECHOE = 020, KTTY_ECHOK = 040, KTTY_ECHONL = 0100,
    KTTY_NOFLSH = 0200, KTTY_TOSTOP = 0400, KTTY_ECHOCTL = 01000, KTTY_ECHOPRT = 02000, KTTY_ECHOKE = 04000,
    KTTY_IEXTEN = 0100000,
    KTTY_VINTR = 0, KTTY_VQUIT = 1, KTTY_VERASE = 2, KTTY_VKILL = 3, KTTY_VEOF = 4, KTTY_VTIME = 5, KTTY_VMIN = 6,
    KTTY_VSTART = 8, KTTY_VSTOP = 9, KTTY_VSUSP = 10, KTTY_VEOL = 11, KTTY_VREPRINT = 12, KTTY_VWERASE = 14,
    KTTY_VLNEXT = 15, KTTY_VEOL2 = 16,
};

// The line: its modes and window size, what was typed and not read, what was written and not
// taken. Counters run free; an index is a counter modulo the buffer's size.
typedef struct {
    KernelTermios termios;
    // The input and output speeds in bits a second, Linux's c_ispeed and c_ospeed: what the baud
    // codes say, or a speed of its own where a code is BOTHER (TCSETS2).
    uint32_t ispeed, ospeed;
    KernelWinsize size;
    // Input: [read_tail, canon_head) is whole lines in canonical mode, [canon_head, read_head) the
    // line being edited; in noncanonical mode all of [read_tail, read_head) is there to read.
    uint32_t read_tail, canon_head, read_head;
    uint32_t output_tail, output_head;
    uint32_t column;       // the output's column, for erasing a tab
    uint32_t canon_column; // the column the line being edited started at
    uint8_t literal;       // the next character is taken as it is (VLNEXT)
    uint8_t stopped;       // output stopped (IXON's VSTOP)
    uint8_t reserved[2];
    uint8_t input[KERNEL_TTY_INPUT];
    uint8_t delimiters[KERNEL_TTY_INPUT / 8]; // which input bytes end a line
    uint8_t eofs[KERNEL_TTY_INPUT / 8];       // which of those are an end of file (VEOF), not read
    uint8_t output[KERNEL_TTY_OUTPUT];
} KernelTtyLine;

// What an input asks of the terminal's owner, besides what it changed in the line.
typedef struct {
    uint32_t signals;  // bit signal - 1 of each signal for the foreground group (ISIG)
    uint8_t readable;  // a reader may find something now
    uint8_t output;    // the output has more (echo), or may go on (VSTART)
} KernelTtyEffects;

// Linux's modes and characters for a new pseudo-terminal, and an empty line.
void kernel_tty_line_init(KernelTtyLine *line);

// Typed input (a pseudo-terminal master's write): how many of `count` bytes it took. It stops when
// the reader's buffer is full; a line that is too long loses the characters past its room, as
// Linux's does.
size_t kernel_tty_receive(KernelTtyLine *line, const uint8_t *bytes, size_t count, KernelTtyEffects *effects);
// Whether some input would be taken now.
int kernel_tty_input_room(const KernelTtyLine *line);

// A read: the bytes read, or -EAGAIN when the reader waits (for a line, for VMIN bytes, for its
// VTIME, which `timed_out` says has passed: the caller keeps the clock). 0 is end of file (VEOF on
// an empty line), or VTIME passed with nothing.
int64_t kernel_tty_read(KernelTtyLine *line, uint8_t *out, size_t count, int timed_out);
// How long a read that waits now waits at most, in tenths of a second (VTIME); 0 for no limit.
unsigned kernel_tty_read_timeout(const KernelTtyLine *line);
// Whether a reader finds something, as poll(2) asks (a VMIN of more than 1 counts).
int kernel_tty_readable(const KernelTtyLine *line);
// What FIONREAD answers: whole lines in canonical mode, else every byte there.
uint32_t kernel_tty_input_pending(const KernelTtyLine *line);

// A write to the terminal (a pseudo-terminal replica's), through the output modes: how many of
// `count` bytes it took (0: no room, or output stopped).
size_t kernel_tty_write(KernelTtyLine *line, const uint8_t *bytes, size_t count);
// Whether a write would take something now.
int kernel_tty_write_room(const KernelTtyLine *line);

// What the other end reads of the output, and how much is there.
size_t kernel_tty_take_output(KernelTtyLine *line, uint8_t *out, size_t count);
uint32_t kernel_tty_output_pending(const KernelTtyLine *line);

// TCSETS2: the new modes, with what changing ICANON does to the input, and the speeds as Linux's
// set_termios keeps them (tty_termios_baud_rate, tty_termios_input_baud_rate): the output's is its
// code's (CBAUD), or `termios`'s own where the code is BOTHER; the input's its code's (CIBAUD), the
// output's where that code is B0, or its own where BOTHER.
void kernel_tty_set_termios2(KernelTtyLine *line, const KernelTermios2 *termios);
// TCSETS: the same with the speeds the line has, which a BOTHER code keeps.
void kernel_tty_set_termios(KernelTtyLine *line, const KernelTermios *termios);
// TCGETS2: the modes and the speeds.
void kernel_tty_termios2(const KernelTtyLine *line, KernelTermios2 *out);
// TCFLSH: forgets the input, the output, or both.
void kernel_tty_flush(KernelTtyLine *line, int input, int output);
// TCXONC's TCOOFF and TCOON.
void kernel_tty_stop(KernelTtyLine *line, int stop);

#endif
