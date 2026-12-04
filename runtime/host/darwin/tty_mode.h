#ifndef ELF_RUNTIME_TTY_MODE_H
#define ELF_RUNTIME_TTY_MODE_H

#include "core/fd/serial.h"
#include <termios.h>

int darwin_tty_get_mode(int fd, LinuxTermios *mode);
int darwin_tty_set_mode(int fd, const LinuxTermios *mode, int action);

#endif
