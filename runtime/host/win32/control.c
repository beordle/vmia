// The Windows transport of an instance's control channel (control.h).

#include "control.h"
#include "worker_options.h"
#include "../../core/errno_map.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

enum { PIPE_BYTES = 64 * 1024, PATH_CHARS = 1024 };

// STATE_DIR\run, or STATE_DIR\run\NAME, in UTF-16. 0 when it does not fit or has no UTF-16 form.
static int run_path(const char *state_dir, const char *name, wchar_t *out, size_t capacity) {
    wchar_t *directory = windows_wide_from_utf8(state_dir);
    wchar_t *leaf = name ? windows_wide_from_utf8(name) : NULL;
    int length = directory && (!name || leaf)
                     ? _snwprintf(out, capacity, name ? L"%ls\\run\\%ls" : L"%ls\\run", directory, leaf)
                     : -1;
    free(directory);
    free(leaf);
    return length > 0 && (size_t)length < capacity;
}

// The pipe of the instance `name` of `state_dir`: \\.\pipe\vmia-HASH-NAME, where HASH is of the
// state directory's full path, which Windows compares without regard to case.
static int pipe_path(const char *state_dir, const char *name, wchar_t *out, size_t capacity) {
    wchar_t *directory = windows_wide_from_utf8(state_dir), *leaf = windows_wide_from_utf8(name);
    wchar_t full[PATH_CHARS];
    DWORD count = directory ? GetFullPathNameW(directory, PATH_CHARS, full, NULL) : 0;
    int length = -1;
    if (count && count < PATH_CHARS && leaf && !wcspbrk(leaf, L"\\/:")) {
        CharLowerBuffW(full, count);
        uint64_t hash = 0xcbf29ce484222325ull; // FNV-1a
        for (DWORD i = 0; i < count; ++i) {
            hash = (hash ^ (full[i] & 0xff)) * 0x100000001b3ull;
            hash = (hash ^ (full[i] >> 8)) * 0x100000001b3ull;
        }
        length = _snwprintf(out, capacity, L"\\\\.\\pipe\\vmia-%016llx-%ls", (unsigned long long)hash, leaf);
    }
    free(directory);
    free(leaf);
    return length > 0 && (size_t)length < capacity;
}

static int make_directories(const char *state_dir) {
    wchar_t run[PATH_CHARS], *directory = windows_wide_from_utf8(state_dir);
    int ok = directory && run_path(state_dir, NULL, run, PATH_CHARS) &&
             (CreateDirectoryW(directory, NULL) || GetLastError() == ERROR_ALREADY_EXISTS) &&
             (CreateDirectoryW(run, NULL) || GetLastError() == ERROR_ALREADY_EXISTS);
    free(directory);
    return ok;
}

int windows_control_listen(const char *state_dir, const char *name, WindowsControlName *taken, char *message,
                           size_t capacity) {
    *taken = (WindowsControlName){INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE};
    wchar_t pipe[PATH_CHARS], record[PATH_CHARS];
    if (!pipe_path(state_dir, name, pipe, PATH_CHARS) || !run_path(state_dir, name, record, PATH_CHARS)) {
        snprintf(message, capacity, "cannot use the name %s in %s", name, state_dir);
        return -1;
    }
    if (!make_directories(state_dir)) {
        snprintf(message, capacity, "cannot make %s\\run (0x%lx)", state_dir, GetLastError());
        return -1;
    }
    SECURITY_ATTRIBUTES inherit = {.nLength = sizeof(inherit), .bInheritHandle = TRUE};
    taken->pipe = CreateNamedPipeW(pipe, PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                   PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1,
                                   PIPE_BYTES, PIPE_BYTES, 0, &inherit);
    if (taken->pipe == INVALID_HANDLE_VALUE) {
        DWORD error = GetLastError();
        if (error == ERROR_ACCESS_DENIED || error == ERROR_PIPE_BUSY)
            snprintf(message, capacity, "another running instance is named %s", name);
        else snprintf(message, capacity, "cannot make the control pipe of %s (0x%lx)", name, error);
        return -1;
    }
    // What a dead launcher left is replaced: nothing holds it open.
    taken->record = CreateFileW(record, GENERIC_WRITE | DELETE, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL,
                                CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, NULL);
    char pid[32];
    DWORD written, length = (DWORD)snprintf(pid, sizeof(pid), "%lu\n", GetCurrentProcessId());
    if (taken->record == INVALID_HANDLE_VALUE || !WriteFile(taken->record, pid, length, &written, NULL)) {
        snprintf(message, capacity, "cannot record the instance %s in %s\\run (0x%lx)", name, state_dir, GetLastError());
        windows_control_release(taken);
        return -1;
    }
    return 0;
}

