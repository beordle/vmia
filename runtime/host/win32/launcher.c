// The Windows host of the command line (core/instance/launch.h, refactor/31-cli.md): the process
// that is `vmia` starts an instance from a RunSpec here, as the instance's launcher and broker,
// and the same executable is every worker of the instance, by the internal arguments that only
// this file writes (--worker, --fork, --probe).

#include "worker_options.h"
#include "audio.h"
#include "audio_devices.h"
#include "control.h"
#include "handoff.h"
#include "terminal.h"
#include "shell_storage.h"
#include "broker.h"
#include "dir_fs.h"
#include "core/task/cred.h"
#include "fork.h"
#include "snapshot.h"
#include "snapshot_lazy.h"
#include "core/snapshot/preflight.h"
#include "host/win32/postcopy_tcp.h"
#include "core/snapshot/http_source.h"
#include "core/linux_errno.h"
#include "../../core/instance/launch.h"
#include "../../core/net/dns.h"
#include "../../core/net/egress.h"

#include <limits.h>
#include <locale.h>
#include <objbase.h>
#include <sddl.h>
#include <userenv.h>

#include <stdarg.h>
#include <stdio.h>
#include "core/task/clock.h"
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include "desktop_api.h"

enum { ARGUMENT_LIMIT = 32767 };

typedef struct {
    wchar_t value[ARGUMENT_LIMIT];
    size_t length;
} CommandLine;

// The sandbox the worker starts in (--sandbox): an AppContainer, the default, or none, which the
// caller asks for by name.
typedef enum { SANDBOX_APPCONTAINER, SANDBOX_NONE } SandboxMode;

// What `vmia run` starts: the worker's options, and the sandbox the worker runs in.
typedef struct {
    WindowsWorkerOptions worker;
    SandboxMode sandbox;
    WindowsShellStorage storage[2];
    unsigned storage_count;
    int network; // the AppContainer's network capabilities: unless the egress setting is deny and no port is published
    int audio;
    int audio_stats; // --debug shadow-stats: host audio reports its counters too
    WindowsSerialConfig serial;
    // The control channel of an instance with a name (control.h): the name, and the launcher's end
    // of the pipe that hands the first worker its commands. NULL: the instance has no name.
    WindowsControlName *name;
    HANDLE give;
} Launch;

