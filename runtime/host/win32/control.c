// A Windows worker's control channel (control.h).

#include "control.h"
#include "audio_devices.h"
#include "../../core/errno_map.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

enum {
    CONTROL_DATA = 'd',
    CONTROL_DONE = 'k',
    CONTROL_FAILED = 'e',
    PIPE_BYTES = 64 * 1024,
    LINE_BYTES = 256,
    FRAME_HEADER = 5,
};

static int pipe_path(const wchar_t *name, wchar_t *out, size_t capacity) {
    int length = _snwprintf(out, capacity, L"\\\\.\\pipe\\%ls", name);
    return length > 0 && (size_t)length < capacity && !wcschr(name, L'\\');
}

HANDLE windows_control_create(const wchar_t *name, DWORD *error) {
    wchar_t path[256];
    if (!pipe_path(name, path, sizeof(path) / sizeof(*path))) {
        *error = ERROR_INVALID_NAME;
        return NULL;
    }
    SECURITY_ATTRIBUTES inherit = {.nLength = sizeof(inherit), .bInheritHandle = TRUE};
    HANDLE pipe = CreateNamedPipeW(path, PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                   PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1,
                                   PIPE_BYTES, PIPE_BYTES, 0, &inherit);
    if (pipe == INVALID_HANDLE_VALUE) {
        *error = GetLastError();
        return NULL;
    }
    return pipe;
}

static int write_all(HANDLE handle, const void *data, size_t size) {
    for (size_t done = 0; done < size;) {
        DWORD count = 0, part = size - done > 1u << 20 ? 1u << 20 : (DWORD)(size - done);
        if (!WriteFile(handle, (const char *)data + done, part, &count, NULL) || !count) return -1;
        done += count;
    }
    return 0;
}

static int read_all(HANDLE handle, void *data, size_t size) {
    for (size_t done = 0; done < size;) {
        DWORD count = 0, part = size - done > 1u << 20 ? 1u << 20 : (DWORD)(size - done);
        if (!ReadFile(handle, (char *)data + done, part, &count, NULL) || !count) return -1;
        done += count;
    }
    return 0;
}

static int send_frame(HANDLE pipe, unsigned char kind, const void *data, size_t size) {
    if (size > UINT32_MAX) return -1;
    unsigned char header[FRAME_HEADER] = {kind, (unsigned char)size, (unsigned char)(size >> 8),
                                          (unsigned char)(size >> 16), (unsigned char)(size >> 24)};
    return write_all(pipe, header, sizeof(header)) || write_all(pipe, data, size) ? -1 : 0;
}

// ---- The worker's side ----------------------------------------------------------------------------

typedef struct {
    HANDLE pipe;
    const WindowsControlHost *host;
} Channel;

// SnapshotWriter.emit: a piece of the snapshot. A client that went away fails the snapshot.
static int emit_data(void *context, const void *data, size_t size) {
    return send_frame(*(HANDLE *)context, CONTROL_DATA, data, size) ? -LINUX_EIO : 0;
}

// The client's command line, without its newline: 0, or -1 when the client went away first.
static int read_line(HANDLE pipe, char *line, size_t capacity) {
    size_t used = 0;
    for (;;) {
        char c;
        DWORD count = 0;
        if (!ReadFile(pipe, &c, 1, &count, NULL) || !count) return -1;
        if (c == '\n') break;
        if (used + 1 < capacity) line[used++] = c;
    }
    if (used && line[used - 1] == '\r') --used;
    line[used] = 0;
    return 0;
}

static const char select_output[] = "audio-select-output ";
static const char select_input[] = "audio-select-input ";

static void serve_device_result(Channel *channel, const char *device, int error) {
    char message[80];
    if (error) snprintf(message, sizeof(message), "cannot change %s (errno %d)", device, -error);
    int sent = error ? send_frame(channel->pipe, CONTROL_FAILED, message, strlen(message))
                     : send_frame(channel->pipe, CONTROL_DONE, NULL, 0);
    if (!sent) FlushFileBuffers(channel->pipe);
}

