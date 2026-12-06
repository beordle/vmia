#include "worker_options.h"
#include "audio.h"
#include "audio_devices.h"
#include "control.h"
#include "broker.h"
#include "dir_fs.h"
#include "fork.h"
#include "snapshot.h"
#include "../../core/net/dns.h"
#include "../../core/net/egress.h"

#include <objbase.h>
#include <sddl.h>
#include <userenv.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

enum { ARGUMENT_LIMIT = 32767 };

typedef struct {
    wchar_t value[ARGUMENT_LIMIT];
    size_t length;
} CommandLine;

// The sandbox `elfrun run` starts the worker in (--sandbox): an AppContainer, the default, or
// none, which the caller asks for by name.
typedef enum { SANDBOX_APPCONTAINER, SANDBOX_NONE } SandboxMode;

// What `elfrun run` starts: the worker's options, and the sandbox the worker runs in.
typedef struct {
    WindowsWorkerOptions worker;
    SandboxMode sandbox;
    int network; // the AppContainer's network capabilities: unless the egress setting is deny
    int audio;
    WindowsSerialConfig serial;
} Launch;

// A table of strings that grows, such as the guest's environment.
typedef struct {
    char **items;
    size_t count, capacity;
} StringList;

static int report(const char *action, unsigned long error) {
    fprintf(stderr, "elfrun: %s (0x%lx)\n", action, error);
    return 125;
}

static int append(CommandLine *line, wchar_t character) {
    if (line->length + 1 >= ARGUMENT_LIMIT) return 0;
    line->value[line->length++] = character;
    line->value[line->length] = 0;
    return 1;
}

static int quote(CommandLine *line, const wchar_t *argument) {
    if (line->length && !append(line, L' ')) return 0;
    if (!append(line, L'"')) return 0;
    while (*argument) {
        size_t slashes = 0;
        while (*argument == L'\\') {
            ++slashes;
            ++argument;
        }
        if (!*argument || *argument == L'"') slashes *= 2;
        if (*argument == L'"') ++slashes;
        for (size_t i = 0; i < slashes; ++i)
            if (!append(line, L'\\')) return 0;
        if (*argument && !append(line, *argument++)) return 0;
    }
    return append(line, L'"');
}

static HANDLE open_readonly(const wchar_t *path, BOOL inherit) {
    SECURITY_ATTRIBUTES security = {.nLength = sizeof(security), .bInheritHandle = inherit};
    return CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, &security, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
}

// Whether this process, a worker, runs in an AppContainer; always, in the engine-test build, which
// runs its workers in none.
static int in_sandbox(void) {
#ifdef ELF_RUNTIME_ENGINE_TEST
    return 1;
#else
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return 0;
    DWORD enabled = 0, bytes = 0;
    BOOL ok = GetTokenInformation(token, TokenIsAppContainer, &enabled, sizeof(enabled), &bytes);
    CloseHandle(token);
    return ok && enabled;
#endif
}

static int probe_file(const wchar_t *path) {
    HANDLE file = open_readonly(path, FALSE);
    if (file != INVALID_HANDLE_VALUE) {
        CloseHandle(file);
        return 0;
    }
    DWORD error = GetLastError();
    return error == ERROR_ACCESS_DENIED ? 77 : report("host file probe", error);
}

static int read_handle(const wchar_t *text, HANDLE *out) {
    wchar_t *end;
    unsigned long long value = wcstoull(text, &end, 16);
    if (end == text || *end) return 0;
    *out = value ? (HANDLE)(uintptr_t)value : INVALID_HANDLE_VALUE;
    return 1;
}

// The instance's first worker, or a probe, which the launcher started in its sandbox: an
// AppContainer, unless the worker's options say the launcher started it in none.
static int sandbox_worker(int argc, wchar_t **argv) {
    if (argc == 3 && !wcscmp(argv[1], L"--probe")) {
        if (!in_sandbox()) return report("worker requires an AppContainer token", ERROR_ACCESS_DENIED);
        return probe_file(argv[2]);
    }
    HANDLE section;
    if (argc != 3 || wcscmp(argv[1], L"--worker") || !read_handle(argv[2], &section) ||
        section == INVALID_HANDLE_VALUE)
        return report("invalid worker arguments", ERROR_INVALID_PARAMETER);
    WindowsWorkerOptions options;
    DWORD error = windows_worker_options_read(section, &options);
    if (error) return report("read worker options", error);
    if (!options.unsandboxed && !in_sandbox()) return report("worker requires an AppContainer token", ERROR_ACCESS_DENIED);
    windows_snapshot_set_unsandboxed(options.unsandboxed);
    return windows_run_worker(&options);
}

static int stage_worker(PSID sid, wchar_t **folder, wchar_t *path, size_t capacity) {
    LPWSTR sid_text;
    if (!ConvertSidToStringSidW(sid, &sid_text)) return report("format AppContainer SID", GetLastError());
    HRESULT status = GetAppContainerFolderPath(sid_text, folder);
    LocalFree(sid_text);
    if (FAILED(status)) return report("find AppContainer directory", (unsigned long)status);
    int length = swprintf(path, capacity, L"%ls\\elfrun-worker.exe", *folder);
    if (length < 0 || (size_t)length >= capacity)
        return report("worker path exceeds Windows command line limit", ERROR_BUFFER_OVERFLOW);
    wchar_t executable[ARGUMENT_LIMIT];
    DWORD count = GetModuleFileNameW(NULL, executable, ARGUMENT_LIMIT);
    if (!count || count == ARGUMENT_LIMIT) return report("locate launcher executable", GetLastError());
    if (!CopyFileW(executable, path, TRUE)) return report("stage AppContainer worker", GetLastError());
    return 0;
}

static DWORD duplicate_stream(DWORD name, HANDLE *copy) {
    *copy = NULL;
    HANDLE stream = GetStdHandle(name);
    if (!stream || stream == INVALID_HANDLE_VALUE) return ERROR_SUCCESS;
    HANDLE self = GetCurrentProcess();
    if (!DuplicateHandle(self, stream, self, copy, 0, TRUE, DUPLICATE_SAME_ACCESS)) return GetLastError();
    return ERROR_SUCCESS;
}