static int report(const char *action, unsigned long error) {
    fprintf(stderr, "vmia: %s (0x%lx)\n", action, error);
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
    int length = swprintf(path, capacity, L"%ls\\vmia-worker.exe", *folder);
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

// Starts the worker in the AppContainer `sid` (NULL: in none, as --sandbox none and the engine-test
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
    HANDLE allowed[1 + 6 + WINDOWS_WORKER_MOUNTS + 3];
    size_t count = 0;
    if (launch) {
        const HANDLE named[] = {worker.rootfs, worker.instance, worker.snapshot, worker.control, worker.rootfs_upper,
                                worker.ready};
        allowed[count++] = options;
        for (size_t index = 0; index < sizeof(named) / sizeof(named[0]); ++index)
            if (named[index] != INVALID_HANDLE_VALUE) allowed[count++] = named[index];
        for (size_t index = 0; index < worker.mount_count; ++index) allowed[count++] = worker.mounts[index].root;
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
    SID_AND_ATTRIBUTES capabilities[4];
    if (sid && launch && launch->network) {
        for (size_t i = 0; i < 2 && !error; ++i) {
            DWORD size = sizeof(sid_storage[i]);
            if (!CreateWellKnownSid(network_types[i], NULL, sid_storage[i], &size)) error = GetLastError();
            capabilities[security.CapabilityCount++] = (SID_AND_ATTRIBUTES){sid_storage[i], SE_GROUP_ENABLED};
        }
    }
    if (sid && launch) {
        for (unsigned i = 0; i < launch->storage_count; ++i)
            capabilities[security.CapabilityCount++] = (SID_AND_ATTRIBUTES){(PSID)launch->storage[i].sid, SE_GROUP_ENABLED};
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
    // The AppContainer runtime needs its profile paths during CreateProcessW.
    // Supply only those paths and SystemRoot, never the launcher's environment.
    wchar_t environment[4 * MAX_PATH + 128] = {0};
    if (!error && sid) {
        wchar_t windows[MAX_PATH];
        UINT length = GetWindowsDirectoryW(windows, MAX_PATH);
        if (!length) error = GetLastError();
        else if (length >= MAX_PATH) error = ERROR_BUFFER_OVERFLOW;
        else {
            size_t capacity = sizeof(environment) / sizeof(environment[0]);
            int used = swprintf(environment, capacity,
                                L"LOCALAPPDATA=%ls\\AC%lcSystemRoot=%ls%lcTEMP=%ls\\AC\\Temp%lcTMP=%ls\\AC\\Temp",
                                folder, 0, windows, 0, folder, 0, folder);
            if (used < 0 || (size_t)used + 2 > capacity) error = ERROR_BUFFER_OVERFLOW;
        }
    }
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
            error = windows_broker_start_audio(launch->audio_stats);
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

// The instance's first worker, once it runs and the name is answered.
static HANDLE first_worker;

// `vmia stop`: the instance ends as it does when SIGKILL ends its first process. That one ends
// first, so that the clients it answers for vmia exec's processes hear that the instance ended,
// not that their processes were killed; then every other member.
static void stop_instance(void) {
    if (TerminateProcess(first_worker, 128 + 9)) WaitForSingleObject(first_worker, 5000);
    windows_broker_end(128 + 9);
}

// Starts answering the instance's name, now that `first`, its first worker, runs.
static int serve_control(const Launch *launch, HANDLE first) {
    if (!launch || !launch->name) return 0;
    first_worker = first;
    if (!windows_control_serve(launch->name, first, launch->give, stop_instance)) return 0;
    return report("start the control channel", GetLastError());
}

static int wait_worker(HANDLE process) {
    DWORD code = 125;
    if (WaitForSingleObject(process, INFINITE) != WAIT_OBJECT_0 || !GetExitCodeProcess(process, &code))
        code = report("wait for worker", GetLastError());
#ifdef VMIA_HANDOFF_PROFILE
    fprintf(stderr, "handoff worker-exit %lld\n", (long long)host_clock_monotonic_ns());
#endif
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
        } else if (worker.start.restore_url && !strncmp(worker.start.restore_url, "tcp://", 6)) {
            SnapshotPostCopySource *pc = calloc(1, sizeof(*pc));
            SnapshotSessionSource *sess_src = calloc(1, sizeof(*sess_src));
            SnapshotSource src;
            if (!pc || !sess_src || win32_postcopy_connect_tcp(worker.start.restore_url, &src, pc, NULL, 0) < 0) {
                if (pc) snapshot_postcopy_client_destroy(pc);
                free(pc); free(sess_src);
                return report("connect to postcopy snapshot server", ERROR_INVALID_DATA);
            }
            grouped = snapshot_session_read_source(&src, sess_src);
            if (grouped == 1) session = sess_src->session;
            snapshot_session_source_release(sess_src);
            snapshot_postcopy_client_destroy(pc);
            free(sess_src); free(pc);
            if (grouped < 0) return report("invalid or unsupported postcopy snapshot format", ERROR_INVALID_DATA);
        } else if (worker.start.restore_url) {
            SnapshotHttpSource *hsrc = calloc(1, sizeof(*hsrc));
            SnapshotSessionSource *sess_src = calloc(1, sizeof(*sess_src));
            SnapshotSource src;
            int allow_http = strncmp(worker.start.restore_url, "http://", 7) == 0;
            if (!hsrc || !sess_src || snapshot_source_http_init(&src, hsrc, NULL, worker.start.restore_url, allow_http) < 0) {
                if (hsrc) snapshot_source_http_destroy(hsrc);
                free(hsrc); free(sess_src);
                return report("open remote snapshot", ERROR_INVALID_DATA);
            }
            grouped = snapshot_session_read_source(&src, sess_src);
            if (grouped == 1) session = sess_src->session;
            snapshot_session_source_release(sess_src);
            snapshot_source_http_destroy(hsrc);
            free(sess_src); free(hsrc);
            if (grouped < 0) return report("invalid or unsupported remote snapshot format", ERROR_INVALID_DATA);
        }
        DWORD error = windows_broker_open_with_serial(sid, &launch->serial);
        if (error) return report("make the instance's broker", error);
        if ((error = windows_broker_set_egress(worker.start.egress))) return report("start the broker's dials", error);
        // The broker makes every proxied connection with the setting's credentials; the worker
        // routes by the setting and keeps none.
        if (worker.start.egress) kernel_egress_strip_credentials((char *)worker.start.egress);
        if (kernel_identity_setup(worker.start.user, worker.start.allow_setuid ? "1" : NULL))
            return report("invalid mount identity", ERROR_INVALID_PARAMETER);
        for (unsigned i = 0; i < worker.mount_count; ++i) {
            const WindowsWorkerMount *mount = &worker.mounts[i];
            if (!mount->brokered) continue;
            error = windows_broker_mount(i, mount->root, mount->read_only);
            if (error) return report("register broker mount", error);
        }
        worker.instance = windows_broker_section();
        worker.broker = windows_broker_name();
    }
    // Even a single standby worker needs the session barrier: all restored
    // threads must stay parked until the launcher receives the grant.
    int standby = worker.start.standby;
    worker.start.standby = false;
    if (standby && !grouped) {
        session = (SnapshotSession){.members = 1};
        grouped = 1;
    }
    if (!grouped) {
        HANDLE child;
        int error = spawn_worker(sid, folder, program, launch, &worker, probe, &child);
        if (error) return error;
        int status = serve_control(launch, child);
        if (status) TerminateProcess(child, 125);
        else status = wait_worker(child);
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
        if (i) {
            // The first member has the instance's control channel, says when it runs and publishes its ports.
            worker.control = worker.ready = INVALID_HANDLE_VALUE;
            worker.start.ready = false;
            worker.start.publish = (RunStrings){0};
        }
        status = spawn_worker(sid, folder, program, launch, &worker, probe, &children[i]);
        if (!status) status = wait_restorer(children[i], &checkpoint->member[i]);
        if (worker.start.trace) fprintf(stderr, "vmia: session member %u preparation status %d\n", i, status);
    }
    if (!status && standby && handoff_exchange("READY\n", 6, 'G')) status = 125;
    if (!status) {
        for (unsigned i = 0; i < SNAPSHOT_SESSION_OBJECT_LIMIT; ++i) {
            windows_broker_drop_lease((int64_t)checkpoint->descriptions[i].handle);
            for (unsigned end = 0; end < 2; ++end) windows_broker_drop_lease(checkpoint->pipes[i].lease[end]);
        }
        InterlockedExchange(&checkpoint->phase, WIN_CHECKPOINT_RUN);
        if (worker.start.trace) fputs("vmia: released the session\n", stderr);
        if (!(status = serve_control(launch, children[0]))) status = wait_worker(children[0]);
        else windows_broker_end(125);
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
    if (!windows_ole32()) return report("load COM for AppContainer", ERROR_MOD_NOT_FOUND);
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
    windows_ole32()->CoTaskMemFree(folder);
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

// ---- From a RunSpec (core/instance/launch.h) ------------------------------------------------------

static int fail(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    fputs("vmia: ", stderr);
    vfprintf(stderr, format, arguments);
    fputc('\n', stderr);
    va_end(arguments);
    return INSTANCE_FAILED;
}

static void close_handle(HANDLE handle) {
    if (handle && handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
}

// A host file or directory the worker inherits, by its UTF-8 path. INVALID_HANDLE_VALUE, with the
// Windows error as GetLastError gives it.
static HANDLE open_host(const char *path, int directory, WindowsShellStorage *storage, int brokered) {
    wchar_t *wide = windows_wide_from_utf8(path);
    if (!wide) {
        SetLastError(ERROR_NO_UNICODE_TRANSLATION);
        return INVALID_HANDLE_VALUE;
    }
    SECURITY_ATTRIBUTES security = {.nLength = sizeof(security), .bInheritHandle = TRUE};
    // A directory for host/win32/dir_fs.h.
    DWORD attributes = FILE_FLAG_BACKUP_SEMANTICS;
    if (storage || brokered) attributes |= FILE_FLAG_OPEN_REPARSE_POINT;
    HANDLE handle = directory
                        ? CreateFileW(wide, WINDOWS_DIR_FS_ROOT_ACCESS | (storage ? READ_CONTROL | WRITE_DAC : 0),
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      storage ? NULL : &security, OPEN_EXISTING, attributes, NULL)
                        : CreateFileW(wide, GENERIC_READ, FILE_SHARE_READ, &security, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD error = GetLastError();
    if (storage && handle != INVALID_HANDLE_VALUE) {
        // The inheritable copy has only the rights of a normal mount, never WRITE_DAC.
        HANDLE inherited = INVALID_HANDLE_VALUE;
        error = windows_shell_storage(handle, storage);
        if (!error && !DuplicateHandle(GetCurrentProcess(), handle, GetCurrentProcess(), &inherited,
                                       WINDOWS_DIR_FS_ROOT_ACCESS, TRUE, 0)) error = GetLastError();
        CloseHandle(handle);
        handle = error ? INVALID_HANDLE_VALUE : inherited;
    }
    free(wide);
    SetLastError(error);
    return handle;
}

// What an instance is started from, and what goes when it ended.
typedef struct {
    Launch launch;
    WindowsControlName name;
    RunStrings environment;
    char **caller; // the caller's environment in UTF-8
    char *egress, *dns, *remap;
} Request;

static void close_request(Request *request) {
    WindowsWorkerOptions *worker = &request->launch.worker;
    close_handle(worker->rootfs);
    close_handle(worker->rootfs_upper);
    for (size_t index = 0; index < worker->mount_count; ++index) close_handle(worker->mounts[index].root);
    close_handle(worker->snapshot);
    close_handle(worker->control);
    close_handle(worker->ready);
    windows_control_release(&request->name);
    close_handle(request->launch.give);
    free(request->environment.items);
    for (char **entry = request->caller; entry && *entry; ++entry) free(*entry);
    free(request->caller);
    if (request->egress) SecureZeroMemory(request->egress, strlen(request->egress)); // it may hold credentials
    free(request->egress);
    free(request->dns);
    free(request->remap);
}

// The caller's environment as "NAME=VALUE" strings in UTF-8, ended by NULL: without the entries
// whose names start with "=" (the current directories of the Windows drives), and without those
// that have no UTF-8 form. NULL when memory runs out.
// Windows consoles normally supply no TERM. Our interactive bridge enables
// VT sequences. Supply that capability only for a PTY, before explicit -e.
static char **caller_environment(bool tty) {
    wchar_t *block = GetEnvironmentStringsW();
    if (!block) return NULL;
    size_t count = 0;
    for (const wchar_t *entry = block; *entry; entry += wcslen(entry) + 1) ++count;
    char **environment = calloc(count + 1 + tty, sizeof(*environment));
    size_t used = 0;
    for (const wchar_t *entry = block; environment && *entry; entry += wcslen(entry) + 1) {
        if (entry[0] == L'=' || !(environment[used] = windows_utf8_from_wide(entry))) continue;
        if (!strncmp(environment[used], "TERM=", 5)) tty = false;
        ++used;
    }
    if (environment && tty) environment[used] = windows_utf8_from_wide(L"TERM=xterm-256color");
    FreeEnvironmentStringsW(block);
    return environment;
}

// Only automatic shell storage gets a capability. The broker handles path
// operations on explicit AppContainer mounts. The worker keeps the directory
// handle for listings, path descriptions and passing the mount on to children.
static int add_mount(WindowsWorkerOptions *worker, const RunMount *mount, WindowsShellStorage *storage, int brokered) {
    if (worker->mount_count == WINDOWS_WORKER_MOUNTS)
        return fail("an instance takes at most %d host directories", (int)WINDOWS_WORKER_MOUNTS);
    HANDLE root = open_host(mount->host, 1, storage, brokered);
    if (root == INVALID_HANDLE_VALUE) return fail("cannot open the directory %s (0x%lx)", mount->host, GetLastError());
    worker->mounts[worker->mount_count++] = (WindowsWorkerMount){
        .guest_path = mount->guest, .root = root, .read_only = mount->read_only || mount->immutable,
        .immutable = mount->immutable, .brokered = brokered};
    return 0;
}

// The guest's root (WindowsWorkerOptions), as core puts it together (core/fs/root.h): a host
// directory, handed to the worker as the host directory at "/"; a rootfs pack; or, for the image
// `scratch` and a restore that names no root, nothing. --upper's directory takes what the guest
// changes of either of the first two.
static int set_root(WindowsWorkerOptions *worker, const RunSpec *spec, WindowsShellStorage *storage) {
    if (run_spec_empty_root(spec)) return 0;
    const RunMount *root = &spec->root;
    if (spec->root_kind == RUN_ROOT_DIRECTORY) {
        if (add_mount(worker, root, NULL, 0)) return -1;
    } else if (!strncmp(root->host, "http://", 7) || !strncmp(root->host, "https://", 8)) {
        worker->start.root_url = root->host;
        worker->rootfs_writable = !root->read_only;
    } else if ((worker->rootfs = open_host(root->host, 0, NULL, 0)) == INVALID_HANDLE_VALUE) {
        return fail("cannot open the rootfs pack %s (0x%lx)", root->host, GetLastError());
    } else {
        worker->rootfs_writable = !root->read_only;
    }
    if (spec->upper && (worker->rootfs_upper = open_host(spec->upper, 1, storage, 0)) == INVALID_HANDLE_VALUE)
        return fail("cannot open the upper directory %s (0x%lx)", spec->upper, GetLastError());
    return 0;
}

// The DNS rules for the worker (--dns): the rules themselves, or, for rules:FILE, the file's text,
// which the worker cannot open from its sandbox.
static int set_dns(Request *request, const char *setting) {
    const char *path = kernel_dns_rules_file(setting);
    if (!path) {
        request->launch.worker.start.dns = setting;
        return 0;
    }
    HANDLE file = open_host(path, 0, NULL, 0);
    if (file == INVALID_HANDLE_VALUE) return fail("--dns: cannot open the rules file %s (0x%lx)", path, GetLastError());
    DWORD read = 0, error = ERROR_SUCCESS;
    if (!(request->dns = malloc(KERNEL_DNS_RULES_FILE_MAX + 2))) error = ERROR_NOT_ENOUGH_MEMORY;
    else if (!ReadFile(file, request->dns, KERNEL_DNS_RULES_FILE_MAX + 1, &read, NULL)) error = GetLastError();
    CloseHandle(file);
    if (error) return fail("--dns: cannot read the rules file %s (0x%lx)", path, error);
    const char *wrong = kernel_dns_rules_file_wrong(request->dns, read);
    if (wrong) return fail("--dns: cannot read the rules file %s: %s", path, wrong);
    request->dns[read] = 0;
    request->launch.worker.start.dns = request->dns;
    return 0;
}

// The egress setting (--egress), and with it the AppContainer's network capabilities, which the
// setting decides (kernel_egress_reaches_outside), as it does on every host: the guest reaches the
// network directly unless told otherwise, and deny keeps the worker off it as well, but for the
// ports it publishes (-p), which host clients connect to. A restore without --egress keeps the
// snapshot's setting, which the worker applies.
static int set_egress(Request *request, const char *setting, int publishes) {
    if (setting && !(request->egress = _strdup(setting))) return fail("out of memory");
    request->launch.worker.start.egress = request->egress;
    KernelEgressConfig egress;
    const char *message = kernel_egress_parse(request->egress, &egress);
    if (message) return fail("--egress: %s", message);
    request->launch.network = kernel_egress_reaches_outside(&egress) || publishes;
    SecureZeroMemory(&egress.proxy, sizeof(egress.proxy));
    return 0;
}

static int set_serials(Launch *launch, const RunSpec *spec) {
    for (size_t index = 0; index < spec->serial_count; ++index) {
        wchar_t *host = windows_wide_from_utf8(spec->serials[index].host);
        wchar_t *guest = windows_wide_from_utf8(spec->serials[index].guest);
        DWORD failure = host && guest ? windows_serial_authorize(&launch->serial, host, guest)
                                      : ERROR_NO_UNICODE_TRANSLATION;
        free(host);
        free(guest);
        if (failure)
            return fail("--serial %s %s: cannot give the instance the port (0x%lx)", spec->serials[index].host,
                        spec->serials[index].guest, failure);
    }
    return 0;
}

// Fills `request` from the specification. Returns 0, or the status to exit with.
static int read_spec(const RunSpec *spec, Request *request) {
    Launch *launch = &request->launch;
    WindowsWorkerOptions *worker = &launch->worker;
    *worker = (WindowsWorkerOptions){
        .rootfs = INVALID_HANDLE_VALUE, .rootfs_upper = INVALID_HANDLE_VALUE, .instance = INVALID_HANDLE_VALUE,
        .snapshot = INVALID_HANDLE_VALUE, .control = INVALID_HANDLE_VALUE, .ready = INVALID_HANDLE_VALUE,
    };
    request->name = (WindowsControlName){.pipe = INVALID_HANDLE_VALUE, .record = INVALID_HANDLE_VALUE};
    launch->give = INVALID_HANDLE_VALUE;
    launch->sandbox =
        (spec->unsafe || !strcmp(run_spec_sandbox(spec, &instance_host), "none")) ? SANDBOX_NONE : SANDBOX_APPCONTAINER;
    // The instance's settings; the worker checks the ids (kernel_identity_setup), the instruction
    // policy (x86_shadow_configure), the CPU against its own architecture's baselines and each port
    // (kernel_loopback_parse_publish).
    worker_start_of_instance(spec, &worker->start);
    worker->start.publish = spec->publish;
    worker->start.cwd = spec->cwd;
    worker->start.user = spec->user;
    launch->audio = spec->audio;
    launch->audio_stats = debug_option("shadow-stats") != NULL;

    int sandboxed = launch->sandbox == SANDBOX_APPCONTAINER;
    WindowsShellStorage *upper = spec->managed_upper && sandboxed ? &launch->storage[launch->storage_count++] : NULL;
    int error = set_root(worker, spec, upper);
    for (size_t index = 0; !error && index < spec->mount_count; ++index) {
        const RunMount *mount = &spec->mounts[index];
        WindowsShellStorage *home = NULL;
        int managed = spec->managed_home && !strcmp(mount->guest, "/root");
        if (managed && sandboxed) {
            if (launch->storage_count >= 2) return fail("duplicate managed home directory");
            home = &launch->storage[launch->storage_count++];
        }
        error = add_mount(worker, mount, home, sandboxed && !home);
        if (!error) worker->mounts[worker->mount_count - 1].project = !managed;
    }
    if (!error) error = set_serials(launch, spec);
    if (!error) error = set_egress(request, spec->egress, spec->publish.count != 0);
    if (!error && spec->dns) error = set_dns(request, spec->dns);
    if (!error && run_spec_remap(spec, &request->remap)) error = fail("out of memory");
    if (error) return error;
    worker->start.remap = request->remap;
    for (size_t index = 0; launch->audio && index < worker->mount_count; ++index) {
        const char *mount = worker->mounts[index].guest_path;
        if (!strcmp(mount, "/") || !strcmp(mount, "/tmp") || !strcmp(mount, "/tmp/.vmia-audio") ||
            !strncmp(mount, "/tmp/.vmia-audio/", sizeof("/tmp/.vmia-audio/") - 1))
            return fail("--audio needs the instance's own /tmp, which %s is in the place of", mount);
    }

    const char *digest = spec->standby;
    char cut[65];
    if (spec->handoff) {
        // open_host grants FILE_SHARE_READ only. Pass this same handle and its
        // digest to every worker. No snapshot path is opened before PINNED.
        if (GetFileType(worker->rootfs) != FILE_TYPE_DISK) return fail("handoff: expected local pack");
        worker->start.pinned_pack = true;
        if (spec->restore) {
            SnapshotSource target;
            Win32SnapshotFileSource file;
            if (win32_snapshot_source_file_init(&target, &file, worker->rootfs) ||
                snapshot_pack_digest(&target, worker->pack_hash))
                return fail("handoff: cannot hash pinned root pack");
            if (digest && !strcmp(digest, "-")) {
                if (handoff_wait_cut(worker->pack_hash, cut)) return fail("handoff: missing standby snapshot digest");
                digest = cut;
            }
        }
    }
    if (spec->restore) {
        // The snapshot has the program, its arguments, its environment and its CPU.
        worker->start.restore = true;
        worker->start.restore_lazy = spec->restore_lazy;
        worker->start.standby = spec->standby != NULL;
        worker->start.cpu = NULL;
        if (strncmp(spec->restore, "http://", 7) == 0 || strncmp(spec->restore, "https://", 8) == 0 ||
            strncmp(spec->restore, "tcp://", 6) == 0) {
            worker->start.restore_url = spec->restore;
            worker->snapshot = INVALID_HANDLE_VALUE;
        } else if ((worker->snapshot = open_host(spec->restore, 0, NULL, 0)) == INVALID_HANDLE_VALUE) {
            return fail("cannot open the snapshot %s (0x%lx)", spec->restore, GetLastError());
        }
    } else {
        if (!(request->caller = caller_environment(spec->tty)) ||
            run_spec_environment(spec, request->caller, &request->environment))
            return fail("out of memory");
        worker->start.argv = spec->argv;
        worker->start.env = request->environment;
    }
    if (spec->handoff && spec->restore) {
        SnapshotSource src;
        Win32SnapshotFileSource file;
        if (GetFileType(worker->snapshot) != FILE_TYPE_DISK ||
            win32_snapshot_source_file_init(&src, &file, worker->snapshot))
            return fail("handoff: cannot pin local snapshot");
        const char *why = snapshot_handoff_check(&src, worker->pack_hash, spec->root.read_only, digest);
        if (why) return fail("handoff: %s", why);
    }
    if (spec->name) {
        char message[CONTROL_MESSAGE_BYTES];
        if (windows_control_listen(spec->state_dir, spec->name, &request->name, message, sizeof(message)))
            return fail("%s", message);
        if (windows_control_hand_pipe(&worker->control, &launch->give))
            return fail("cannot make the control channel (0x%lx)", GetLastError());
        launch->name = &request->name;
    }
    return 0;
}

// Starts the worker as run_sandbox does, but without a sandbox: this executable, in no
// AppContainer. For --sandbox none, and for every run of the engine-test build.
static int run_unsandboxed(const Launch *launch) {
    wchar_t program[ARGUMENT_LIMIT];
    DWORD count = GetModuleFileNameW(NULL, program, ARGUMENT_LIMIT);
    if (!count || count == ARGUMENT_LIMIT) return report("locate launcher executable", GetLastError());
    return launch_worker(NULL, NULL, program, launch, NULL);
}

// ---- vmia run -d (core/instance/launch.h) --------------------------------------------------------
//
// Windows has no fork: the process the instance stays with is a copy of this executable, started
// as `vmia.exe --detached READY NAME WORD...` with the words of this command line, out of the
// caller's console and process group, its standard input NUL and its output the log. READY is the
// inherited write end of a pipe that the first worker says it runs on (WindowsWorkerOptions.ready);
// NAME is the instance's, which the copy would otherwise choose anew (instance_detached_name).

// In the copy: what its role's words said. INVALID_HANDLE_VALUE and NULL elsewhere.
static struct {
    HANDLE ready;
    char *name;
} detached = {INVALID_HANDLE_VALUE, NULL};
// This command line's words, for the copy's.
static int command_count;
static wchar_t **command_words;

const char *instance_detached_name(void) { return detached.name; }

// What the copy wrote to the log, to this process's standard error.
static void show_log(HANDLE log) {
    char buffer[4096];
    DWORD count;
    if (SetFilePointer(log, 0, NULL, FILE_BEGIN) == INVALID_SET_FILE_POINTER) return;
    while (ReadFile(log, buffer, sizeof(buffer), &count, NULL) && count) fwrite(buffer, 1, count, stderr);
    fflush(stderr);
}

static int start_detached(const RunSpec *spec) {
    SECURITY_ATTRIBUTES inherit = {.nLength = sizeof(inherit), .bInheritHandle = TRUE};
    HANDLE wait_end = NULL, ready_end = NULL;
    if (!CreatePipe(&wait_end, &ready_end, &inherit, 0) || !SetHandleInformation(wait_end, HANDLE_FLAG_INHERIT, 0))
        return report("-d: make the pipe the instance says it runs on", GetLastError());
    wchar_t *path = windows_wide_from_utf8(spec->log), *name = windows_wide_from_utf8(spec->name);
    HANDLE log = path ? CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit,
                                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL)
                      : INVALID_HANDLE_VALUE;
    DWORD error = path && name ? ERROR_SUCCESS : ERROR_NO_UNICODE_TRANSLATION;
    if (!error && log == INVALID_HANDLE_VALUE) error = GetLastError();
    HANDLE empty = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, NULL);
    if (!error && empty == INVALID_HANDLE_VALUE) error = GetLastError();
    CommandLine *command = calloc(1, sizeof(*command));
    wchar_t program[ARGUMENT_LIMIT];
    DWORD length = GetModuleFileNameW(NULL, program, ARGUMENT_LIMIT);
    if (!error && (!length || length == ARGUMENT_LIMIT)) error = GetLastError();
    int ok = !error && command && quote(command, program) && quote(command, L"--detached") &&
             quote_handle(command, ready_end) && quote(command, name);
    for (int index = 1; ok && index < command_count; ++index) ok = quote(command, command_words[index]);
    if (!error && !ok) error = command ? ERROR_BUFFER_OVERFLOW : ERROR_NOT_ENOUGH_MEMORY;
    // It inherits these handles and no others.
    HANDLE allowed[] = {ready_end, log, empty};
    STARTUPINFOEXW startup = {.StartupInfo = {.cb = sizeof(startup), .dwFlags = STARTF_USESTDHANDLES,
                                              .hStdInput = empty, .hStdOutput = log, .hStdError = log}};
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &bytes);
    startup.lpAttributeList = !error ? malloc(bytes) : NULL;
    int initialized = startup.lpAttributeList && InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &bytes);
    if (!error && (!initialized || !UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                                          allowed, sizeof(allowed), NULL, NULL)))
        error = GetLastError();
    PROCESS_INFORMATION child = {0};
    DWORD flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT | DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP;
    if (!error) {
        // Out of the caller's job too, where it lets go (a terminal's job may end every process of it).
        if (!CreateProcessW(program, command->value, NULL, NULL, TRUE, flags | CREATE_BREAKAWAY_FROM_JOB, NULL, NULL,
                            &startup.StartupInfo, &child) &&
            !CreateProcessW(program, command->value, NULL, NULL, TRUE, flags, NULL, NULL, &startup.StartupInfo, &child))
            error = GetLastError();
    }
    if (initialized) DeleteProcThreadAttributeList(startup.lpAttributeList);
    free(startup.lpAttributeList);
    free(command);
    free(path);
    free(name);
    CloseHandle(ready_end);
    if (empty != INVALID_HANDLE_VALUE) CloseHandle(empty);
    int status = 0;
    if (error) {
        status = report("-d: start the instance's process", error);
    } else {
        CloseHandle(child.hThread);
        char byte;
        DWORD count = 0;
        if (ReadFile(wait_end, &byte, 1, &count, NULL) && count == 1) {
            printf("%s\n", spec->name);
        } else {
            // It ended, or every process that held the pipe did, before it ran.
            DWORD code = INSTANCE_FAILED;
            WaitForSingleObject(child.hProcess, INFINITE);
            GetExitCodeProcess(child.hProcess, &code);
            show_log(log);
            status = code ? (int)code : INSTANCE_FAILED;
        }
        CloseHandle(child.hProcess);
    }
    CloseHandle(wait_end);
    if (log != INVALID_HANDLE_VALUE) CloseHandle(log);
    return status;
}

