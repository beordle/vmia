#ifndef VMIA_WINDOWS_TERMINAL_H
#define VMIA_WINDOWS_TERMINAL_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

// The exec client owns its console. Its worker inherits pipes, since console
// handles cannot be passed between independent consoles. Input is a sequence
// of size changes or byte strings. Output is a plain stream.
typedef struct {
    WORD size, cols, rows;
    unsigned char data[1024];
} WindowsTerminalInput;

typedef struct {
    HANDLE input, output, reader, writer;
    HANDLE input_thread, output_thread, resize_thread;
    CRITICAL_SECTION send;
    volatile LONG stop;
    COORD initial;
} WindowsTerminal;

DWORD windows_terminal_start(WindowsTerminal *term, HANDLE streams[3]);
void windows_terminal_finish(WindowsTerminal *term);
void windows_terminal_join(HANDLE thread);
int windows_terminal_read(HANDLE input, WindowsTerminalInput *frame, volatile LONG *stop);

#endif