static int quote_handle(CommandLine *line, HANDLE handle) {
    wchar_t value[32];
    unsigned long long number = handle == INVALID_HANDLE_VALUE ? 0 : (unsigned long long)(uintptr_t)handle;
    swprintf(value, sizeof(value) / sizeof(value[0]), L"%llx", number);
    return quote(line, value);
}

// The worker's own Windows environment: the settings core/ reads from it (core/syscall.c), as this
// process has them, and nothing else.
enum { WORKER_ENVIRONMENT_CHARS = 1024 };
static void worker_environment(wchar_t block[WORKER_ENVIRONMENT_CHARS]) {
    // ELFRUN_SHADOW_BANKS: a test's limit on the x86-64 engine's code space (engine/shadow/x86_64.c);
    // ELFRUN_SHADOW_SHARE=0: the instance's processes share no translations (worker/win32_x86_64.c).
    static const wchar_t *const names[] = {L"ELFRUN_TRACE", L"ELFRUN_SHADOW_BANKS", L"ELFRUN_SHADOW_SHARE"};
    size_t used = 0;
    for (size_t index = 0; index < sizeof(names) / sizeof(*names); ++index) {
        wchar_t value[256];
        DWORD length = GetEnvironmentVariableW(names[index], value, sizeof(value) / sizeof(*value));
        if (!length || length >= sizeof(value) / sizeof(*value)) continue;
        int written = swprintf(block + used, WORKER_ENVIRONMENT_CHARS - used - 1, L"%ls=%ls", names[index], value);
        if (written > 0) used += (size_t)written + 1;
    }
    block[used] = 0;
    if (!used) block[1] = 0; // an empty block ends in two NULs
}

// Starts the worker in the AppContainer `sid` (NULL: in none, as --sandbox=none and the engine-test
// build do): with `launch`, to run a guest as the first process of a new instance, whose broker
// this process is (host/win32/broker.h) for as long as the worker runs; without, to probe that it
// cannot open the host file `probe`.
static int spawn_worker(PSID sid, wchar_t *folder, wchar_t *program, const Launch *launch,
                        const WindowsWorkerOptions *settings, const wchar_t *probe, HANDLE *started) {
    HANDLE options = NULL;
    WindowsWorkerOptions worker = {0};
    if (launch) {
        DWORD error;
        worker = *settings;
        options = windows_worker_options_write(&worker, &error);
        if (!options) return report("write worker options", error);
    }
    CommandLine *command = calloc(1, sizeof(*command));
    int ok = command && quote(command, program) && quote(command, launch ? L"--worker" : L"--probe") &&
             (launch ? quote_handle(command, options) : quote(command, probe));
    if (!ok) {
        free(command);
        if (options) CloseHandle(options);
        return report("build Windows command line", command ? ERROR_BUFFER_OVERFLOW : ERROR_NOT_ENOUGH_MEMORY);
    }

    STARTUPINFOEXW startup = {.StartupInfo.cb = sizeof(startup)};
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    HANDLE streams[3] = {0};
    const DWORD stream_names[3] = {STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE};
    // The worker inherits these handles and no others: its options, the files and the instance they
    // name, and the standard streams.
    HANDLE allowed[13];
    size_t count = 0;
    if (launch) {
        const HANDLE named[] = {worker.program, worker.replacement, worker.interpreter, worker.rootfs,
                                worker.mount.root, worker.instance, worker.snapshot, worker.control,
                                worker.rootfs_upper};
        allowed[count++] = options;
        for (size_t index = 0; index < sizeof(named) / sizeof(named[0]); ++index)
            if (named[index] != INVALID_HANDLE_VALUE) allowed[count++] = named[index];
    }
    DWORD error = ERROR_SUCCESS;
    for (size_t index = 0; index < 3 && !error; ++index) {
        error = duplicate_stream(stream_names[index], &streams[index]);
        if (!error && streams[index]) allowed[count++] = streams[index];
    }
    startup.StartupInfo.hStdInput = streams[0];
    startup.StartupInfo.hStdOutput = streams[1];
    startup.StartupInfo.hStdError = streams[2];
    SECURITY_CAPABILITIES security = {.AppContainerSid = sid};
    const WELL_KNOWN_SID_TYPE network_types[] = {
        WinCapabilityInternetClientServerSid, WinCapabilityPrivateNetworkClientServerSid,
    };
    DWORD sid_storage[2][(SECURITY_MAX_SID_SIZE + sizeof(DWORD) - 1) / sizeof(DWORD)];
    SID_AND_ATTRIBUTES capabilities[2];
    if (sid && launch && launch->network) {
        for (size_t i = 0; i < 2 && !error; ++i) {
            DWORD size = sizeof(sid_storage[i]);
            if (!CreateWellKnownSid(network_types[i], NULL, sid_storage[i], &size)) error = GetLastError();
            capabilities[security.CapabilityCount++] = (SID_AND_ATTRIBUTES){sid_storage[i], SE_GROUP_ENABLED};
        }
    }
    if (security.CapabilityCount) security.Capabilities = capabilities;
    SIZE_T bytes = 0;
    DWORD attributes = (sid ? 1 : 0) + (count ? 1 : 0);
    InitializeProcThreadAttributeList(NULL, attributes, 0, &bytes);
    startup.lpAttributeList = malloc(bytes);
    int initialized = 0;
    if (!error) {
        if (!startup.lpAttributeList) error = ERROR_NOT_ENOUGH_MEMORY;
        else if (!InitializeProcThreadAttributeList(startup.lpAttributeList, attributes, 0, &bytes))
            error = GetLastError();
        else initialized = 1;
    }
    if (!error && sid &&
        !UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES,
                                   &security, sizeof(security), NULL, NULL))
        error = GetLastError();
    if (!error && count &&
        !UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                   allowed, count * sizeof(*allowed), NULL, NULL))
        error = GetLastError();
    PROCESS_INFORMATION child;
    // Everything the worker needs is in its options, but for the settings core/ reads from the
    // worker's own environment. It starts once it is a member of the instance.
    wchar_t environment[WORKER_ENVIRONMENT_CHARS];
    worker_environment(environment);
    if (!error && !CreateProcessW(program, command->value, NULL, NULL, count != 0,
                                  EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED,
                                  environment, folder, &startup.StartupInfo, &child))
        error = GetLastError();
    if (initialized) DeleteProcThreadAttributeList(startup.lpAttributeList);
    free(startup.lpAttributeList);
    free(command);
    if (options) CloseHandle(options);
    for (size_t index = 0; index < 3; ++index)
        if (streams[index]) CloseHandle(streams[index]);
    if (error) return report("launch worker", error);
    const char *startup_error = "admit the worker to its instance";
    if (launch) {
        error = windows_broker_admit(child.hProcess);
        if (!error && launch->audio && !worker.snapshot_index) {
            startup_error = "start host audio";
            error = windows_broker_start_audio(worker.stats);
        }
    }
    if (error) {
        TerminateProcess(child.hProcess, 125);
        CloseHandle(child.hThread);
        CloseHandle(child.hProcess);
        return report(startup_error, error);
    }
    ResumeThread(child.hThread);
    CloseHandle(child.hThread);
    *started = child.hProcess;
    return 0;
}