// The guest PTY handles echo, line editing and signals. Change only real console
// streams, in the caller, so a worker failure still restores the original modes.
typedef struct {
    HANDLE input, output;
    DWORD in_mode, out_mode;
    UINT in_cp, out_cp;
} ConsoleMode;

static void enter_console(ConsoleMode *saved, HANDLE input, HANDLE output, bool interactive) {
    if (GetConsoleMode(output, &saved->out_mode)) {
        saved->out_cp = GetConsoleOutputCP();
        if (saved->out_cp) SetConsoleOutputCP(CP_UTF8);
        DWORD mode = saved->out_mode | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING;
        if (SetConsoleMode(output, mode)) saved->output = output;
    }
    if (interactive && GetConsoleMode(input, &saved->in_mode)) {
        saved->in_cp = GetConsoleCP();
        if (saved->in_cp) SetConsoleCP(CP_UTF8);
        DWORD mode = saved->in_mode & ~(DWORD)(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT);
        if (SetConsoleMode(input, mode | ENABLE_VIRTUAL_TERMINAL_INPUT)) saved->input = input;
    }
}

static void leave_console(const ConsoleMode *saved) {
    if (saved->input) SetConsoleMode(saved->input, saved->in_mode);
    if (saved->output) SetConsoleMode(saved->output, saved->out_mode);
    if (saved->in_cp) SetConsoleCP(saved->in_cp);
    if (saved->out_cp) SetConsoleOutputCP(saved->out_cp);
}

