// The Windows transport of an instance's control channel (control.h).

#include "control.h"
#include "worker_options.h"
#include "host/win32/errno_map.h"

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

_Static_assert(sizeof(((WindowsControlName *)0)->path) == PATH_CHARS * sizeof(wchar_t), "the pipe's name fits");

// A server end of the pipe: one client connects to each.
static HANDLE server_end(const wchar_t *path, DWORD first) {
    return CreateNamedPipeW(path, PIPE_ACCESS_DUPLEX | first,
                            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                            PIPE_UNLIMITED_INSTANCES, PIPE_BYTES, PIPE_BYTES, 0, NULL);
}

int windows_control_listen(const char *state_dir, const char *name, WindowsControlName *taken, char *message,
                           size_t capacity) {
    *taken = (WindowsControlName){.pipe = INVALID_HANDLE_VALUE, .record = INVALID_HANDLE_VALUE};
    wchar_t pipe[PATH_CHARS], record[PATH_CHARS];
    if (!pipe_path(state_dir, name, pipe, PATH_CHARS) || !run_path(state_dir, name, record, PATH_CHARS)) {
        snprintf(message, capacity, "cannot use the name %s in %s", name, state_dir);
        return -1;
    }
    if (!make_directories(state_dir)) {
        snprintf(message, capacity, "cannot make %s\\run (0x%lx)", state_dir, GetLastError());
        return -1;
    }
    // The record takes the name: the launcher that has it holds it open and lets no other write
    // it. What a dead launcher left is replaced: nothing holds it open.
    taken->record = CreateFileW(record, GENERIC_WRITE | DELETE, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL,
                                CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, NULL);
    char pid[32];
    DWORD written, length = (DWORD)snprintf(pid, sizeof(pid), "%lu\n", GetCurrentProcessId());
    if (taken->record == INVALID_HANDLE_VALUE || !WriteFile(taken->record, pid, length, &written, NULL)) {
        DWORD error = GetLastError();
        if (taken->record == INVALID_HANDLE_VALUE && error == ERROR_SHARING_VIOLATION)
            snprintf(message, capacity, "another running instance is named %s", name);
        else snprintf(message, capacity, "cannot record the instance %s in %s\\run (0x%lx)", name, state_dir, error);
        windows_control_release(taken);
        return -1;
    }
    // The pipe is made anew as well: a server end of the name that is already there is not this
    // instance's (one whose record was deleted under it, for one).
    memcpy(taken->path, pipe, sizeof(pipe));
    taken->pipe = server_end(pipe, FILE_FLAG_FIRST_PIPE_INSTANCE);
    if (taken->pipe == INVALID_HANDLE_VALUE) {
        DWORD error = GetLastError();
        if (error == ERROR_ACCESS_DENIED || error == ERROR_PIPE_BUSY)
            snprintf(message, capacity, "another running instance is named %s", name);
        else snprintf(message, capacity, "cannot make the control pipe of %s (0x%lx)", name, error);
        windows_control_release(taken);
        return -1;
    }
    return 0;
}