static int wait_worker(HANDLE process) {
    DWORD code = 125;
    if (WaitForSingleObject(process, INFINITE) != WAIT_OBJECT_0 || !GetExitCodeProcess(process, &code))
        code = report("wait for worker", GetLastError());
    return (int)code;
}

static int wait_restorer(HANDLE process, WindowsCheckpointMember *member) {
    ULONGLONG start = GetTickCount64();
    while (InterlockedCompareExchange(&member->state, 0, 0) != WIN_MEMBER_FROZEN) {
        if (WaitForSingleObject(process, 5) != WAIT_TIMEOUT) return 125;
        if (GetTickCount64() - start > 30000) return report("prepare session worker", ERROR_TIMEOUT);
    }
    return 0;
}

static int launch_worker(PSID sid, wchar_t *folder, wchar_t *program, const Launch *launch, const wchar_t *probe) {
    WindowsWorkerOptions worker = {0};
    SnapshotSession session;
    int grouped = 0;
    if (launch) {
        worker = launch->worker;
        worker.unsandboxed = sid == NULL;
        if (worker.snapshot != INVALID_HANDLE_VALUE) {
            const void *data;
            size_t size;
            if (windows_snapshot_open_file(worker.snapshot, &data, &size))
                return report("map the snapshot", ERROR_INVALID_DATA);
            grouped = snapshot_session_read(data, size, &session);
            UnmapViewOfFile(data);
            if (grouped < 0) return report("invalid or unsupported snapshot format", ERROR_INVALID_DATA);
        }
        DWORD error = windows_broker_open_with_serial(sid, &launch->serial);
        if (error) return report("make the instance's broker", error);
        if ((error = windows_broker_set_egress(worker.egress))) return report("start the broker's dials", error);
        // The broker makes every proxied connection with the setting's credentials; the worker
        // routes by the setting and keeps none.
        if (worker.egress) kernel_egress_strip_credentials((char *)worker.egress);
        worker.instance = windows_broker_section();
        worker.broker = windows_broker_name();
    }
    if (!grouped) {
        HANDLE child;
        int error = spawn_worker(sid, folder, program, launch, &worker, probe, &child);
        if (error) return error;
        int status = wait_worker(child);
        CloseHandle(child);
        if (launch && launch->audio) windows_audio_stop();
        return status;
    }
    WindowsSharedInstance *shared = windows_snapshot_map_instance(worker.instance);
    if (!shared) return report("map the session coordinator", GetLastError());
    WindowsCheckpoint *checkpoint = &shared->checkpoint;
    checkpoint->count = session.members;
    for (unsigned i = 0; i < session.members; ++i) checkpoint->member[i].pid = session.member[i].pid;
    InterlockedExchange(&checkpoint->phase, WIN_CHECKPOINT_RESTORE);
    HANDLE children[SNAPSHOT_SESSION_LIMIT] = {0};
    int status = 0;
    for (unsigned i = 0; i < session.members && !status; ++i) {
        worker.snapshot_index = i;
        if (i) worker.control = INVALID_HANDLE_VALUE;
        status = spawn_worker(sid, folder, program, launch, &worker, probe, &children[i]);
        if (!status) status = wait_restorer(children[i], &checkpoint->member[i]);
        if (worker.trace) fprintf(stderr, "elfrun: session member %u preparation status %d\n", i, status);
    }
    if (!status) {
        for (unsigned i = 0; i < SNAPSHOT_SESSION_OBJECT_LIMIT; ++i) {
            windows_broker_drop_lease((int64_t)checkpoint->descriptions[i].handle);
            for (unsigned end = 0; end < 2; ++end) windows_broker_drop_lease(checkpoint->pipes[i].lease[end]);
        }
        InterlockedExchange(&checkpoint->phase, WIN_CHECKPOINT_RUN);
        if (worker.trace) fputs("elfrun: released the session\n", stderr);
        status = wait_worker(children[0]);
    } else {
        InterlockedExchange(&checkpoint->phase, WIN_CHECKPOINT_ABORT);
        for (unsigned i = 0; i < session.members; ++i) if (children[i]) TerminateProcess(children[i], 125);
    }
    for (unsigned i = 0; i < session.members; ++i) if (children[i]) {
        if (checkpoint->phase == WIN_CHECKPOINT_ABORT) WaitForSingleObject(children[i], INFINITE);
        CloseHandle(children[i]);
    }
    UnmapViewOfFile(shared);
    if (launch->audio) windows_audio_stop();
    return status;
}

static int run_sandbox(const Launch *launch, const wchar_t *probe) {
    wchar_t profile[80];
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    swprintf(profile, sizeof(profile) / sizeof(profile[0]), L"ElfRuntime.Worker.%lu.%llu",
             GetCurrentProcessId(), (unsigned long long)now.QuadPart);
    PSID sid = NULL;
    HRESULT status = CreateAppContainerProfile(profile, L"ELF Runtime Worker", L"Local Linux ELF worker",
                                               NULL, 0, &sid);
    if (FAILED(status)) return report("create AppContainer profile", (unsigned long)status);
    wchar_t *folder = NULL;
    wchar_t path[ARGUMENT_LIMIT];
    int result = stage_worker(sid, &folder, path, sizeof(path) / sizeof(path[0]));
    if (!result) {
        result = launch_worker(sid, folder, path, launch, probe);
        DeleteFileW(path);
    }
    CoTaskMemFree(folder);
    FreeSid(sid);
    DeleteAppContainerProfile(profile);
    return result;
}