int instance_run(const RunSpec *spec) {
    if (spec->engine && strcmp(spec->engine, "hv") == 0) {
        fputs("vmia: --engine hv is only supported on macOS Apple Silicon\n", stderr);
        return INSTANCE_FAILED;
    }
    if (spec->detach && detached.ready == INVALID_HANDLE_VALUE) return start_detached(spec);
    Request request = {0};
    int result = read_spec(spec, &request);
    // The copy -d started: its first worker says when it runs.
    if (!result && detached.ready != INVALID_HANDLE_VALUE &&
        !DuplicateHandle(GetCurrentProcess(), detached.ready, GetCurrentProcess(), &request.launch.worker.ready, 0, TRUE,
                         DUPLICATE_SAME_ACCESS))
        result = report("-d: hand the worker its pipe", GetLastError());
    ConsoleMode console = {0};
    if (!result && spec->tty)
        enter_console(&console, GetStdHandle(STD_INPUT_HANDLE), GetStdHandle(STD_OUTPUT_HANDLE), spec->interactive);
    if (!result) request.launch.worker.start.ready = request.launch.worker.ready != INVALID_HANDLE_VALUE;
#ifdef ELF_RUNTIME_ENGINE_TEST
    if (!result) result = run_unsandboxed(&request.launch);
#else
    if (!result && request.launch.sandbox == SANDBOX_NONE) {
        fputs("vmia: --sandbox none: the worker runs without an AppContainer; the guest has this "
              "user's access to the host\n", stderr);
        fflush(stderr);
        result = run_unsandboxed(&request.launch);
    } else if (!result) {
        result = run_sandbox(&request.launch, NULL);
    }
#endif
    leave_console(&console);
    close_request(&request);
    return result;
}

