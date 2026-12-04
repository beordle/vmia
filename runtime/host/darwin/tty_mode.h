#ifndef ELF_RUNTIME_TTY_MODE_H
#define ELF_RUNTIME_TTY_MODE_H

#include <stdint.h>
#include <termios.h>

typedef struct {
    uint32_t input, output, control, local;
    uint8_t line, characters[19];
} LinuxTermios;

int darwin_tty_get_mode(int fd, LinuxTermios *mode);
int darwin_tty_set_mode(int fd, const LinuxTermios *mode, int action);

#endif