// A fork child (host/win32/fork.h), which its parent worker started, in the parent's sandbox: an
// AppContainer, unless the parent's snapshot says it ran in none.
static int fork_worker(int argc, wchar_t **argv) {
    HANDLE section;
    if (argc != 3 || !read_handle(argv[2], &section) || section == INVALID_HANDLE_VALUE)
        return report("invalid fork arguments", ERROR_INVALID_PARAMETER);
    int unsandboxed = windows_snapshot_unsandboxed(section);
    if (unsandboxed < 0) return report("read fork snapshot", ERROR_INVALID_DATA);
    if (!unsandboxed && !in_sandbox()) return report("worker requires an AppContainer token", ERROR_ACCESS_DENIED);
    windows_snapshot_set_unsandboxed(unsandboxed);
    return windows_run_fork(section);
}

static int list_add(StringList *list, char *item) {
    if (!item) return 0;
    if (list->count == list->capacity) {
        size_t capacity = list->capacity ? list->capacity * 2 : 32;
        char **items = realloc(list->items, capacity * sizeof(*items));
        if (!items) {
            free(item);
            return 0;
        }
        list->items = items;
        list->capacity = capacity;
    }
    list->items[list->count++] = item;
    return 1;
}

static void list_free(StringList *list) {
    for (size_t index = 0; index < list->count; ++index) free(list->items[index]);
    free(list->items);
    *list = (StringList){0};
}

// Sets the guest variable that `entry` ("NAME=VALUE") names: in the place of an earlier value of
// it, or at the end.
static int environment_set(StringList *environment, char *entry) {
    if (!entry) return 0;
    size_t name = strcspn(entry, "=");
    for (size_t index = 0; index < environment->count; ++index) {
        char *existing = environment->items[index];
        if (!strncmp(existing, entry, name) && existing[name] == '=') {
            free(existing);
            environment->items[index] = entry;
            return 1;
        }
    }
    return list_add(environment, entry);
}

// "NAME=VALUE" in UTF-8 for the caller's variable `name`; NULL when it has none, or no UTF-8 form.
static char *caller_variable(const wchar_t *name) {
    DWORD capacity = GetEnvironmentVariableW(name, NULL, 0);
    if (!capacity) return NULL;
    size_t length = wcslen(name);
    wchar_t *entry = malloc((length + 1 + capacity) * sizeof(*entry));
    if (!entry) return NULL;
    wmemcpy(entry, name, length);
    entry[length] = L'=';
    DWORD written = GetEnvironmentVariableW(name, entry + length + 1, capacity);
    char *result = written && written < capacity ? windows_utf8_from_wide(entry) : NULL;
    free(entry);
    return result;
}

// The guest's environment by default: the caller's, without the variables whose names start
// with "=" (the current directories of the Windows drives), and with Linux values of PATH and
// HOME, whose Windows values are host paths. A variable with no UTF-8 form is left out.
static int inherit_environment(StringList *environment) {
    if (!list_add(environment, _strdup("PATH=/usr/bin:/bin")) || !list_add(environment, _strdup("HOME=/root")))
        return 0;
    wchar_t *block = GetEnvironmentStringsW();
    if (!block) return 0;
    int ok = 1;
    for (const wchar_t *entry = block; ok && *entry; entry += wcslen(entry) + 1) {
        if (entry[0] == L'=' || !_wcsnicmp(entry, L"PATH=", 5) || !_wcsnicmp(entry, L"HOME=", 5)) continue;
        char *converted = windows_utf8_from_wide(entry);
        if (converted) ok = list_add(environment, converted);
    }
    FreeEnvironmentStringsW(block);
    return ok;
}

// `--env NAME=VALUE` sets a guest variable; `--env NAME` passes the caller's NAME, if it has one.
static int apply_env_option(StringList *environment, const wchar_t *option) {
    if (option[0] == L'=') return report("expected --env NAME[=VALUE]", ERROR_INVALID_PARAMETER);
    char *entry = wcschr(option, L'=') ? windows_utf8_from_wide(option) : caller_variable(option);
    if (!entry && wcschr(option, L'=')) return report("guest variable has no UTF-8 form", ERROR_NO_UNICODE_TRANSLATION);
    if (entry && !environment_set(environment, entry)) return report("build guest environment", ERROR_NOT_ENOUGH_MEMORY);
    return 0;
}