int instance_request(const char *state_dir, const char *name, const char *command, const char *file, char *message,
                     size_t capacity) {
    return windows_control_request(state_dir, name, command, file, message, capacity);
}

int instance_list(const char *state_dir, void (*each)(void *context, const InstanceListed *listed), void *context) {
    return windows_control_list(state_dir, each, context);
}

// vmia exec (refactor/31-cli.md, section 5.1): the request and this process's standard handles go
// to the instance, whose first worker starts the process and answers when it ends
// (windows_control_exec). The environment is made here, from the caller's in UTF-8, as
// instance_run makes the first process's.
int instance_exec(const char *state_dir, const char *name, const RunSpec *spec) {
    char **caller = caller_environment(spec->tty);
    RunStrings environment = {0};
    if (!caller || run_spec_environment(spec, caller, &environment)) {
        for (char **entry = caller; entry && *entry; ++entry) free(*entry);
        free(caller);
        return fail("cannot allocate the process's environment");
    }
    uint16_t tty_cols = 0, tty_rows = 0;
    if (spec->tty) {
        if (spec->tty_cols > 0 && spec->tty_rows > 0) {
            tty_cols = (uint16_t)spec->tty_cols;
            tty_rows = (uint16_t)spec->tty_rows;
        } else {
            CONSOLE_SCREEN_BUFFER_INFO csbi;
            if (GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &csbi)) {
                tty_cols = (uint16_t)(csbi.srWindow.Right - csbi.srWindow.Left + 1);
                tty_rows = (uint16_t)(csbi.srWindow.Bottom - csbi.srWindow.Top + 1);
            } else {
                tty_cols = 80;
                tty_rows = 24;
            }
        }
    }
    const ControlExec exec = {.argv = spec->argv.items, .argc = spec->argv.count, .env = environment.items,
                              .envc = environment.count, .cwd = spec->cwd, .user = spec->user,
                              .tty = spec->tty ? 1 : 0, .tty_cols = tty_cols, .tty_rows = tty_rows};
    unsigned char *request;
    size_t size;
    int error = kernel_control_exec_encode(&exec, &request, &size);
    free(environment.items);
    for (char **entry = caller; *entry; ++entry) free(*entry);
    free(caller);
    if (error) return fail("exec: %s", error == -LINUX_E2BIG ? "the arguments and environment are too long"
                                                             : "the request cannot be made");
    // Without -i/-t the process reads nothing: an empty standard input.
    bool take_stdin = spec->interactive || spec->tty;
    HANDLE input = take_stdin ? GetStdHandle(STD_INPUT_HANDLE)
                              : CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                                            OPEN_EXISTING, 0, NULL);
    if (!take_stdin && input == INVALID_HANDLE_VALUE) {
        free(request);
        return fail("exec: cannot open NUL (0x%lx)", GetLastError());
    }
    HANDLE stdout_h = GetStdHandle(STD_OUTPUT_HANDLE);
    ConsoleMode console = {0};
    if (spec->tty) enter_console(&console, input, stdout_h, spec->interactive);
    HANDLE streams[3] = {input, stdout_h, GetStdHandle(STD_ERROR_HANDLE)};
    char message[CONTROL_MESSAGE_BYTES + 64];
    int32_t status = 0;
    WindowsTerminal terminal = {0};
    DWORD terminal_error = spec->tty ? windows_terminal_start(&terminal, streams) : ERROR_SUCCESS;
    if (terminal_error) {
        leave_console(&console);
        free(request);
        return report("start exec terminal", terminal_error);
    }
    int result = windows_control_exec_request(state_dir, name, request, size, streams, &status, message, sizeof(message));
    if (spec->tty) {
        CloseHandle(streams[0]);
        CloseHandle(streams[1]);
        windows_terminal_finish(&terminal);
    }
    leave_console(&console);
    if (!take_stdin) CloseHandle(input);
    free(request);
    if (result == CONTROL_OK) return kernel_control_shell_status(status);
    return fail("%s", message);
}

