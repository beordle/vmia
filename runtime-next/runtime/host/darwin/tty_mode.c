#include "tty_mode.h"

#include <errno.h>
#include <stddef.h>
#include <termios.h>

_Static_assert(sizeof(LinuxTermios) == 36, "Linux termios layout");

typedef struct { uint32_t guest; tcflag_t native; } TTYFlag;

static const TTYFlag input[] = {
    {0x0001, IGNBRK}, {0x0002, BRKINT}, {0x0004, IGNPAR}, {0x0008, PARMRK},
    {0x0010, INPCK}, {0x0020, ISTRIP}, {0x0040, INLCR}, {0x0080, IGNCR},
    {0x0100, ICRNL}, {0x0400, IXON}, {0x0800, IXANY}, {0x1000, IXOFF},
    {0x2000, IMAXBEL}, {0x4000, IUTF8}, {0, 0},
};
static const TTYFlag output[] = {
    {0x0001, OPOST}, {0x0004, ONLCR}, {0x0008, OCRNL}, {0x0010, ONOCR},
    {0x0020, ONLRET}, {0x0040, OFILL}, {0x0080, OFDEL}, {0, 0},
};
static const TTYFlag control[] = {
    {0x0040, CSTOPB}, {0x0080, CREAD}, {0x0100, PARENB}, {0x0200, PARODD},
    {0x0400, HUPCL}, {0x0800, CLOCAL}, {0x80000000, CRTSCTS}, {0, 0},
};
static const TTYFlag local[] = {
    {0x00001, ISIG}, {0x00002, ICANON}, {0x00008, ECHO}, {0x00010, ECHOE},
    {0x00020, ECHOK}, {0x00040, ECHONL}, {0x00080, NOFLSH}, {0x00100, TOSTOP},
    {0x00200, ECHOCTL}, {0x00400, ECHOPRT}, {0x00800, ECHOKE}, {0x01000, FLUSHO},
    {0x04000, PENDIN}, {0x08000, IEXTEN}, {0x10000, EXTPROC}, {0, 0},
};
static const int characters[19] = {
    VINTR, VQUIT, VERASE, VKILL, VEOF, VTIME, VMIN, -1, VSTART, VSTOP,
    VSUSP, VEOL, VREPRINT, VDISCARD, VWERASE, VLNEXT, VEOL2, -1, -1,
};
static const tcflag_t widths[] = {CS5, CS6, CS7, CS8};
static const speed_t speeds[] = {
    0, 50, 75, 110, 134, 150, 200, 300, 600, 1200, 1800, 2400, 4800, 9600, 19200, 38400,
    0, 57600, 115200, 230400, 460800, 500000, 576000, 921600, 1000000,
    1152000, 1500000, 2000000, 2500000, 3000000, 3500000, 4000000,
};

static uint32_t export_flags(const TTYFlag *map, tcflag_t native) {
    uint32_t result = 0;
    for (; map->guest; ++map)
        if ((native & map->native) == map->native) result |= map->guest;
    return result;
}

static tcflag_t import_flags(const TTYFlag *map, uint32_t guest, tcflag_t native) {
    for (; map->guest; ++map) {
        native &= ~map->native;
        if (guest & map->guest) native |= map->native;
    }
    return native;
}

static uint32_t export_speed(speed_t speed) {
    for (size_t index = 0; index < sizeof(speeds) / sizeof(speeds[0]); ++index)
        if (speeds[index] == speed) return index < 16 ? (uint32_t)index : 0x1000 | ((uint32_t)index - 16);
    return 15; // Unrepresented native baud rates use the conventional B38400 code.
}

static speed_t import_speed(uint32_t code) {
    return speeds[(code & 0x1000 ? 16 : 0) + (code & 15)];
}

int darwin_tty_get_mode(int fd, LinuxTermios *mode) {
    struct termios native;
    if (tcgetattr(fd, &native)) return errno;
    uint32_t size = 0;
    while (size < 3 && (native.c_cflag & CSIZE) != widths[size]) ++size;
    speed_t out_speed = cfgetospeed(&native);
    speed_t in_speed = cfgetispeed(&native);
    *mode = (LinuxTermios){
        .input = export_flags(input, native.c_iflag), .output = export_flags(output, native.c_oflag),
        .control = export_flags(control, native.c_cflag) | (size << 4) | export_speed(out_speed),
        .local = export_flags(local, native.c_lflag),
    };
    if (in_speed && in_speed != out_speed) mode->control |= export_speed(in_speed) << 16;
    for (size_t index = 0; index < sizeof(mode->characters); ++index) {
        if (characters[index] < 0) continue;
        cc_t value = native.c_cc[characters[index]];
        mode->characters[index] = value == _POSIX_VDISABLE && index != 5 && index != 6 ? 0 : value;
    }
    return 0;
}

int darwin_tty_set_mode(int fd, const LinuxTermios *mode, int action) {
    if (mode->line) return EINVAL;
    struct termios native;
    if (tcgetattr(fd, &native)) return errno;
    native.c_iflag = import_flags(input, mode->input, native.c_iflag);
    native.c_oflag = import_flags(output, mode->output, native.c_oflag);
    native.c_cflag = import_flags(control, mode->control, native.c_cflag);
    native.c_cflag = (native.c_cflag & ~CSIZE) | widths[(mode->control >> 4) & 3];
    native.c_lflag = import_flags(local, mode->local, native.c_lflag);
    for (size_t index = 0; index < sizeof(mode->characters); ++index) {
        if (characters[index] < 0) continue;
        uint8_t value = mode->characters[index];
        native.c_cc[characters[index]] = !value && index != 5 && index != 6 ? _POSIX_VDISABLE : value;
    }
    speed_t out_speed = import_speed(mode->control);
    speed_t in_speed = import_speed(mode->control >> 16);
    if (cfsetospeed(&native, out_speed) || cfsetispeed(&native, in_speed ? in_speed : out_speed) ||
        tcsetattr(fd, action, &native)) return errno;
    return 0;
}