// A host directory for host/win32/dir_fs.h, which the worker inherits.
static HANDLE open_directory(const wchar_t *path) {
    SECURITY_ATTRIBUTES security = {.nLength = sizeof(security), .bInheritHandle = TRUE};
    return CreateFileW(path, WINDOWS_DIR_FS_ROOT_ACCESS, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       &security, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
}

// `--mount /GUEST=HOST_DIR[:ro|:immutable]`: the host directory at guest path /GUEST. The launcher
// opens it, with the caller's access, and the worker inherits the handle. Windows still checks each
// file the worker opens below it against the AppContainer's token, so a sandboxed worker also needs
// the directory to grant its AppContainer access, which the launcher does not do yet. `:immutable`
// says nothing changes the directory while the instance runs: it is read-only, and its names and
// stats are kept in the worker (core/fs/indexfs.h).
static int has_suffix(wchar_t *text, const wchar_t *suffix) {
    size_t length = wcslen(text), suffix_length = wcslen(suffix);
    if (length <= suffix_length || wcscmp(text + length - suffix_length, suffix)) return 0;
    text[length - suffix_length] = 0;
    return 1;
}

static int parse_mount(wchar_t *spec, WindowsWorkerOptions *worker) {
    wchar_t *separator = wcschr(spec, L'=');
    if (worker->mount.guest_path || spec[0] != L'/' || !separator || !separator[1])
        return report("expected one --mount /GUEST=HOST_DIR[:ro|:immutable]", ERROR_INVALID_PARAMETER);
    *separator = 0;
    wchar_t *host = separator + 1;
    worker->mount.immutable = has_suffix(host, L":immutable");
    worker->mount.read_only = worker->mount.immutable || has_suffix(host, L":ro");
    worker->mount.root = open_directory(host);
    if (worker->mount.root == INVALID_HANDLE_VALUE) return report("open mount directory", GetLastError());
    worker->mount.host_path = host;
    worker->mount.guest_path = windows_utf8_from_wide(spec);
    if (!worker->mount.guest_path) return report("mount guest path has no UTF-8 form", ERROR_NO_UNICODE_TRANSLATION);
    return 0;
}

// `--remap /GUEST`: the mount at /GUEST stands for the snapshot's, whatever it is. The worker
// takes them as one comma-separated list (KernelSnapshotRestore.remap).
static int add_remap(WindowsWorkerOptions *worker, const wchar_t *path) {
    char *item = windows_utf8_from_wide(path);
    if (!item || item[0] != '/' || strchr(item, ',')) {
        free(item);
        return report("expected --remap /GUEST", ERROR_INVALID_PARAMETER);
    }
    size_t used = worker->remap ? strlen(worker->remap) : 0, length = strlen(item);
    char *list = realloc((char *)worker->remap, used + 1 + length + 1);
    if (!list) {
        free(item);
        return report("allocate options", ERROR_NOT_ENOUGH_MEMORY);
    }
    if (used) list[used++] = ',';
    memcpy(list + used, item, length + 1);
    worker->remap = list;
    free(item);
    return 0;
}

static void close_handle(HANDLE handle) {
    if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
}

typedef struct {
    Launch launch;
    StringList arguments, environment;
    char *interpreter_path, *replacement_path;
} RunRequest;

static void close_request(RunRequest *request) {
    WindowsWorkerOptions *worker = &request->launch.worker;
    close_handle(worker->program);
    close_handle(worker->interpreter);
    close_handle(worker->replacement);
    close_handle(worker->rootfs);
    close_handle(worker->rootfs_upper);
    close_handle(worker->mount.root);
    close_handle(worker->snapshot);
    close_handle(worker->control);
    free((char *)worker->remap);
    free((char *)worker->mount.guest_path);
    free((char *)worker->trace);
    free((char *)worker->egress);
    free((char *)worker->dns);
    free((char *)worker->cpu);
    free((char *)worker->insn_policy);
    free((char *)worker->user);
    free(request->interpreter_path);
    free(request->replacement_path);
    list_free(&request->arguments);
    list_free(&request->environment);
}

// The DNS setting of --dns: the rules themselves, or, for rules:FILE, the file's text, which the
// worker cannot open from its sandbox. Returns 0, or the status to exit with.
static int parse_dns(const wchar_t *value, WindowsWorkerOptions *worker) {
    enum { RULES_MAX = 1 << 20 };
    if (worker->dns) return report("expected one --dns", ERROR_INVALID_PARAMETER);
    char *setting = windows_utf8_from_wide(value);
    if (!setting) return report("DNS setting has no UTF-8 form", ERROR_NO_UNICODE_TRANSLATION);
    const char *utf8_path = kernel_dns_rules_file(setting);
    if (!utf8_path) {
        worker->dns = setting;
        return 0;
    }
    wchar_t *path = windows_wide_from_utf8(utf8_path);
    free(setting);
    HANDLE file = path ? open_readonly(path, FALSE) : INVALID_HANDLE_VALUE;
    free(path);
    if (file == INVALID_HANDLE_VALUE) return report("open the DNS rules file", GetLastError());
    LARGE_INTEGER size;
    char *text = NULL;
    DWORD read = 0, error = ERROR_SUCCESS;
    if (!GetFileSizeEx(file, &size)) error = GetLastError();
    else if (size.QuadPart > RULES_MAX) error = ERROR_FILE_TOO_LARGE;
    else if (!(text = malloc((size_t)size.QuadPart + 1))) error = ERROR_NOT_ENOUGH_MEMORY;
    else if (!ReadFile(file, text, (DWORD)size.QuadPart, &read, NULL)) error = GetLastError();
    else if (read != (DWORD)size.QuadPart || memchr(text, 0, read)) error = ERROR_INVALID_DATA;
    CloseHandle(file);
    if (error) {
        free(text);
        return report("read the DNS rules file", error);
    }
    text[read] = 0;
    worker->dns = text;
    return 0;
}

static const char USAGE[] =
    "usage: elfrun run [--egress SETTING] [--dns RULES] [--cpu=BASELINE]\n"
    "                  [--insn-policy POLICY] [--rootfs PACK [--rootfs-writable | --rootfs-upper HOST_DIR]]\n"
    "                  [--user UID[:GID]] [--allow-setuid] [--sandbox=appcontainer|none]\n"
    "                  [--interp GUEST_PATH HOST_ELF] [--argv0 NAME] [--exec GUEST_PATH HOST_ELF] [--env-clear]\n"
    "                  [--env NAME[=VALUE]]... [--mount /GUEST=HOST_DIR[:ro|:immutable]] [--trace[=CATEGORIES]]\n"
    "                  [--audio] [--stats] [--serial COMn /dev/ttyUSBn]...\n"
    "                  [--control NAME] (ELF [ARG...] | --restore SNAPSHOT [--remap /GUEST]...)\n"
    "       elfrun control NAME (snapshot | snapshot-exit) FILE\n"
    "       elfrun control NAME (camera-attach | camera-detach)\n"
    "       elfrun control NAME (audio-attach | audio-detach)\n"
    "       elfrun control NAME audio-select (output | input) (ID | default)\n"
    "       elfrun audio devices\n"
    "\n"
    "The guest gets the caller's environment, with PATH=/usr/bin:/bin and HOME=/root in place of the\n"
    "Windows values; --env-clear starts it empty, and each --env sets or passes one variable.\n"
    "--egress says where the guest's network traffic goes: direct (the default), deny, or through a\n"
    "proxy, socks5://[USER[:PASSWORD]@]HOST:PORT or http://[USER[:PASSWORD]@]HOST:PORT (TCP only);\n"
    "the worker's AppContainer can reach the network unless it is deny (%ELFRUN_EGRESS% by default).\n"
    "--dns says what becomes of the guest's DNS queries: rules such as\n"
    "'*.ads.example nxdomain; fake-ip:198.18.0.0/15' (fake-ip needs a proxy, remote a socks5 one),\n"
    "or rules:FILE; \"\" for none (%ELFRUN_DNS% by default). Without it, queries go out as any other\n"
    "traffic, or through a proxy are answered with fake-ip addresses the proxy resolves.\n"
    "--cpu shows the guest a CPU baseline (host, x86-64-v1 to x86-64-v4) and holds it to its\n"
    "instruction set; the default is the host's CPU.\n"
    "--insn-policy says what the guest's CPUID, RDTSC, RDTSCP, RDRAND, RDSEED and XGETBV do, for\n"
    "example cpuid=emulate,rdtsc=emulate,rdrand=forbid.\n"
    "--mount HOST_DIR:immutable promises nothing changes HOST_DIR while the guest runs: it is\n"
    "read-only, and its names and stats are read once and kept; a file that changed all the same\n"
    "fails to open (ESTALE).\n"
    "--rootfs-writable lets the guest change the rootfs: the changes stay in memory, over the pack,\n"
    "and are gone when the guest exits; --rootfs-upper keeps them in HOST_DIR instead, for later runs.\n"
    "--audio connects the guest's PulseAudio PCM FIFOs in /tmp/.vmia-audio to default host audio.\n"
    "--control NAME takes commands on the named pipe NAME, which `elfrun control` sends: snapshot\n"
    "writes the guest's snapshot to FILE and lets it go on, snapshot-exit then ends it. --restore\n"
    "continues a snapshot, from Linux or Windows, with this worker's standard streams, mounts and\n"
    "CPU: --mount /=HOST_DIR gives a root that was a host directory, and --remap /GUEST takes the\n"
    "file system at /GUEST here (such as the --rootfs pack at /) for the snapshot's, whatever it was.\n"
    "--user runs the guest as UID (and GID, by default the same) instead of root, and is the owner of the\n"
    "host's files that record none (%ELFRUN_USER% by default); --allow-setuid lets execve honor set-user-ID\n"
    "and set-group-ID bits (%ELFRUN_ALLOW_SETUID%=1 by default).\n"
    "--sandbox says where the worker runs: in a new AppContainer (appcontainer, the default; elfrun\n"
    "fails when Windows cannot make one), or in none, with this user's access to the host, for a\n"
    "Windows without AppContainers; only a guest you trust should run that way.\n";

// The identity options' defaults, from this process's environment: ELFRUN_USER and
// ELFRUN_ALLOW_SETUID, as the Linux and macOS workers read them. Returns 0, or the status to exit
// with.
static int identity_from_environment(WindowsWorkerOptions *worker) {
    wchar_t value[64];
    DWORD length;
    if (!worker->user && (length = GetEnvironmentVariableW(L"ELFRUN_USER", value, 64)) && length < 64 &&
        !(worker->user = windows_utf8_from_wide(value)))
        return report("ELFRUN_USER has no UTF-8 form", ERROR_NO_UNICODE_TRANSLATION);
    if (!worker->allow_setuid && (length = GetEnvironmentVariableW(L"ELFRUN_ALLOW_SETUID", value, 64)) &&
        length < 64 && !wcscmp(value, L"1"))
        worker->allow_setuid = 1;
    return 0;
}

// The caller's variable `name` (malloc'd); NULL when it has none.
static wchar_t *caller_value(const wchar_t *name) {
    DWORD capacity = GetEnvironmentVariableW(name, NULL, 0);
    wchar_t *value = capacity ? malloc(capacity * sizeof(*value)) : NULL;
    if (value && GetEnvironmentVariableW(name, value, capacity) + 1 != capacity) {
        free(value);
        value = NULL;
    }
    return value;
}

// The network options' defaults, from this process's environment: ELFRUN_EGRESS and ELFRUN_DNS,
// as the Linux and macOS workers read them. Then the AppContainer's network capabilities, which
// the egress setting alone decides (kernel_egress_reaches_outside), as it does on every host: the
// guest reaches the network directly unless told otherwise, and deny keeps the worker off it as
// well. A --restore without --egress keeps the snapshot's setting, which the worker applies.
// Returns 0, or the status to exit with.
static int network_from_environment(Launch *launch) {
    WindowsWorkerOptions *worker = &launch->worker;
    wchar_t *value;
    if (!worker->egress && (value = caller_value(L"ELFRUN_EGRESS"))) {
        worker->egress = windows_utf8_from_wide(value);
        SecureZeroMemory(value, wcslen(value) * sizeof(*value)); // it may hold a proxy's credentials
        free(value);
        if (!worker->egress) return report("ELFRUN_EGRESS has no UTF-8 form", ERROR_NO_UNICODE_TRANSLATION);
    }
    if (!worker->dns && (value = caller_value(L"ELFRUN_DNS"))) {
        int error = parse_dns(value, worker);
        free(value);
        if (error) return error;
    }
    KernelEgressConfig egress;
    const char *message = kernel_egress_parse(worker->egress, &egress);
    if (message) return report(message, ERROR_INVALID_PARAMETER);
    launch->network = kernel_egress_reaches_outside(&egress);
    SecureZeroMemory(&egress.proxy, sizeof(egress.proxy));
    return 0;
}

// Reads the arguments of `elfrun run` (argv[2] on) into `request`. Returns 0, or the status to
// exit with.
static int parse_run(RunRequest *request, int argc, wchar_t **argv) {
    WindowsWorkerOptions *worker = &request->launch.worker;
    *worker = (WindowsWorkerOptions){
        .program = INVALID_HANDLE_VALUE, .interpreter = INVALID_HANDLE_VALUE, .interpreter_path = "",
        .replacement = INVALID_HANDLE_VALUE, .replacement_path = "", .rootfs = INVALID_HANDLE_VALUE,
        .rootfs_upper = INVALID_HANDLE_VALUE, .mount.root = INVALID_HANDLE_VALUE,
        .instance = INVALID_HANDLE_VALUE, .snapshot = INVALID_HANDLE_VALUE,
        .control = INVALID_HANDLE_VALUE,
    };
    int program = 2, clear_environment = 0, sandbox_given = 0;
    wchar_t *guest_name = NULL;
    // The --env options apply after the caller's environment, in their order.
    const wchar_t **env_options = calloc((size_t)argc, sizeof(*env_options));
    size_t env_count = 0;
    if (!env_options) return report("allocate options", ERROR_NOT_ENOUGH_MEMORY);
    int error = 0;
    while (!error && program < argc && argv[program][0] == L'-' && argv[program][1] == L'-') {
        const wchar_t *option = argv[program++];
        if (!wcscmp(option, L"--")) break;
        if (!wcscmp(option, L"--audio")) {
            request->launch.audio = 1;
        } else if (!wcscmp(option, L"--serial")) {
            if (argc - program < 2) error = report("--serial expects COMn and a guest device", ERROR_INVALID_PARAMETER);
            else {
                DWORD failure = windows_serial_authorize(&request->launch.serial, argv[program], argv[program + 1]);
                if (failure) error = report("authorize instance serial port", failure);
                program += 2;
            }
        } else if (!wcscmp(option, L"--stats")) {
            worker->stats = 1;
        } else if (!wcsncmp(option, L"--sandbox=", 10)) {
            const wchar_t *mode = option + 10;
            if (sandbox_given) error = report("expected one --sandbox", ERROR_INVALID_PARAMETER);
            else if (!wcscmp(mode, L"appcontainer")) request->launch.sandbox = SANDBOX_APPCONTAINER;
            else if (!wcscmp(mode, L"none")) request->launch.sandbox = SANDBOX_NONE;
            else error = report("--sandbox must be appcontainer or none", ERROR_INVALID_PARAMETER);
            sandbox_given = 1;
        } else if (!wcscmp(option, L"--rootfs-writable")) {
            worker->rootfs_writable = 1;
        } else if (!wcscmp(option, L"--allow-setuid")) {
            worker->allow_setuid = 1;
        } else if (!wcscmp(option, L"--user")) {
            // The worker checks the ids (kernel_identity_setup).
            if (program == argc) error = report("option expects a value", ERROR_INVALID_PARAMETER);
            else if (worker->user) error = report("expected one --user", ERROR_INVALID_PARAMETER);
            else if (!(worker->user = windows_utf8_from_wide(argv[program++])))
                error = report("user has no UTF-8 form", ERROR_NO_UNICODE_TRANSLATION);
        } else if (!wcscmp(option, L"--trace") || !wcsncmp(option, L"--trace=", 8)) {
            if (worker->trace) error = report("expected one --trace", ERROR_INVALID_PARAMETER);
            else if (!(worker->trace = option[7] ? windows_utf8_from_wide(option + 8) : _strdup("1")))
                error = report("trace categories have no UTF-8 form", ERROR_NO_UNICODE_TRANSLATION);
        } else if (!wcsncmp(option, L"--cpu=", 6)) {
            // The worker checks the name, against its own architecture's baselines.
            if (worker->cpu) error = report("expected one --cpu", ERROR_INVALID_PARAMETER);
            else if (!(worker->cpu = windows_utf8_from_wide(option + 6)))
                error = report("CPU baseline has no UTF-8 form", ERROR_NO_UNICODE_TRANSLATION);
        } else if (!wcscmp(option, L"--env-clear")) {
            clear_environment = 1;
        } else if (!wcscmp(option, L"--env") || !wcscmp(option, L"--mount") || !wcscmp(option, L"--argv0") ||
                   !wcscmp(option, L"--rootfs") || !wcscmp(option, L"--egress") || !wcscmp(option, L"--dns") ||
                   !wcscmp(option, L"--restore") || !wcscmp(option, L"--remap") || !wcscmp(option, L"--control") ||
                   !wcscmp(option, L"--rootfs-upper") || !wcscmp(option, L"--engine") ||
                   !wcscmp(option, L"--insn-policy")) {
            if (program == argc) {
                error = report("option expects a value", ERROR_INVALID_PARAMETER);
            } else if (!wcscmp(option, L"--dns")) {
                error = parse_dns(argv[program++], worker);
            } else if (!wcscmp(option, L"--restore")) {
                if (worker->snapshot != INVALID_HANDLE_VALUE) error = report("expected one --restore", ERROR_INVALID_PARAMETER);
                else if ((worker->snapshot = open_readonly(argv[program++], TRUE)) == INVALID_HANDLE_VALUE)
                    error = report("open snapshot", GetLastError());
            } else if (!wcscmp(option, L"--rootfs-upper")) {
                if (worker->rootfs_upper != INVALID_HANDLE_VALUE)
                    error = report("expected one --rootfs-upper", ERROR_INVALID_PARAMETER);
                else if ((worker->rootfs_upper = open_directory(argv[program++])) == INVALID_HANDLE_VALUE)
                    error = report("open rootfs upper directory", GetLastError());
            } else if (!wcscmp(option, L"--remap")) {
                error = add_remap(worker, argv[program++]);
            } else if (!wcscmp(option, L"--control")) {
                DWORD failure = 0;
                if (worker->control != INVALID_HANDLE_VALUE) {
                    error = report("expected one --control", ERROR_INVALID_PARAMETER);
                } else if (!(worker->control = windows_control_create(argv[program++], &failure))) {
                    worker->control = INVALID_HANDLE_VALUE;
                    error = report("create the control pipe", failure);
                }
            } else if (!wcscmp(option, L"--engine")) {
                // The one engine is shadow; scripts written for the retired AOT engine still run.
                const wchar_t *engine = argv[program++];
                if (!wcscmp(engine, L"aot") || !wcscmp(engine, L"aot-wait"))
                    fprintf(stderr, "elfrun: --engine %ls: the AOT engine is retired; the shadow engine runs\n", engine);
                else if (wcscmp(engine, L"shadow"))
                    error = report("--engine must be shadow", ERROR_INVALID_PARAMETER);
            } else if (!wcscmp(option, L"--insn-policy")) {
                // The worker checks it (x86_shadow_configure).
                if (worker->insn_policy) error = report("expected one --insn-policy", ERROR_INVALID_PARAMETER);
                else if (!(worker->insn_policy = windows_utf8_from_wide(argv[program++])))
                    error = report("instruction policy has no UTF-8 form", ERROR_NO_UNICODE_TRANSLATION);
            } else if (!wcscmp(option, L"--egress")) {
                if (worker->egress) error = report("expected one --egress", ERROR_INVALID_PARAMETER);
                else if (!(worker->egress = windows_utf8_from_wide(argv[program++])))
                    error = report("egress setting has no UTF-8 form", ERROR_NO_UNICODE_TRANSLATION);
            } else if (!wcscmp(option, L"--env")) {
                env_options[env_count++] = argv[program++];
            } else if (!wcscmp(option, L"--mount")) {
                error = parse_mount(argv[program++], worker);
            } else if (!wcscmp(option, L"--argv0")) {
                if (guest_name) error = report("expected one guest argv[0]", ERROR_INVALID_PARAMETER);
                guest_name = argv[program++];
            } else if (worker->rootfs != INVALID_HANDLE_VALUE) {
                error = report("expected one rootfs pack", ERROR_INVALID_PARAMETER);
            } else if ((worker->rootfs = open_readonly(argv[program++], TRUE)) == INVALID_HANDLE_VALUE) {
                error = report("open rootfs pack", GetLastError());
            }
        } else if (!wcscmp(option, L"--interp") || !wcscmp(option, L"--exec")) {
            int is_interpreter = option[2] == L'i';
            HANDLE *handle = is_interpreter ? &worker->interpreter : &worker->replacement;
            char **path = is_interpreter ? &request->interpreter_path : &request->replacement_path;
            if (*handle != INVALID_HANDLE_VALUE || argc - program < 2 || !argv[program][0]) {
                error = report("expected a guest path and a host ELF", ERROR_INVALID_PARAMETER);
            } else if (!(*path = windows_utf8_from_wide(argv[program++]))) {
                error = report("guest path has no UTF-8 form", ERROR_NO_UNICODE_TRANSLATION);
            } else if ((*handle = open_readonly(argv[program++], TRUE)) == INVALID_HANDLE_VALUE) {
                error = report("open extra ELF handle", GetLastError());
            }
        } else {
            error = report("unrecognized run option", ERROR_INVALID_PARAMETER);
        }
    }
    if (!error) error = identity_from_environment(worker);
    if (!error) error = network_from_environment(&request->launch);
    if (!error && !clear_environment && !inherit_environment(&request->environment))
        error = report("read the caller's environment", GetLastError());
    for (size_t index = 0; !error && index < env_count; ++index)
        error = apply_env_option(&request->environment, env_options[index]);
    free(env_options);
    if (!error && (worker->rootfs_writable || worker->rootfs_upper != INVALID_HANDLE_VALUE) &&
        worker->rootfs == INVALID_HANDLE_VALUE)
        error = report("--rootfs-writable and --rootfs-upper need --rootfs", ERROR_INVALID_PARAMETER);
    if (!error && worker->rootfs_writable && worker->rootfs_upper != INVALID_HANDLE_VALUE)
        error = report("expected --rootfs-writable or --rootfs-upper", ERROR_INVALID_PARAMETER);
    if (!error && worker->remap && worker->snapshot == INVALID_HANDLE_VALUE)
        error = report("--remap needs --restore", ERROR_INVALID_PARAMETER);
#ifdef __aarch64__
    if (!error && request->launch.audio)
        error = report("--audio requires the x86-64 multiprocess worker", ERROR_NOT_SUPPORTED);
#endif
    const char *mount = worker->mount.guest_path;
    if (!error && request->launch.audio && mount &&
        (!strcmp(mount, "/") || !strcmp(mount, "/tmp") ||
         !strcmp(mount, "/tmp/.vmia-audio") || !strncmp(mount, "/tmp/.vmia-audio/", sizeof("/tmp/.vmia-audio/") - 1)))
        error = report("--audio requires the instance's /tmp file system", ERROR_INVALID_PARAMETER);
    if (error) return error;

    if (worker->snapshot != INVALID_HANDLE_VALUE) {
        // The snapshot has the program, its arguments and its environment.
        if (program != argc) return report("--restore takes no ELF program", ERROR_INVALID_PARAMETER);
        return 0;
    }
    if (program == argc) return report("expected an ELF program", ERROR_INVALID_PARAMETER);
    worker->program = open_readonly(argv[program], TRUE);
    if (worker->program == INVALID_HANDLE_VALUE) return report("open ELF", GetLastError());
    if (guest_name) argv[program] = guest_name;
    for (int index = program; index < argc; ++index)
        if (!list_add(&request->arguments, windows_utf8_from_wide(argv[index])))
            return report("guest argument has no UTF-8 form", ERROR_NO_UNICODE_TRANSLATION);
    if (request->interpreter_path) worker->interpreter_path = request->interpreter_path;
    if (request->replacement_path) worker->replacement_path = request->replacement_path;
    worker->argc = request->arguments.count;
    worker->argv = request->arguments.items;
    worker->envc = request->environment.count;
    worker->environment = request->environment.items;
    return 0;
}

// Starts the worker as run_sandbox does, but without a sandbox: this executable, in no
// AppContainer. For --sandbox=none, and for every run of the engine-test build.
static int run_unsandboxed(const Launch *launch) {
    wchar_t program[ARGUMENT_LIMIT];
    DWORD count = GetModuleFileNameW(NULL, program, ARGUMENT_LIMIT);
    if (!count || count == ARGUMENT_LIMIT) return report("locate launcher executable", GetLastError());
    return launch_worker(NULL, NULL, program, launch, NULL);
}

int wmain(int argc, wchar_t **argv) {
    if (argc >= 2 && !wcscmp(argv[1], L"--fork")) return fork_worker(argc, argv);
    if (argc == 3 && !wcscmp(argv[1], L"audio") && !wcscmp(argv[2], L"devices"))
        return windows_audio_list_devices();
    if (argc == 6 && !wcscmp(argv[1], L"control") && !wcscmp(argv[3], L"audio-select"))
        return windows_control_select_audio(argv[2], argv[4], argv[5]);
    if ((argc == 4 || argc == 5) && !wcscmp(argv[1], L"control"))
        return windows_control_command(argv[2], argv[3], argc == 5 ? argv[4] : NULL);
    if (argc >= 2 && (!wcscmp(argv[1], L"--worker") || !wcscmp(argv[1], L"--probe")))
        return sandbox_worker(argc, argv);
    if (argc == 3 && !wcscmp(argv[1], L"check-isolation")) {
        if (probe_file(argv[2])) return report("unsandboxed control cannot read marker", ERROR_ACCESS_DENIED);
        return run_sandbox(NULL, argv[2]);
    }
    if (argc < 3 || wcscmp(argv[1], L"run")) {
        fputs(USAGE, stderr);
        return 2;
    }
    RunRequest request = {0};
    int result = parse_run(&request, argc, argv);
#ifdef ELF_RUNTIME_ENGINE_TEST
    if (!result) result = run_unsandboxed(&request.launch);
#else
    if (!result && request.launch.sandbox == SANDBOX_NONE) {
        fputs("elfrun: --sandbox=none: the worker runs without an AppContainer; the guest has this "
              "user's access to the host\n", stderr);
        fflush(stderr);
        result = run_unsandboxed(&request.launch);
    } else if (!result) {
        result = run_sandbox(&request.launch, NULL);
    }
#endif
    close_request(&request);
    return result;
}