int instance_list_devices(void) { return windows_audio_list_devices(); }

// The workers are this executable, which wmain dispatches before the command line's main.
int instance_role(int argc, char **argv) {
    (void)argc;
    (void)argv;
    return -1;
}

// %LOCALAPPDATA%\VMIA.
const char *instance_default_state_dir(char *buffer, size_t size) {
    wchar_t wide[MAX_PATH];
    DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", wide, MAX_PATH);
    char *local = length && length < MAX_PATH ? windows_utf8_from_wide(wide) : NULL;
    int written = local ? snprintf(buffer, size, "%s\\VMIA", local) : -1;
    free(local);
    return written > 0 && (size_t)written < size ? buffer : NULL;
}

// ---- The executable's roles -------------------------------------------------------------------------

int main(int argc, char **argv); // cli/main.c: the command line, in UTF-8

// The caller's variable `name` for the C library's getenv, in UTF-8.
static void utf8_variable(const wchar_t *name, const char *narrow) {
    DWORD capacity = GetEnvironmentVariableW(name, NULL, 0);
    wchar_t *value = capacity ? malloc(capacity * sizeof(*value)) : NULL;
    char *converted = value && GetEnvironmentVariableW(name, value, capacity) + 1 == capacity
                          ? windows_utf8_from_wide(value)
                          : NULL;
    if (converted) _putenv_s(narrow, converted);
    free(converted);
    free(value);
}

