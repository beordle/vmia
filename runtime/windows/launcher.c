#include "worker.h"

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
        input.elf == INVALID_HANDLE_VALUE || !read_handle(argv[3], &input.replacement) ||
        ((input.replacement == INVALID_HANDLE_VALUE) != (argv[4][0] == 0)) ||
        !read_handle(argv[5], &input.interpreter) ||
        ((input.interpreter == INVALID_HANDLE_VALUE) != (argv[6][0] == 0)) ||
        !read_handle(argv[7], &input.rootfs))
        return report("invalid worker arguments", ERROR_INVALID_PARAMETER);
    return windows_run_elf(input.elf, input.interpreter, argv[6], input.replacement, argv[4],
                           input.rootfs, (size_t)argc - 8, argv + 8);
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
                         const WorkerInput *input, int argc, wchar_t **argv) {
    CommandLine *command = calloc(1, sizeof(*command));
    if (!command) return report("allocate Windows command line", ERROR_NOT_ENOUGH_MEMORY);
    int ok = quote(command, program) && quote(command, input ? L"--worker" : L"--probe");
    if (ok && input)
        ok = quote_handle(command, input->elf) && quote_handle(command, input->replacement) &&
             quote(command, input->replacement_path) && quote_handle(command, input->interpreter) &&
             quote(command, input->interpreter_path) && quote_handle(command, input->rootfs);
    for (int index = 0; ok && index < argc; ++index) ok = quote(command, argv[index]);
    if (!ok) {
        free(command);
        return report("Windows command line is too long", ERROR_BUFFER_OVERFLOW);
    }

    STARTUPINFOEXW startup = {.StartupInfo.cb = sizeof(startup)};
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    HANDLE streams[3] = {0};
    const DWORD stream_names[3] = {STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE};
    HANDLE allowed[7];
    size_t count = 0;
    if (input) {
        allowed[count++] = input->elf;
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
    DWORD attributes = count ? 2 : 1;
    InitializeProcThreadAttributeList(NULL, attributes, 0, &bytes);
    startup.lpAttributeList = malloc(bytes);
    int initialized = 0;
    if (!error) {
        if (!startup.lpAttributeList) error = ERROR_NOT_ENOUGH_MEMORY;
        else if (!InitializeProcThreadAttributeList(startup.lpAttributeList, attributes, 0, &bytes))
            error = GetLastError();
        else initialized = 1;
    }
    if (!error && !UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES,
                                              &security, sizeof(security), NULL, NULL))
        error = GetLastError();
    if (!error && count &&
        !UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                   allowed, count * sizeof(*allowed), NULL, NULL))
        error = GetLastError();
    PROCESS_INFORMATION child;
    wchar_t environment[2] = {0};
    if (!error && !CreateProcessW(program, command->value, NULL, NULL, count != 0,
                                  EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT,
                                  environment, folder, &startup.StartupInfo, &child))
        error = GetLastError();
    if (initialized) DeleteProcThreadAttributeList(startup.lpAttributeList);
    free(startup.lpAttributeList);
    free(command);
    for (size_t index = 0; index < 3; ++index)
        if (streams[index]) CloseHandle(streams[index]);
    if (error) return report("launch worker in AppContainer", error);

    CloseHandle(child.hThread);
    DWORD code = 125;
    if (WaitForSingleObject(child.hProcess, INFINITE) != WAIT_OBJECT_0 ||
        !GetExitCodeProcess(child.hProcess, &code))
        code = report("wait for AppContainer worker", GetLastError());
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
        result = launch_worker(sid, folder, path, input, argc, argv);
        DeleteFileW(path);
    }
    CoTaskMemFree(folder);
    FreeSid(sid);
    DeleteAppContainerProfile(profile);
    return result;
}

// A fork child (windows/fork.h), which its parent worker started, in the parent's sandbox.
static int fork_worker(int argc, wchar_t **argv) {
#ifndef ELF_RUNTIME_ENGINE_TEST
    if (!in_appcontainer()) return report("worker requires an AppContainer token", ERROR_ACCESS_DENIED);
#endif
    HANDLE section;
    if (argc != 3 || !read_handle(argv[2], &section) || section == INVALID_HANDLE_VALUE)
        return report("invalid fork arguments", ERROR_INVALID_PARAMETER);
    return windows_run_fork(section);
}

int wmain(int argc, wchar_t **argv) {
    if (argc >= 2 && !wcscmp(argv[1], L"--fork")) return fork_worker(argc, argv);
    if (argc >= 2 && (!wcscmp(argv[1], L"--worker") || !wcscmp(argv[1], L"--probe")))
        return sandbox_worker(argc, argv);
    if (argc == 3 && !wcscmp(argv[1], L"check-isolation")) {
        if (probe_file(argv[2])) return report("unsandboxed control cannot read marker", ERROR_ACCESS_DENIED);
        return run_sandbox(NULL, 1, argv + 2);
    }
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
#ifdef ELF_RUNTIME_ENGINE_TEST
    return windows_run_elf(input.elf, input.interpreter, input.interpreter_path,
                           input.replacement, input.replacement_path,
                           input.rootfs, (size_t)argc - program, argv + program);
#else
    int result = run_sandbox(&input, argc - program, argv + program);
    CloseHandle(input.elf);
    if (input.replacement != INVALID_HANDLE_VALUE) CloseHandle(input.replacement);
    if (input.interpreter != INVALID_HANDLE_VALUE) CloseHandle(input.interpreter);
    if (input.rootfs != INVALID_HANDLE_VALUE) CloseHandle(input.rootfs);
    return result;
#endif
}