void windows_control_release(WindowsControlName *taken) {
    if (taken->pipe != INVALID_HANDLE_VALUE) CloseHandle(taken->pipe);
    if (taken->record != INVALID_HANDLE_VALUE) CloseHandle(taken->record);
    *taken = (WindowsControlName){.pipe = INVALID_HANDLE_VALUE, .record = INVALID_HANDLE_VALUE};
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

// ---- The launcher's side --------------------------------------------------------------------------

// What the launcher hands the worker for one client: the worker's handle of the client's
// connection, and the command line the launcher took off it.
typedef struct {
    uint64_t connection;
    char line[CONTROL_LINE_BYTES];
} Handed;

// Clients answered at once. One that connects and says nothing keeps its place and no more: the
// next is answered on another thread, and `stop` among them.
enum { CLIENTS_AT_ONCE = 8 };

static struct {
    WindowsControlName *name;
    HANDLE worker, give;
    void (*stop)(void);
    HANDLE places;         // a semaphore: the clients that may still be taken
    CRITICAL_SECTION hand; // one record goes down `give` at a time
} server;

int windows_control_hand_pipe(HANDLE *take, HANDLE *give) {
    SECURITY_ATTRIBUTES inherit = {.nLength = sizeof(inherit), .bInheritHandle = TRUE};
    if (!CreatePipe(take, give, &inherit, 2 * sizeof(Handed))) return -1;
    SetHandleInformation(*give, HANDLE_FLAG_INHERIT, 0);
    return 0;
}

// One client: its command line, then `stop` here or the connection to the worker.
static DWORD WINAPI client_main(void *argument) {
    HANDLE pipe = argument;
    ControlStream stream = {stream_read, stream_write, &pipe};
    Handed handed;
    if (!kernel_control_read_command(&stream, handed.line)) {
        if (kernel_control_is_stop(handed.line)) {
            kernel_control_answer(&stream, 0, NULL);
            FlushFileBuffers(pipe); // the client has its answer before the instance is gone
            server.stop();
        } else {
            // The worker's handle is its own to close. If the worker is gone, so is the instance.
            HANDLE theirs = NULL;
            DWORD count = 0;
            int given = DuplicateHandle(GetCurrentProcess(), pipe, server.worker, &theirs, 0, FALSE, DUPLICATE_SAME_ACCESS);
            if (given) {
                handed.connection = (uint64_t)(uintptr_t)theirs;
                EnterCriticalSection(&server.hand);
                given = WriteFile(server.give, &handed, sizeof(handed), &count, NULL) && count == sizeof(handed);
                LeaveCriticalSection(&server.hand);
            }
            if (!given) {
                kernel_control_answer(&stream, -LINUX_ESRCH, "the instance is ending");
                FlushFileBuffers(pipe);
            }
        }
    }
    CloseHandle(pipe);
    ReleaseSemaphore(server.places, 1, NULL);
    return 0;
}

static DWORD WINAPI accept_main(void *argument) {
    (void)argument;
    for (;;) {
        WaitForSingleObject(server.places, INFINITE);
        HANDLE pipe = server.name->pipe;
        // A client that connected before this is as good as one that connects now.
        int connected = ConnectNamedPipe(pipe, NULL) || GetLastError() == ERROR_PIPE_CONNECTED;
        // The next client's end exists before this one's can close, so the name never lapses.
        HANDLE next;
        while ((next = server_end(server.name->path, 0)) == INVALID_HANDLE_VALUE) Sleep(50);
        server.name->pipe = next;
        HANDLE thread = connected ? CreateThread(NULL, 256 * 1024, client_main, pipe, 0, NULL) : NULL;
        if (thread) {
            CloseHandle(thread);
        } else {
            CloseHandle(pipe);
            ReleaseSemaphore(server.places, 1, NULL);
        }
    }
}

int windows_control_serve(WindowsControlName *taken, HANDLE worker, HANDLE give, void (*stop)(void)) {
    server.name = taken;
    server.worker = worker;
    server.give = give;
    server.stop = stop;
    InitializeCriticalSection(&server.hand);
    if (!(server.places = CreateSemaphoreW(NULL, CLIENTS_AT_ONCE, CLIENTS_AT_ONCE, NULL))) return -1;
    HANDLE thread = CreateThread(NULL, 256 * 1024, accept_main, NULL, 0, NULL);
    if (!thread) return -1;
    CloseHandle(thread);
    return 0;
}

// ---- The worker's side ----------------------------------------------------------------------------

typedef struct {
    HANDLE take;
    const ControlHost *host;
} Channel;

// The client being answered.
static HANDLE answering = INVALID_HANDLE_VALUE;

static DWORD WINAPI control_main(void *argument) {
    Channel *channel = argument;
    Handed handed;
    // The launcher's end closes with the launcher, and the instance with it.
    while (!stream_read(&channel->take, &handed, sizeof(handed))) {
        handed.line[sizeof(handed.line) - 1] = 0;
        answering = (HANDLE)(uintptr_t)handed.connection;
        ControlStream stream = {stream_read, stream_write, &answering};
        kernel_control_serve_command(&stream, handed.line, channel->host);
        FlushFileBuffers(answering);
        CloseHandle(answering);
        answering = INVALID_HANDLE_VALUE;
    }
    return 0;
}

int windows_control_start(HANDLE take, const ControlHost *host) {
    Channel *channel = malloc(sizeof(*channel));
    if (!channel) return -1;
    *channel = (Channel){take, host};
    HANDLE thread = CreateThread(NULL, 256 * 1024, control_main, channel, 0, NULL);
    if (!thread) {
        free(channel);
        return -1;
    }
    CloseHandle(thread);
    return 0;
}

void windows_control_flush(void) {
    if (answering != INVALID_HANDLE_VALUE) FlushFileBuffers(answering);
}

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
