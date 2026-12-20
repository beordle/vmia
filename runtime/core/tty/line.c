// A terminal's line discipline (core/tty/line.h), after Linux's drivers/tty/n_tty.c.

#include "core/tty/line.h"
#include "core/linux_errno.h"

#include <string.h>

enum { DISABLED = 0 }; // a control character of 0 is none (_POSIX_VDISABLE)
enum { SIGNAL_INT = 2, SIGNAL_QUIT = 3, SIGNAL_TSTP = 20 };

static uint32_t input_index(uint32_t counter) { return counter & (KERNEL_TTY_INPUT - 1); }
static uint32_t output_index(uint32_t counter) { return counter & (KERNEL_TTY_OUTPUT - 1); }

static int bit(const uint8_t *map, uint32_t counter) {
    uint32_t index = input_index(counter);
    return (map[index / 8] >> (index % 8)) & 1;
}

static void set_bit(uint8_t *map, uint32_t counter, int value) {
    uint32_t index = input_index(counter);
    if (value) map[index / 8] |= (uint8_t)(1u << (index % 8));
    else map[index / 8] &= (uint8_t)~(1u << (index % 8));
}

static int is_control(uint8_t c) { return c < 32 || c == 127; }
static int is_word(uint8_t c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

void kernel_tty_line_init(KernelTtyLine *line) {
    memset(line, 0, sizeof(*line));
    // Linux's tty_std_termios with the pseudo-terminal replica's control modes (pty.c, unix98).
    line->termios = (KernelTermios){
        .iflag = KTTY_ICRNL | KTTY_IXON,
        .oflag = KTTY_OPOST | KTTY_ONLCR,
        .cflag = KTTY_B38400 | KTTY_CS8 | KTTY_CREAD,
        .lflag = KTTY_ISIG | KTTY_ICANON | KTTY_ECHO | KTTY_ECHOE | KTTY_ECHOK | KTTY_ECHOCTL | KTTY_ECHOKE |
                 KTTY_IEXTEN,
        .cc = {3, 034, 0177, 025, 4, 0, 1, 0, 021, 023, 032, 0, 022, 017, 027, 026, 0},
    };
    line->ispeed = line->ospeed = 38400;
}

// ---- Output -------------------------------------------------------------------------------------

static uint32_t output_free(const KernelTtyLine *line) {
    return KERNEL_TTY_OUTPUT - (line->output_head - line->output_tail);
}

static void put_output(KernelTtyLine *line, uint8_t c) {
    line->output[output_index(line->output_head++)] = c;
}

// The most bytes one character becomes through the output modes.
enum { WIDEST_OUTPUT = 8 };

// One character through the output modes (Linux's do_output_char); the caller made room for it.
static void output_char(KernelTtyLine *line, uint8_t c) {
    const KernelTermios *t = &line->termios;
    if (!(t->oflag & KTTY_OPOST)) {
        put_output(line, c);
        return;
    }
    switch (c) {
    case '\n':
        if (t->oflag & KTTY_ONLRET) line->column = 0;
        if (t->oflag & KTTY_ONLCR) {
            line->column = 0;
            put_output(line, '\r');
        }
        put_output(line, '\n');
        return;
    case '\r':
        if ((t->oflag & KTTY_ONOCR) && line->column == 0) return;
        if (t->oflag & KTTY_OCRNL) {
            if (t->oflag & KTTY_ONLRET) line->column = 0;
            put_output(line, '\n');
            return;
        }
        line->column = 0;
        put_output(line, '\r');
        return;
    case '\t': {
        uint32_t spaces = 8 - (line->column & 7);
        if ((t->oflag & KTTY_TABDLY) == KTTY_XTABS) {
            line->column += spaces;
            while (spaces--) put_output(line, ' ');
            return;
        }
        line->column += spaces;
        put_output(line, '\t');
        return;
    }
    case '\b':
        if (line->column > 0) --line->column;
        put_output(line, '\b');
        return;
    default:
        if (!is_control(c)) {
            if ((t->oflag & KTTY_OLCUC) && c >= 'a' && c <= 'z') c = (uint8_t)(c - 'a' + 'A');
            // A UTF-8 continuation byte takes no column of its own.
            if (!((t->iflag & KTTY_IUTF8) && (c & 0xc0) == 0x80)) ++line->column;
        }
        put_output(line, c);
    }
}

// Echo: what the line shows of the input. Where the output is full it is lost, as a terminal that
// is not read loses its echo.
static void echo_raw(KernelTtyLine *line, uint8_t c) {
    if (output_free(line) >= WIDEST_OUTPUT) output_char(line, c);
}

// A character as echo shows it: a control character as ^X with ECHOCTL (but a tab, and a newline
// outside canonical mode's line ends, as Linux's echo_char).
static void echo_char(KernelTtyLine *line, uint8_t c) {
    if ((line->termios.lflag & KTTY_ECHOCTL) && is_control(c) && c != '\t') {
        if (output_free(line) < WIDEST_OUTPUT) return;
        put_output(line, '^');
        put_output(line, (uint8_t)(c ^ 0100));
        line->column += 2;
        return;
    }
    echo_raw(line, c);
}

size_t kernel_tty_write(KernelTtyLine *line, const uint8_t *bytes, size_t count) {
    if (line->stopped) return 0;
    size_t taken = 0;
    while (taken < count && output_free(line) >= WIDEST_OUTPUT) output_char(line, bytes[taken++]);
    return taken;
}

int kernel_tty_write_room(const KernelTtyLine *line) {
    return !line->stopped && output_free(line) >= WIDEST_OUTPUT;
}

size_t kernel_tty_take_output(KernelTtyLine *line, uint8_t *out, size_t count) {
    size_t taken = 0;
    while (taken < count && line->output_tail != line->output_head)
        out[taken++] = line->output[output_index(line->output_tail++)];
    return taken;
}

uint32_t kernel_tty_output_pending(const KernelTtyLine *line) { return line->output_head - line->output_tail; }

// ---- Input --------------------------------------------------------------------------------------

static uint32_t input_count(const KernelTtyLine *line) { return line->read_head - line->read_tail; }

static void put_input(KernelTtyLine *line, uint8_t c, int delimiter, int eof) {
    uint32_t at = line->read_head++;
    line->input[input_index(at)] = c;
    set_bit(line->delimiters, at, delimiter);
    set_bit(line->eofs, at, eof);
}

static int is_char(const KernelTtyLine *line, uint8_t c, int which) {
    return line->termios.cc[which] != DISABLED && c == line->termios.cc[which];
}

// The column the line being edited reaches, from where it started.
static uint32_t line_column(const KernelTtyLine *line) {
    uint32_t column = line->canon_column;
    for (uint32_t at = line->canon_head; at != line->read_head; ++at) {
        uint8_t c = line->input[input_index(at)];
        if (c == '\t') column = (column | 7) + 1;
        else if (is_control(c)) column += (line->termios.lflag & KTTY_ECHOCTL) ? 2 : 0;
        else if (!((line->termios.iflag & KTTY_IUTF8) && (c & 0xc0) == 0x80)) ++column;
    }
    return column;
}

enum { ERASE, WORD_ERASE, KILL };

// VERASE, VWERASE and VKILL on the line being edited (Linux's eraser).
static void erase(KernelTtyLine *line, int kind) {
    const KernelTermios *t = &line->termios;
    if (line->read_head == line->canon_head) return;
    int echo = (t->lflag & KTTY_ECHO) != 0;
    if (kind == KILL) {
        if (!echo) {
            line->read_head = line->canon_head;
            return;
        }
        if (!(t->lflag & KTTY_ECHOK) || !(t->lflag & KTTY_ECHOKE) || !(t->lflag & KTTY_ECHOE)) {
            line->read_head = line->canon_head;
            echo_char(line, t->cc[KTTY_VKILL]);
            if (t->lflag & KTTY_ECHOK) echo_raw(line, '\n');
            return;
        }
    }
    unsigned words = 0;
    while (line->read_head != line->canon_head) {
        uint32_t before = line_column(line);
        uint32_t at = line->read_head - 1;
        uint8_t c = line->input[input_index(at)];
        // A character of several UTF-8 bytes goes whole.
        while ((t->iflag & KTTY_IUTF8) && (c & 0xc0) == 0x80 && at != line->canon_head)
            c = line->input[input_index(--at)];
        if (kind == WORD_ERASE) {
            if (is_word(c)) ++words;
            else if (words) break;
        }
        line->read_head = at;
        if (echo) {
            if (kind == ERASE && !(t->lflag & KTTY_ECHOE)) {
                echo_char(line, t->cc[KTTY_VERASE]);
            } else {
                // Back over what the character took on the screen.
                for (uint32_t back = before - line_column(line); back; --back) {
                    if (c == '\t') {
                        echo_raw(line, '\b');
                    } else {
                        echo_raw(line, '\b');
                        echo_raw(line, ' ');
                        echo_raw(line, '\b');
                    }
                }
            }
        }
        if (kind == ERASE) break;
    }
}

// A whole line is there: the readers may have it.
static void end_line(KernelTtyLine *line, KernelTtyEffects *effects) {
    line->canon_head = line->read_head;
    line->canon_column = line->column;
    effects->readable = 1;
}

// A character that is a signal (ISIG): what Linux's isig and n_tty_receive_signal_char do.
static void signal_char(KernelTtyLine *line, uint8_t c, int signal, KernelTtyEffects *effects) {
    effects->signals |= 1u << (signal - 1);
    if (!(line->termios.lflag & KTTY_NOFLSH)) kernel_tty_flush(line, 1, 1);
    if (line->termios.iflag & KTTY_IXON) line->stopped = 0;
    if (line->termios.lflag & KTTY_ECHO) {
        echo_char(line, c);
        effects->output = 1;
    }
}

// Whether a reader's buffer has room for `c`: a line end needs the last place, which ordinary
// characters leave free in canonical mode so that the line can still end.
static int room_for(const KernelTtyLine *line, int line_end) {
    uint32_t used = input_count(line);
    if (!(line->termios.lflag & KTTY_ICANON)) return used < KERNEL_TTY_INPUT;
    return used < KERNEL_TTY_INPUT - (line_end ? 0 : 1);
}

// One character typed at the terminal: 1 when taken, 0 when the input is full and it waits.
static int receive_char(KernelTtyLine *line, uint8_t c, KernelTtyEffects *effects) {
    const KernelTermios *t = &line->termios;
    uint32_t lflag = t->lflag, iflag = t->iflag;
    int canonical = (lflag & KTTY_ICANON) != 0, echo = (lflag & KTTY_ECHO) != 0;
    if (iflag & KTTY_ISTRIP) c &= 0x7f;
    if ((iflag & KTTY_IUCLC) && (lflag & KTTY_IEXTEN) && c >= 'A' && c <= 'Z') c = (uint8_t)(c - 'A' + 'a');
    if (line->literal) {
        if (!room_for(line, 0)) return !canonical ? 0 : 1;
        line->literal = 0;
        if (echo) {
            if (lflag & KTTY_ECHOCTL) echo_raw(line, '\b'), echo_raw(line, '\b');
            echo_char(line, c);
            effects->output = 1;
        }
        put_input(line, c, 0, 0);
        if (!canonical) effects->readable = 1;
        return 1;
    }
    if (iflag & KTTY_IXON) {
        if (is_char(line, c, KTTY_VSTOP)) {
            line->stopped = 1;
            return 1;
        }
        if (is_char(line, c, KTTY_VSTART)) {
            line->stopped = 0;
            effects->output = 1;
            return 1;
        }
        if ((iflag & KTTY_IXANY) && line->stopped) {
            line->stopped = 0;
            effects->output = 1;
        }
    }
    if (lflag & KTTY_ISIG) {
        int signal = is_char(line, c, KTTY_VINTR) ? SIGNAL_INT
                     : is_char(line, c, KTTY_VQUIT) ? SIGNAL_QUIT
                     : is_char(line, c, KTTY_VSUSP) ? SIGNAL_TSTP : 0;
        if (signal) {
            signal_char(line, c, signal, effects);
            return 1;
        }
    }
    if (c == '\r') {
        if (iflag & KTTY_IGNCR) return 1;
        if (iflag & KTTY_ICRNL) c = '\n';
    } else if (c == '\n' && (iflag & KTTY_INLCR)) {
        c = '\r';
    }
    if (canonical) {
        if (is_char(line, c, KTTY_VERASE) || is_char(line, c, KTTY_VKILL) ||
            (is_char(line, c, KTTY_VWERASE) && (lflag & KTTY_IEXTEN))) {
            erase(line, is_char(line, c, KTTY_VERASE) ? ERASE : is_char(line, c, KTTY_VKILL) ? KILL : WORD_ERASE);
            effects->output = 1;
            return 1;
        }
        if (is_char(line, c, KTTY_VLNEXT) && (lflag & KTTY_IEXTEN)) {
            line->literal = 1;
            if (echo && (lflag & KTTY_ECHOCTL)) {
                echo_raw(line, '^');
                echo_raw(line, '\b');
                effects->output = 1;
            }
            return 1;
        }
        if (is_char(line, c, KTTY_VREPRINT) && echo && (lflag & KTTY_IEXTEN)) {
            echo_char(line, c);
            echo_raw(line, '\n');
            line->canon_column = line->column;
            for (uint32_t at = line->canon_head; at != line->read_head; ++at)
                echo_char(line, line->input[input_index(at)]);
            effects->output = 1;
            return 1;
        }
        if (c == '\n') {
            if (!room_for(line, 1)) return 0;
            if (echo || (lflag & KTTY_ECHONL)) {
                echo_raw(line, '\n');
                effects->output = 1;
            }
            put_input(line, c, 1, 0);
            end_line(line, effects);
            return 1;
        }
        if (is_char(line, c, KTTY_VEOF)) {
            if (!room_for(line, 1)) return 0;
            put_input(line, 0, 1, 1);
            end_line(line, effects);
            return 1;
        }
        if (is_char(line, c, KTTY_VEOL) || (is_char(line, c, KTTY_VEOL2) && (lflag & KTTY_IEXTEN))) {
            if (!room_for(line, 1)) return 0;
            if (echo) {
                echo_char(line, c);
                effects->output = 1;
            }
            put_input(line, c, 1, 0);
            end_line(line, effects);
            return 1;
        }
        // A line too long for the buffer loses what does not fit.
        if (!room_for(line, 0)) return 1;
    } else if (!room_for(line, 0)) {
        return 0;
    }
    if (echo) {
        if (canonical && line->canon_head == line->read_head) line->canon_column = line->column;
        echo_char(line, c);
        effects->output = 1;
    }
    put_input(line, c, 0, 0);
    if (!canonical) effects->readable = 1;
    return 1;
}

size_t kernel_tty_receive(KernelTtyLine *line, const uint8_t *bytes, size_t count, KernelTtyEffects *effects) {
    size_t taken = 0;
    while (taken < count && receive_char(line, bytes[taken], effects)) ++taken;
    return taken;
}

int kernel_tty_input_room(const KernelTtyLine *line) { return room_for(line, 1); }

// ---- Reading ------------------------------------------------------------------------------------

static int64_t read_line(KernelTtyLine *line, uint8_t *out, size_t count) {
    size_t copied = 0;
    while (line->read_tail != line->canon_head) {
        uint32_t at = line->read_tail;
        int delimiter = bit(line->delimiters, at), eof = bit(line->eofs, at);
        if (eof) {
            // The end of file ends the line without being read; on an empty line, it is the end.
            ++line->read_tail;
            break;
        }
        if (copied == count) break;
        out[copied++] = line->input[input_index(at)];
        ++line->read_tail;
        if (delimiter) break;
    }
    return (int64_t)copied;
}

int64_t kernel_tty_read(KernelTtyLine *line, uint8_t *out, size_t count, int timed_out) {
    const KernelTermios *t = &line->termios;
    if (t->lflag & KTTY_ICANON) {
        if (line->read_tail == line->canon_head) return -LINUX_EAGAIN;
        return read_line(line, out, count);
    }
    uint32_t available = input_count(line);
    unsigned minimum = t->cc[KTTY_VMIN], time = t->cc[KTTY_VTIME];
    size_t wanted = minimum < count ? minimum : count;
    int enough = minimum ? available >= wanted : time ? available > 0 : 1;
    if (!enough && !(timed_out && time && (available || !minimum))) return -LINUX_EAGAIN;
    size_t copied = 0;
    while (copied < count && line->read_tail != line->read_head)
        out[copied++] = line->input[input_index(line->read_tail++)];
    return (int64_t)copied;
}

unsigned kernel_tty_read_timeout(const KernelTtyLine *line) {
    const KernelTermios *t = &line->termios;
    if ((t->lflag & KTTY_ICANON) || !t->cc[KTTY_VTIME]) return 0;
    // With VMIN, VTIME runs from the first byte on.
    return !t->cc[KTTY_VMIN] || input_count(line) ? t->cc[KTTY_VTIME] : 0;
}

int kernel_tty_readable(const KernelTtyLine *line) {
    const KernelTermios *t = &line->termios;
    if (t->lflag & KTTY_ICANON) return line->read_tail != line->canon_head;
    uint32_t amount = !t->cc[KTTY_VTIME] && t->cc[KTTY_VMIN] ? t->cc[KTTY_VMIN] : 1;
    return input_count(line) >= amount;
}

uint32_t kernel_tty_input_pending(const KernelTtyLine *line) {
    return line->termios.lflag & KTTY_ICANON ? line->canon_head - line->read_tail : input_count(line);
}

// ---- Modes --------------------------------------------------------------------------------------

enum { CBAUD = 010017, CBAUDEX = 010000, BOTHER = 010000, IBSHIFT = 16 };

static void set_modes(KernelTtyLine *line, const KernelTermios *termios);

// What baud code `code` (CBAUD's bits of c_cflag, CBAUDEX's included) stands for, or `own` for
// BOTHER, a speed of its own.
static uint32_t baud_rate(uint32_t code, uint32_t own) {
    static const uint32_t rates[] = {
        0,      50,     75,     110,    134,    150,    200,     300,     600,     1200,    1800,
        2400,   4800,   9600,   19200,  38400,  0 /* BOTHER */,   57600,   115200,  230400,  460800,
        500000, 576000, 921600, 1000000, 1152000, 1500000, 2000000, 2500000, 3000000, 3500000, 4000000,
    };
    if (code == BOTHER) return own;
    return rates[(code & 017) + (code & CBAUDEX ? 16 : 0)];
}

void kernel_tty_set_termios2(KernelTtyLine *line, const KernelTermios2 *termios) {
    uint32_t cflag = termios->termios.cflag, input = (cflag >> IBSHIFT) & CBAUD;
    uint32_t ospeed = baud_rate(cflag & CBAUD, termios->ospeed);
    line->ispeed = input ? baud_rate(input, termios->ispeed) : ospeed;
    line->ospeed = ospeed;
    set_modes(line, &termios->termios);
}

void kernel_tty_set_termios(KernelTtyLine *line, const KernelTermios *termios) {
    KernelTermios2 with_speeds = {*termios, line->ispeed, line->ospeed};
    kernel_tty_set_termios2(line, &with_speeds);
}

void kernel_tty_termios2(const KernelTtyLine *line, KernelTermios2 *out) {
    out->termios = line->termios;
    out->ispeed = line->ispeed;
    out->ospeed = line->ospeed;
}

// The modes, with what changing ICANON does to the input.
static void set_modes(KernelTtyLine *line, const KernelTermios *termios) {
    uint32_t changed = line->termios.lflag ^ termios->lflag;
    line->termios = *termios;
    if (changed & KTTY_ICANON) {
        // What is there becomes one line in canonical mode, or plain bytes out of it.
        memset(line->delimiters, 0, sizeof(line->delimiters));
        memset(line->eofs, 0, sizeof(line->eofs));
        if ((termios->lflag & KTTY_ICANON) && input_count(line)) {
            set_bit(line->delimiters, line->read_head - 1, 1);
            line->canon_head = line->read_head;
        } else {
            line->canon_head = line->read_tail;
        }
        line->literal = 0;
    }
    if (!(termios->iflag & KTTY_IXON) && line->stopped) line->stopped = 0;
}

void kernel_tty_flush(KernelTtyLine *line, int input, int output) {
    if (input) {
        line->read_tail = line->canon_head = line->read_head;
        line->literal = 0;
    }
    if (output) line->output_tail = line->output_head;
}

void kernel_tty_stop(KernelTtyLine *line, int stop) { line->stopped = stop != 0; }