void windows_control_release(WindowsControlName *taken) {
    if (taken->pipe != INVALID_HANDLE_VALUE) CloseHandle(taken->pipe);
    if (taken->record != INVALID_HANDLE_VALUE) CloseHandle(taken->record);
    *taken = (WindowsControlName){INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE};
}

// ---- The stream ------------------------------------------------------------------------------------

static int stream_write(void *stream, const void *data, size_t size) {
    HANDLE handle = *(HANDLE *)stream;
    for (size_t done = 0; done < size;) {
        DWORD count = 0, part = size - done > 1u << 20 ? 1u << 20 : (DWORD)(size - done);
        if (!WriteFile(handle, (const char *)data + done, part, &count, NULL) || !count) return -LINUX_EPIPE;
        done += count;
    }
    return 0;
}

static int stream_read(void *stream, void *data, size_t size) {
    HANDLE handle = *(HANDLE *)stream;
    for (size_t done = 0; done < size;) {
        DWORD count = 0, part = size - done > 1u << 20 ? 1u << 20 : (DWORD)(size - done);
        if (!ReadFile(handle, (char *)data + done, part, &count, NULL) || !count) return -LINUX_EPIPE;
        done += count;
    }
    return 0;
}

// ---- The worker's side ----------------------------------------------------------------------------

typedef struct {
    HANDLE pipe;
    const ControlHost *host;
} Channel;

static DWORD WINAPI control_main(void *argument) {
    Channel *channel = argument;
    ControlStream stream = {stream_read, stream_write, &channel->pipe};
    for (;;) {
        if (!ConnectNamedPipe(channel->pipe, NULL) && GetLastError() != ERROR_PIPE_CONNECTED) {
            Sleep(10); // a client that left before it was taken: wait for the next
            continue;
        }
        kernel_control_serve(&stream, channel->host);
        FlushFileBuffers(channel->pipe);
        DisconnectNamedPipe(channel->pipe);
    }
}