static bool serve_device(Channel *channel, const char *line) {
    if (!strncmp(line, select_output, sizeof(select_output) - 1)) {
        serve_device_result(channel, "output device", channel->host->select_audio(false, line + sizeof(select_output) - 1));
    } else if (!strncmp(line, select_input, sizeof(select_input) - 1)) {
        serve_device_result(channel, "input device", channel->host->select_audio(true, line + sizeof(select_input) - 1));
    } else {
        const char *device, *action;
        int (*change)(bool);
        if (!strncmp(line, "camera-", 7)) {
            device = "virtual camera";
            action = line + 7;
            change = channel->host->camera;
        } else if (!strncmp(line, "audio-", 6)) {
            device = "host audio";
            action = line + 6;
            change = channel->host->audio;
        } else {
            return false;
        }
        bool attach = !strcmp(action, "attach");
        if (!attach && strcmp(action, "detach")) return false;
        serve_device_result(channel, device, change(attach));
    }
    return true;
}

static void serve(Channel *channel, const char *line) {
    HANDLE pipe = channel->pipe;
    if (serve_device(channel, line)) return;
    int then_exit = !strcmp(line, "snapshot-exit");
    if (!then_exit && strcmp(line, "snapshot")) {
        char message[LINE_BYTES + 64];
        snprintf(message, sizeof(message), "unknown control command: %s", line);
        send_frame(pipe, CONTROL_FAILED, message, strlen(message));
        return;
    }
    char message[256] = "";
    int error = channel->host->take(emit_data, &pipe, message, sizeof(message));
    int sent = error ? send_frame(pipe, CONTROL_FAILED, message, strlen(message))
                     : send_frame(pipe, CONTROL_DONE, NULL, 0);
    // The process ends only once the client has the whole snapshot.
    if (!sent) FlushFileBuffers(pipe);
    channel->host->resume(then_exit && !error && !sent);
}

static DWORD WINAPI control_main(void *argument) {
    Channel *channel = argument;
    for (;;) {
        if (!ConnectNamedPipe(channel->pipe, NULL) && GetLastError() != ERROR_PIPE_CONNECTED) {
            Sleep(10); // a client that left before it was taken: wait for the next
            continue;
        }
        char line[LINE_BYTES];
        if (!read_line(channel->pipe, line, sizeof(line))) serve(channel, line);
        DisconnectNamedPipe(channel->pipe);
    }
}

int windows_control_start(HANDLE pipe, const WindowsControlHost *host) {
    Channel *channel = malloc(sizeof(*channel));
    if (!channel) return -1;
    *channel = (Channel){pipe, host};
    HANDLE thread = CreateThread(NULL, 256 * 1024, control_main, channel, 0, NULL);
    if (!thread) {
        free(channel);
        return -1;
    }
    CloseHandle(thread);
    return 0;
}

// ---- The client's side ----------------------------------------------------------------------------

static int client_failed(const char *what, DWORD error) {
    fprintf(stderr, "elfrun control: %s (0x%lx)\n", what, error);
    return 125;
}

static HANDLE connect_pipe(const wchar_t *path) {
    for (int attempt = 0; attempt < 100; ++attempt) {
        HANDLE pipe = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (pipe != INVALID_HANDLE_VALUE || GetLastError() != ERROR_PIPE_BUSY) return pipe;
        WaitNamedPipeW(path, 100); // another client is being answered
    }
    return INVALID_HANDLE_VALUE;
}