// With Explorer there is no parent shell to keep a failed first launch visible.
// Never read a redirected stream, or pause a command started in another shell.
static bool own_console(void) {
    DWORD mode, pid;
    return GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &mode) &&
           GetConsoleMode(GetStdHandle(STD_OUTPUT_HANDLE), &mode) &&
           GetConsoleMode(GetStdHandle(STD_ERROR_HANDLE), &mode) &&
           GetConsoleProcessList(&pid, 1) == 1 && pid == GetCurrentProcessId();
}

int wmain(int argc, wchar_t **argv) {
    // A worker of an instance, which only this file starts.
    if (argc >= 2 && !wcscmp(argv[1], L"--fork")) return fork_worker(argc, argv);
    if (argc >= 2 && (!wcscmp(argv[1], L"--worker") || !wcscmp(argv[1], L"--probe")))
        return sandbox_worker(argc, argv);
    // For the tests of the sandbox: that a worker in it cannot open the host file the caller can.
    if (argc == 3 && !wcscmp(argv[1], L"--check-isolation")) {
        if (probe_file(argv[2])) return report("unsandboxed control cannot read marker", ERROR_ACCESS_DENIED);
        return run_sandbox(NULL, argv[2]);
    }
    // The copy of `vmia run -d` (start_detached): its role's words, then the command's.
    if (argc >= 4 && !wcscmp(argv[1], L"--detached")) {
        if (!read_handle(argv[2], &detached.ready) || !(detached.name = windows_utf8_from_wide(argv[3])))
            return report("invalid detached arguments", ERROR_INVALID_PARAMETER);
        argv[3] = argv[0];
        argv += 3;
        argc -= 3;
    }
    command_count = argc;
    command_words = argv;
    // The command (cli/main.c), whose words are UTF-8 on every host.
    char **words = calloc((size_t)argc + 1, sizeof(*words));
    for (int index = 0; words && index < argc; ++index)
        if (!(words[index] = windows_utf8_from_wide(argv[index]))) {
            fprintf(stderr, "vmia: argument %d has no UTF-8 form\n", index);
            return 2;
        }
    if (!words) return report("read the command line", ERROR_NOT_ENOUGH_MEMORY);
    // The CLI uses UTF-8 paths, including for the CRT calls that reopen a
    // verified download and remove it. Console code pages only affect the TTY.
    setlocale(LC_CTYPE, ".UTF8");
    utf8_variable(L"VMIA_HOME", "VMIA_HOME");
    if (argc != 1 || !own_console()) return main(argc, words);

    UINT cp = GetConsoleOutputCP();
    if (cp) SetConsoleOutputCP(CP_UTF8);
    fputs("VMIA Linux shell   |   Tab completes paths   |   Type exit to close\n", stderr);
    int status = main(argc, words);
    if (status == INSTANCE_FAILED) {
        fputs("\nRun vmia.exe shell from PowerShell to retry. Press Enter to close.\n", stderr);
        wchar_t line[64];
        DWORD count;
        ReadConsoleW(GetStdHandle(STD_INPUT_HANDLE), line, 64, &count, NULL);
    }
    if (cp) SetConsoleOutputCP(cp);
    return status;
}