int windows_control_start(HANDLE pipe, const ControlHost *host) {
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

void windows_control_flush(HANDLE pipe) { FlushFileBuffers(pipe); }

// ---- The client's side ----------------------------------------------------------------------------

int windows_control_list(const char *state_dir, void (*each)(void *context, const InstanceListed *listed),
                         void *context) {
    wchar_t pattern[PATH_CHARS], run[PATH_CHARS];
    if (!run_path(state_dir, NULL, run, PATH_CHARS) || _snwprintf(pattern, PATH_CHARS, L"%ls\\*", run) >= PATH_CHARS)
        return CONTROL_BROKEN;
    WIN32_FIND_DATAW found;
    HANDLE search = FindFirstFileW(pattern, &found);
    if (search == INVALID_HANDLE_VALUE) {
        DWORD error = GetLastError(); // no directory yet is no instance
        return error == ERROR_PATH_NOT_FOUND || error == ERROR_FILE_NOT_FOUND ? CONTROL_OK : CONTROL_BROKEN;
    }
    do {
        if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        char *name = windows_utf8_from_wide(found.cFileName);
        wchar_t record[PATH_CHARS], pipe[PATH_CHARS];
        // A record whose pipe is gone is of a launcher that Windows has not cleaned up after yet.
        if (name && run_path(state_dir, name, record, PATH_CHARS) && pipe_path(state_dir, name, pipe, PATH_CHARS) &&
            (WaitNamedPipeW(pipe, 1) || GetLastError() != ERROR_FILE_NOT_FOUND)) {
            HANDLE file = CreateFileW(record, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                      OPEN_EXISTING, 0, NULL);
            char text[32] = "";
            DWORD count = 0;
            if (file != INVALID_HANDLE_VALUE) {
                if (!ReadFile(file, text, sizeof(text) - 1, &count, NULL)) count = 0;
                CloseHandle(file);
            }
            text[count] = 0;
            each(context, &(InstanceListed){name, strtol(text, NULL, 10)});
        }
        free(name);
    } while (FindNextFileW(search, &found));
    FindClose(search);
    return CONTROL_OK;
}

// Where a client writes a snapshot: a sibling of the file, which takes its name once it is whole.
typedef struct {
    HANDLE file;
    wchar_t path[PATH_CHARS], partial[PATH_CHARS];
} FileSink;

static int sink_write(void *sink, const void *data, size_t size) {
    return stream_write(&((FileSink *)sink)->file, data, size) ? -LINUX_EIO : 0;
}

static int sink_publish(void *context) {
    FileSink *sink = context;
    int flushed = FlushFileBuffers(sink->file);
    CloseHandle(sink->file);
    sink->file = INVALID_HANDLE_VALUE;
    if (!flushed || !MoveFileExW(sink->partial, sink->path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return -LINUX_EIO;
    sink->partial[0] = 0;
    return 0;
}

static HANDLE connect_pipe(const wchar_t *path) {
    for (int attempt = 0; attempt < 100; ++attempt) {
        HANDLE pipe = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (pipe != INVALID_HANDLE_VALUE || GetLastError() != ERROR_PIPE_BUSY) return pipe;
        WaitNamedPipeW(path, 100); // another client is being answered
    }
    return INVALID_HANDLE_VALUE;
}

int windows_control_request(const char *state_dir, const char *name, const char *command, const char *file,
                            char *message, size_t capacity) {
    wchar_t path[PATH_CHARS];
    HANDLE pipe = pipe_path(state_dir, name, path, PATH_CHARS) ? connect_pipe(path) : INVALID_HANDLE_VALUE;
    if (pipe == INVALID_HANDLE_VALUE) {
        DWORD error = GetLastError();
        int gone = error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
        if (gone) snprintf(message, capacity, "no running instance is named %s", name);
        else snprintf(message, capacity, "cannot reach the instance %s (0x%lx)", name, error);
        return gone ? CONTROL_REJECTED : CONTROL_BROKEN;
    }
    FileSink sink = {.file = INVALID_HANDLE_VALUE};
    if (file) {
        wchar_t *wide = windows_wide_from_utf8(file);
        if (wide && _snwprintf(sink.path, PATH_CHARS, L"%ls", wide) < PATH_CHARS &&
            _snwprintf(sink.partial, PATH_CHARS, L"%ls.partial", wide) < PATH_CHARS)
            sink.file = CreateFileW(sink.partial, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        free(wide);
        if (sink.file == INVALID_HANDLE_VALUE) {
            snprintf(message, capacity, "cannot create %s.partial (0x%lx)", file, GetLastError());
            CloseHandle(pipe);
            return CONTROL_BROKEN;
        }
    }
    ControlStream stream = {stream_read, stream_write, &pipe};
    ControlSink control_sink = {sink_write, sink_publish, &sink};
    int result = kernel_control_request(&stream, command, file ? &control_sink : NULL, message, capacity);
    if (sink.file != INVALID_HANDLE_VALUE) CloseHandle(sink.file);
    if (file && sink.partial[0]) DeleteFileW(sink.partial);
    CloseHandle(pipe);
    return result;
}