static int send_command(const wchar_t *name, const char *line, const wchar_t *file) {
    wchar_t path[256], partial[MAX_PATH + 16];
    if (!pipe_path(name, path, sizeof(path) / sizeof(*path))) return client_failed("invalid pipe name", ERROR_INVALID_NAME);
    if (file) {
        int length = _snwprintf(partial, sizeof(partial) / sizeof(*partial), L"%ls.partial", file);
        if (length < 0 || (size_t)length >= sizeof(partial) / sizeof(*partial))
            return client_failed("the snapshot's path is too long", ERROR_BUFFER_OVERFLOW);
    }
    HANDLE pipe = connect_pipe(path);
    if (pipe == INVALID_HANDLE_VALUE) return client_failed("cannot reach the worker", GetLastError());
    if (write_all(pipe, line, strlen(line))) {
        DWORD error = GetLastError();
        CloseHandle(pipe);
        return client_failed("cannot send the command", error);
    }
    HANDLE out = file ? CreateFileW(partial, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL) : NULL;
    if (file && out == INVALID_HANDLE_VALUE) {
        DWORD error = GetLastError();
        CloseHandle(pipe);
        return client_failed("cannot create the snapshot", error);
    }
    unsigned char *buffer = NULL;
    int status = 125;
    for (;;) {
        unsigned char header[FRAME_HEADER];
        if (read_all(pipe, header, sizeof(header))) {
            client_failed("the worker went away", GetLastError());
            break;
        }
        uint32_t size = (uint32_t)header[1] | (uint32_t)header[2] << 8 | (uint32_t)header[3] << 16 |
                        (uint32_t)header[4] << 24;
        if ((!file && (header[0] == CONTROL_DATA || size > LINE_BYTES)) ||
            (header[0] == CONTROL_DONE && size)) {
            client_failed("the worker's reply is damaged", ERROR_INVALID_DATA);
            break;
        }
        unsigned char *grown = realloc(buffer, (size_t)size + 1);
        if (!grown || read_all(pipe, grown, size)) {
            buffer = grown ? grown : buffer;
            client_failed("the worker's reply is cut short", grown ? GetLastError() : ERROR_NOT_ENOUGH_MEMORY);
            break;
        }
        buffer = grown;
        if (header[0] == CONTROL_DATA) {
            if (write_all(out, buffer, size)) {
                client_failed("cannot write the snapshot", GetLastError());
                break;
            }
            continue;
        }
        if (header[0] == CONTROL_FAILED) {
            buffer[size] = 0;
            fprintf(stderr, file ? "elfrun: no snapshot: %s\n" : "elfrun control: %s\n", buffer);
            status = 1;
        } else if (header[0] == CONTROL_DONE) {
            status = !file || FlushFileBuffers(out) ? 0 : client_failed("cannot write the snapshot", GetLastError());
        } else {
            client_failed("the worker's reply is damaged", ERROR_INVALID_DATA);
        }
        break;
    }
    free(buffer);
    CloseHandle(pipe);
    if (!file) return status;
    CloseHandle(out);
    if (!status && !MoveFileExW(partial, file, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        status = client_failed("cannot rename the snapshot", GetLastError());
    if (status) DeleteFileW(partial);
    return status;
}

int windows_control_command(const wchar_t *name, const wchar_t *command, const wchar_t *file) {
    const char *line;
    if (file && !wcscmp(command, L"snapshot")) line = "snapshot\n";
    else if (file && !wcscmp(command, L"snapshot-exit")) line = "snapshot-exit\n";
    else if (!file && !wcscmp(command, L"camera-attach")) line = "camera-attach\n";
    else if (!file && !wcscmp(command, L"camera-detach")) line = "camera-detach\n";
    else if (!file && !wcscmp(command, L"audio-attach")) line = "audio-attach\n";
    else if (!file && !wcscmp(command, L"audio-detach")) line = "audio-detach\n";
    else return client_failed("expected a snapshot, camera or audio command", ERROR_INVALID_PARAMETER);
    return send_command(name, line, file);
}

int windows_control_select_audio(const wchar_t *name, const wchar_t *direction, const wchar_t *id) {
    const char *prefix;
    if (!wcscmp(direction, L"input")) prefix = select_input;
    else if (!wcscmp(direction, L"output")) prefix = select_output;
    else return client_failed("expected audio direction input or output", ERROR_INVALID_PARAMETER);
    char endpoint[WINDOWS_AUDIO_DEVICE_ID], line[LINE_BYTES];
    if (!*id || wcschr(id, L'\r') || wcschr(id, L'\n') ||
        !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, id, -1, endpoint, sizeof(endpoint), NULL, NULL))
        return client_failed("invalid audio device ID", ERROR_INVALID_PARAMETER);
    int length = snprintf(line, sizeof(line), "%s%s\n", prefix, endpoint);
    if (length < 0 || (size_t)length >= sizeof(line))
        return client_failed("audio device ID is too long", ERROR_BUFFER_OVERFLOW);
    return send_command(name, line, NULL);
}
