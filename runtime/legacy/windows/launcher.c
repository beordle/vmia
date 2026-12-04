#include "worker.h"
#include "../core/dns.h"
#include "../core/egress.h"
#include "../core/timezone.h"
#ifdef VMIA_EMBED_ALPINE
#include "unix_pair.h"
#include "../bundle/payload.h"
#endif

#include <objbase.h>
#include <sddl.h>
#include <userenv.h>

#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

enum { ARGUMENT_LIMIT = 32767 };

typedef struct {
    wchar_t value[ARGUMENT_LIMIT];
    size_t length;
} CommandLine;

typedef struct {
    HANDLE elf, replacement, interpreter, rootfs;
    const wchar_t *replacement_path, *interpreter_path;
    int network;
} WorkerInput;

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

static int in_appcontainer(void) {
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return 0;
    DWORD enabled = 0, bytes = 0;
    BOOL ok = GetTokenInformation(token, TokenIsAppContainer, &enabled, sizeof(enabled), &bytes);
    CloseHandle(token);
    return ok && enabled;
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

static int sandbox_worker(int argc, wchar_t **argv) {
    if (!in_appcontainer()) return report("worker requires an AppContainer token", ERROR_ACCESS_DENIED);
    if (argc == 3 && !wcscmp(argv[1], L"--probe")) return probe_file(argv[2]);
    WorkerInput input;
    if (argc < 9 || wcscmp(argv[1], L"--worker") || !read_handle(argv[2], &input.elf) ||
        !read_handle(argv[3], &input.replacement) ||
        ((input.replacement == INVALID_HANDLE_VALUE) != (argv[4][0] == 0)) ||
        !read_handle(argv[5], &input.interpreter) ||
        ((input.interpreter == INVALID_HANDLE_VALUE) != (argv[6][0] == 0)) ||
        !read_handle(argv[7], &input.rootfs))
        return report("invalid worker arguments", ERROR_INVALID_PARAMETER);
    if (input.elf == INVALID_HANDLE_VALUE) {
#ifndef VMIA_EMBED_ALPINE
        return report("worker requires an ELF handle", ERROR_INVALID_PARAMETER);
#else
        if (input.replacement != INVALID_HANDLE_VALUE || input.interpreter != INVALID_HANDLE_VALUE ||
            input.rootfs != INVALID_HANDLE_VALUE)
            return report("embedded Alpine does not use external handles", ERROR_INVALID_PARAMETER);
#endif
    }
    return windows_run_elf(input.elf, input.interpreter, argv[6], input.replacement, argv[4],
                           input.rootfs, NULL, (size_t)argc - 8, argv + 8);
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

static int launch_worker(PSID sid, wchar_t *folder, wchar_t *program,
                         const WorkerInput *input, const wchar_t *desktop_home, int argc, wchar_t **argv) {
    CommandLine *command = calloc(1, sizeof(*command));
    if (!command) return report("allocate Windows command line", ERROR_NOT_ENOUGH_MEMORY);
    const wchar_t *mode = !sid ? L"--desktop-worker" : input ? L"--worker" : L"--probe";
    int ok = quote(command, program) && quote(command, mode);
    if (ok && input)
        ok = quote_handle(command, input->elf) && quote_handle(command, input->replacement) &&
             quote(command, input->replacement_path) && quote_handle(command, input->interpreter) &&
             quote(command, input->interpreter_path) && quote_handle(command, input->rootfs);
    if (ok && desktop_home) ok = quote(command, desktop_home);
    for (int index = 0; ok && index < argc; ++index) ok = quote(command, argv[index]);
    if (!ok) {
        free(command);
        return report("Windows command line is too long", ERROR_BUFFER_OVERFLOW);
    }

    STARTUPINFOEXW startup = {0};
    HANDLE streams[3] = {0};
    const DWORD stream_names[3] = {STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE};
    HANDLE allowed[7];
    size_t count = 0;
    if (input) {
        if (input->elf != INVALID_HANDLE_VALUE) allowed[count++] = input->elf;
        if (input->replacement != INVALID_HANDLE_VALUE) allowed[count++] = input->replacement;
        if (input->interpreter != INVALID_HANDLE_VALUE) allowed[count++] = input->interpreter;
        if (input->rootfs != INVALID_HANDLE_VALUE) allowed[count++] = input->rootfs;
    }
    DWORD error = ERROR_SUCCESS;
    for (size_t index = 0; index < 3 && !error; ++index) {
        error = duplicate_stream(stream_names[index], &streams[index]);
        if (!error && streams[index]) allowed[count++] = streams[index];
    }
    startup.StartupInfo.hStdInput = streams[0];
    startup.StartupInfo.hStdOutput = streams[1];
    startup.StartupInfo.hStdError = streams[2];
    if (sid || streams[0] || streams[1] || streams[2]) startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    SECURITY_CAPABILITIES security = {.AppContainerSid = sid};
    const WELL_KNOWN_SID_TYPE network_types[] = {
        WinCapabilityInternetClientServerSid, WinCapabilityPrivateNetworkClientServerSid,
    };
    DWORD sid_storage[2][(SECURITY_MAX_SID_SIZE + sizeof(DWORD) - 1) / sizeof(DWORD)];
    SID_AND_ATTRIBUTES capabilities[2];
    if (input && input->network) {
        for (size_t i = 0; i < 2 && !error; ++i) {
            DWORD size = sizeof(sid_storage[i]);
            if (!CreateWellKnownSid(network_types[i], NULL, sid_storage[i], &size)) error = GetLastError();
            capabilities[i] = (SID_AND_ATTRIBUTES){sid_storage[i], SE_GROUP_ENABLED};
        }
        security.Capabilities = capabilities;
        security.CapabilityCount = 2;
    }
    SIZE_T bytes = 0;
    DWORD attributes = (sid != NULL) + (count != 0);
    startup.StartupInfo.cb = attributes ? sizeof(startup) : sizeof(startup.StartupInfo);
    int initialized = 0;
    if (!error && attributes) {
        InitializeProcThreadAttributeList(NULL, attributes, 0, &bytes);
        startup.lpAttributeList = malloc(bytes);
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
    wchar_t environment[VMIA_TIMEZONE_SIZE + sizeof(VMIA_TIMEZONE_ENV "=") +
                        sizeof(VMIA_DNS_PORT_ENV "=65535") +
                        sizeof(VMIA_PROXY_WORKER_ENV "=") + VMIA_PROXY_URL_SIZE] = {0};
    wchar_t *next = environment;
    if (!error && desktop_home && vmia_dns_port()) {
        int length = swprintf(next, sizeof(VMIA_DNS_PORT_ENV "=65535"),
                              L"VMIA_INTERNAL_DNS_PORT=%u", (unsigned)vmia_dns_port());
        if (length < 0) error = ERROR_BAD_ENVIRONMENT;
        else next += length + 1;
    }
    if (!error && desktop_home && vmia_egress_proxy()) {
        int length = swprintf(next, sizeof(VMIA_PROXY_WORKER_ENV "=") + VMIA_PROXY_URL_SIZE,
                              L"VMIA_INTERNAL_PROXY=%hs", vmia_egress_proxy());
        if (length < 0) error = ERROR_BAD_ENVIRONMENT;
        else next += length + 1;
    }
    if (!error && desktop_home) {
        static const wchar_t prefix[] = L"VMIA_TZ=";
        const size_t prefix_length = sizeof(prefix) / sizeof(*prefix) - 1;
        DWORD length = GetEnvironmentVariableW(L"VMIA_TZ", next + prefix_length, VMIA_TIMEZONE_SIZE);
        if (length >= VMIA_TIMEZONE_SIZE) error = ERROR_BAD_ENVIRONMENT;
        else if (length) wmemcpy(next, prefix, prefix_length);
    }
    DWORD flags = CREATE_UNICODE_ENVIRONMENT | (attributes ? EXTENDED_STARTUPINFO_PRESENT : 0);
    if (!error && !CreateProcessW(program, command->value, NULL, NULL, count != 0, flags,
                                  environment, folder, &startup.StartupInfo, &child))
        error = GetLastError();
    if (initialized) DeleteProcThreadAttributeList(startup.lpAttributeList);
    free(startup.lpAttributeList);
    free(command);
    for (size_t index = 0; index < 3; ++index)
        if (streams[index]) CloseHandle(streams[index]);
    if (error) return report(sid ? "launch worker in AppContainer" : "launch desktop worker", error);

    CloseHandle(child.hThread);
    DWORD code = 125;
    if (WaitForSingleObject(child.hProcess, INFINITE) != WAIT_OBJECT_0 ||
        !GetExitCodeProcess(child.hProcess, &code))
        code = report("wait for worker", GetLastError());
    CloseHandle(child.hProcess);
    return (int)code;
}

static int run_sandbox(const WorkerInput *input, int argc, wchar_t **argv) {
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
        result = launch_worker(sid, folder, path, input, NULL, argc, argv);
        DeleteFileW(path);
    }
    CoTaskMemFree(folder);
    FreeSid(sid);
    DeleteAppContainerProfile(profile);
    return result;
}

static int run_guest(const WorkerInput *input, int argc, wchar_t **argv) {
#ifdef ELF_RUNTIME_ENGINE_TEST
    return windows_run_elf(input->elf, input->interpreter, input->interpreter_path,
                           input->replacement, input->replacement_path, input->rootfs, NULL, (size_t)argc, argv);
#else
    int result = run_sandbox(input, argc, argv);
    if (input->elf != INVALID_HANDLE_VALUE) CloseHandle(input->elf);
    if (input->replacement != INVALID_HANDLE_VALUE) CloseHandle(input->replacement);
    if (input->interpreter != INVALID_HANDLE_VALUE) CloseHandle(input->interpreter);
    if (input->rootfs != INVALID_HANDLE_VALUE) CloseHandle(input->rootfs);
    return result;
#endif
}

#ifdef VMIA_EMBED_ALPINE
static DWORD ensure_directory(const wchar_t *path) {
    if (CreateDirectoryW(path, NULL)) return ERROR_SUCCESS;
    DWORD error = GetLastError();
    if (error != ERROR_ALREADY_EXISTS) return error;
    DWORD attributes = GetFileAttributesW(path);
    if (attributes == INVALID_FILE_ATTRIBUTES) return GetLastError();
    return attributes & FILE_ATTRIBUTE_DIRECTORY ? ERROR_SUCCESS : ERROR_DIRECTORY;
}

static DWORD prepare_desktop_home(wchar_t path[ARGUMENT_LIMIT]) {
    wchar_t base[ARGUMENT_LIMIT];
    DWORD length = GetEnvironmentVariableW(L"VMIA_HOME", base, ARGUMENT_LIMIT);
    if (length >= ARGUMENT_LIMIT) return ERROR_BUFFER_OVERFLOW;
    if (!length) {
        length = GetEnvironmentVariableW(L"LOCALAPPDATA", base, ARGUMENT_LIMIT);
        if (!length) return ERROR_ENVVAR_NOT_FOUND;
        if (length + wcslen(L"\\VMIA") >= ARGUMENT_LIMIT) return ERROR_BUFFER_OVERFLOW;
        wcscpy(base + length, L"\\VMIA");
    }
    length = GetFullPathNameW(base, ARGUMENT_LIMIT, path, NULL);
    if (!length) return GetLastError();
    if (length + wcslen(L"\\home") >= ARGUMENT_LIMIT) return ERROR_BUFFER_OVERFLOW;
    DWORD error = ensure_directory(path);
    if (error) return error;
    wcscpy(path + length, path[length - 1] == L'\\' ? L"home" : L"\\home");
    return ensure_directory(path);
}

static int run_desktop(int argc, wchar_t **argv) {
    if (argc && !wcscmp(argv[0], L"--")) {
        --argc;
        ++argv;
    }
    wchar_t *shell[] = {L"/bin/sh", L"-i"};
    if (!argc) {
        DWORD console_mode;
        int interactive = GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &console_mode);
        argc = interactive ? 2 : 1;
        argv = shell;
    }
    wchar_t path[ARGUMENT_LIMIT];
    DWORD length = GetModuleFileNameW(NULL, path, ARGUMENT_LIMIT);
    if (!length || length == ARGUMENT_LIMIT) return report("locate launcher executable", GetLastError());
    wchar_t home[ARGUMENT_LIMIT];
    DWORD error = prepare_desktop_home(home);
    if (error) return report("prepare persistent /root", error);
    VmiaDns *dns;
    int dns_error = vmia_network_start(&dns);
    if (dns_error) return report("start instance networking (check proxy URL and DoH build support)", dns_error);
    int status = launch_worker(NULL, NULL, path, NULL, home, argc, argv);
    vmia_dns_stop(dns);
    return status;
}
#endif

int wmain(int argc, wchar_t **argv) {
    if (argc >= 2 && (!wcscmp(argv[1], L"--worker") || !wcscmp(argv[1], L"--probe")))
        return sandbox_worker(argc, argv);
    if (argc == 3 && !wcscmp(argv[1], L"check-isolation")) {
        if (probe_file(argv[2])) return report("unsandboxed control cannot read marker", ERROR_ACCESS_DENIED);
        return run_sandbox(NULL, 1, argv + 2);
    }
#ifdef VMIA_EMBED_ALPINE
    if (argc == 1) return run_desktop(0, NULL);
    if (!wcscmp(argv[1], L"--unix-fd-escrow")) {
        HANDLE controller;
        if (argc != 3 || !read_handle(argv[2], &controller) || controller == INVALID_HANDLE_VALUE)
            return 125;
        return windows_unix_escrow_run(controller);
    }
    if (!wcscmp(argv[1], L"compile")) {
        wchar_t path[ARGUMENT_LIMIT];
        DWORD length = GetModuleFileNameW(NULL, path, ARGUMENT_LIMIT);
        if (!length || length == ARGUMENT_LIMIT) return report("locate executable template", GetLastError());
        return vmia_compile(argc - 2, argv + 2, path);
    }
    if (!wcscmp(argv[1], L"--desktop-fork")) {
        HANDLE mapping, ready;
        if (argc != 4 || !read_handle(argv[2], &mapping) || !read_handle(argv[3], &ready) ||
            mapping == INVALID_HANDLE_VALUE || ready == INVALID_HANDLE_VALUE)
            return report("invalid desktop fork handles", ERROR_INVALID_PARAMETER);
        return windows_run_fork_child(mapping, ready);
    }
    if (!wcscmp(argv[1], L"--desktop-worker")) {
        if (argc < 4) return report("invalid desktop worker arguments", ERROR_INVALID_PARAMETER);
        return windows_run_elf(INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE, L"", INVALID_HANDLE_VALUE, L"",
                               INVALID_HANDLE_VALUE, argv[2], (size_t)argc - 3, argv + 3);
    }
    if (!wcscmp(argv[1], L"shell")) return run_desktop(argc - 2, argv + 2);
    if (argc == 2 && (!wcscmp(argv[1], L"--help") || !wcscmp(argv[1], L"-h"))) {
        puts("Usage: vmia.exe [shell [--] [PROGRAM [ARG...]]]\n"
             "       vmia.exe compile [--template VMIA_ELF_OR_EXE] --rootfs PAYLOAD -o NEW_FILE");
        return 0;
    }
#endif
    if (argc < 3 || wcscmp(argv[1], L"run")) {
        fputs("usage: elfrun run [--network] [--rootfs PACK] [--interp GUEST_PATH HOST_ELF] [--argv0 NAME] [--exec GUEST_PATH HOST_ELF] ELF [ARG...]\n", stderr);
        return 2;
    }
    int program = 2;
    WorkerInput input = {
        .replacement = INVALID_HANDLE_VALUE, .replacement_path = L"",
        .interpreter = INVALID_HANDLE_VALUE, .interpreter_path = L"",
        .rootfs = INVALID_HANDLE_VALUE,
    };
    wchar_t *guest_name = NULL;
    while (program < argc && argv[program][0] == L'-' && argv[program][1] == L'-') {
        const wchar_t *option = argv[program++];
        if (!wcscmp(option, L"--")) break;
        if (!wcscmp(option, L"--network")) {
            input.network = 1;
            continue;
        }
        if (!wcscmp(option, L"--argv0")) {
            if (guest_name || argc <= program) return report("expected one guest argv[0]", ERROR_INVALID_PARAMETER);
            guest_name = argv[program++];
            continue;
        }
        if (!wcscmp(option, L"--rootfs")) {
            if (input.rootfs != INVALID_HANDLE_VALUE || program == argc)
                return report("expected one rootfs pack", ERROR_INVALID_PARAMETER);
            input.rootfs = open_readonly(argv[program++], TRUE);
            if (input.rootfs == INVALID_HANDLE_VALUE) return report("open rootfs pack", GetLastError());
            continue;
        }
        int is_interpreter = !wcscmp(option, L"--interp");
        if (!is_interpreter && wcscmp(option, L"--exec"))
            return report("unrecognized run option", ERROR_INVALID_PARAMETER);
        HANDLE *handle = is_interpreter ? &input.interpreter : &input.replacement;
        const wchar_t **path = is_interpreter ? &input.interpreter_path : &input.replacement_path;
        if (*handle != INVALID_HANDLE_VALUE || argc - program < 2 || !argv[program][0])
            return report("expected a guest path and a host ELF", ERROR_INVALID_PARAMETER);
        *path = argv[program++];
        *handle = open_readonly(argv[program++], TRUE);
        if (*handle == INVALID_HANDLE_VALUE) return report("open extra ELF handle", GetLastError());
    }
    if (program == argc) return report("expected an ELF program", ERROR_INVALID_PARAMETER);
    input.elf = open_readonly(argv[program], TRUE);
    if (input.elf == INVALID_HANDLE_VALUE) {
        DWORD error = GetLastError();
        if (input.replacement != INVALID_HANDLE_VALUE) CloseHandle(input.replacement);
        if (input.interpreter != INVALID_HANDLE_VALUE) CloseHandle(input.interpreter);
        if (input.rootfs != INVALID_HANDLE_VALUE) CloseHandle(input.rootfs);
        return report("open ELF", error);
    }
    if (guest_name) argv[program] = guest_name;
    return run_guest(&input, argc - program, argv + program);
}
