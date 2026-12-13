#include "terminal.h"

#include <stddef.h>

#define HEADER_BYTES offsetof(WindowsTerminalInput, data)

void windows_terminal_join(HANDLE thread) {
    if (!thread) return;
    // The caller set stop. Retry if cancellation raced entry to synchronous I/O.
    do {
        CancelSynchronousIo(thread);
    } while (WaitForSingleObject(thread, 10) == WAIT_TIMEOUT);
    CloseHandle(thread);
}

static int read_exact(HANDLE pipe, void *data, DWORD bytes, volatile LONG *stop) {
    unsigned char *out = data;
    while (bytes) {
        DWORD count;
        if (InterlockedCompareExchange(stop, 0, 0) || !ReadFile(pipe, out, bytes, &count, NULL) || !count) return 0;
        bytes -= count;
        out += count;
    }
    return 1;
}

int windows_terminal_read(HANDLE input, WindowsTerminalInput *frame, volatile LONG *stop) {
    if (!read_exact(input, frame, HEADER_BYTES, stop)) return 0;
    if (!frame->size) return frame->cols && frame->rows;
    return frame->size <= sizeof(frame->data) && read_exact(input, frame->data, frame->size, stop);
}

static int send_frame(WindowsTerminal *t, const WindowsTerminalInput *frame) {
    DWORD written, count = HEADER_BYTES + frame->size;
    EnterCriticalSection(&t->send);
    int ok = !InterlockedCompareExchange(&t->stop, 0, 0) &&
             WriteFile(t->writer, frame, count, &written, NULL) && written == count;
    LeaveCriticalSection(&t->send);
    return ok;
}

static DWORD WINAPI forward_input(void *arg) {
    WindowsTerminal *t = arg;
    WindowsTerminalInput frame = {0};
    DWORD n;
    while (!InterlockedCompareExchange(&t->stop, 0, 0) &&
           ReadFile(t->input, frame.data, sizeof(frame.data), &n, NULL) && n) {
        frame.size = (WORD)n;
        if (!send_frame(t, &frame)) break;
    }
    return 0;
}

static DWORD WINAPI forward_size(void *arg) {
    WindowsTerminal *t = arg;
    CONSOLE_SCREEN_BUFFER_INFO info;
    COORD last = t->initial;
    while (!InterlockedCompareExchange(&t->stop, 0, 0) && GetConsoleScreenBufferInfo(t->output, &info)) {
        COORD now = {info.srWindow.Right - info.srWindow.Left + 1, info.srWindow.Bottom - info.srWindow.Top + 1};
        if (last.X != now.X || last.Y != now.Y) {
            WindowsTerminalInput change = {.cols = (WORD)now.X, .rows = (WORD)now.Y};
            if (!send_frame(t, &change)) break;
            last = now;
        }
        Sleep(48);
    }
    return 0;
}

static DWORD WINAPI forward_output(void *arg) {
    WindowsTerminal *t = arg;
    unsigned char data[4096];
    DWORD n;
    while (!InterlockedCompareExchange(&t->stop, 0, 0) && ReadFile(t->reader, data, sizeof(data), &n, NULL) && n) {
        for (DWORD at = 0; at < n;) {
            DWORD written;
            if (InterlockedCompareExchange(&t->stop, 0, 0) ||
                !WriteFile(t->output, data + at, n - at, &written, NULL) || !written) return 0;
            at += written;
        }
    }
    return 0;
}

DWORD windows_terminal_start(WindowsTerminal *t, HANDLE streams[3]) {
    t->input = streams[0];
    t->output = streams[1];
    InitializeCriticalSection(&t->send);
    HANDLE in = NULL, out = NULL;
    CONSOLE_SCREEN_BUFFER_INFO info;
    if (GetConsoleScreenBufferInfo(t->output, &info)) {
        t->initial.X = info.srWindow.Right - info.srWindow.Left + 1;
        t->initial.Y = info.srWindow.Bottom - info.srWindow.Top + 1;
    }
    if (!CreatePipe(&in, &t->writer, NULL, 0) || !CreatePipe(&t->reader, &out, NULL, 0) ||
        !(t->output_thread = CreateThread(NULL, 0, forward_output, t, 0, NULL)) ||
        !(t->input_thread = CreateThread(NULL, 0, forward_input, t, 0, NULL)) ||
        (t->initial.X && !(t->resize_thread = CreateThread(NULL, 0, forward_size, t, 0, NULL)))) {
        DWORD error = GetLastError();
        if (in) CloseHandle(in);
        if (out) CloseHandle(out);
        windows_terminal_finish(t);
        return error;
    }
    streams[0] = in;
    streams[1] = out;
    DWORD mode;
    if (GetConsoleMode(streams[2], &mode)) streams[2] = out;
    return 0;
}

void windows_terminal_finish(WindowsTerminal *t) {
    if (t->output_thread) WaitForSingleObject(t->output_thread, 1000);
    InterlockedExchange(&t->stop, 1);
    // Either sender can be waiting for the other to finish writing a frame.
    // Cancel both before joining either one, including races entering WriteFile.
    if (t->resize_thread) {
        HANDLE senders[] = {t->input_thread, t->resize_thread};
        do {
            CancelSynchronousIo(t->input_thread);
            CancelSynchronousIo(t->resize_thread);
        } while (WaitForMultipleObjects(2, senders, TRUE, 10) == WAIT_TIMEOUT);
        CloseHandle(t->input_thread);
        CloseHandle(t->resize_thread);
    } else {
        windows_terminal_join(t->input_thread);
    }
    windows_terminal_join(t->output_thread);
    if (t->writer) CloseHandle(t->writer);
    if (t->reader) CloseHandle(t->reader);
    DeleteCriticalSection(&t->send);
}
