// The Windows instance broker (runtime/host/win32/broker.h, refactor/13-broker.md) in real processes:
// two instances, each a broker with one member, as the launcher makes them, without a sandbox.
//
// - A member imports a handle that a member of its own instance holds, and reads through it.
// - A member of the second instance names the first's member, by writing its Windows process id
//   into its own table as a hostile worker could: its broker refuses (-ESRCH), since that process
//   is not in its job; and the first instance's broker refuses the member itself (-EPERM), since
//   the member is not in its job either. No handle comes back.
//
// The program plays every part, by its arguments:
//   test_broker                                  the first instance's broker, and the test
//   test_broker member SECTION PIPE              its member: holds a file, imports from itself
//   test_broker broker2 PID HANDLE PIPE          the second instance's broker
//   test_broker intruder SECTION PIPE PID HANDLE PIPE1
//                                                its member, which asks its own broker
//   test_broker direct SECTION PIPE1 FORGED HANDLE
//                                                the intruder's child, which asks the first broker
// Exit status 0 means it passed.

#include "host/win32/broker.h"
#include "host/win32/children.h"
#include "core/linux_errno.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

static const KernelBlockHooks no_block = {0};

static HANDLE handle_from(const char *text) { return (HANDLE)(uintptr_t)strtoull(text, NULL, 10); }

// This process joins the instance whose table is in `section` and whose broker answers at `pipe`,
// as a guest process of its own.
// `local` is zeroed first: kernel_local_instance_init takes an instance's local state zeroed, as
// fresh memory is (its tables of shared descriptions and tmpfs rights views are empty so).
static void join(KernelLocalInstance *local, const char *section, const char *pipe) {
    memset(local, 0, sizeof(*local));
    if (windows_process_table_open(local, handle_from(section), &no_block) || windows_broker_join(pipe)) {
        fprintf(stderr, "cannot join the instance\n");
        exit(2);
    }
    local->instance.import_handle = windows_broker_import;
    int32_t pid = kernel_ptable_add_process(&local->processes, 0, 0, 17, GetCurrentProcessId(), 0, "member");
    local->processes.self = pid;
}

// Starts this program with `arguments`: as a member of this process's instance, or as a plain
// child. Returns its process handle, or NULL.
static HANDLE start(const wchar_t *arguments, int member) {
    wchar_t program[MAX_PATH], command[1024];
    GetModuleFileNameW(NULL, program, MAX_PATH);
    swprintf(command, 1024, L"\"%ls\" %ls", program, arguments);
    STARTUPINFOW startup = {.cb = sizeof(startup)};
    PROCESS_INFORMATION child;
    if (!CreateProcessW(program, command, NULL, NULL, TRUE, CREATE_SUSPENDED, NULL, NULL, &startup, &child)) return NULL;
    if (member && windows_broker_admit(child.hProcess)) {
        TerminateProcess(child.hProcess, 91);
        CloseHandle(child.hThread);
        CloseHandle(child.hProcess);
        return NULL;
    }
    ResumeThread(child.hThread);
    CloseHandle(child.hThread);
    return child.hProcess;
}

static DWORD finish(HANDLE process) {
    DWORD code = 90;
    if (!process) return code;
    WaitForSingleObject(process, INFINITE);
    GetExitCodeProcess(process, &code);
    CloseHandle(process);
    return code;
}

static void pipe_name(wchar_t out[128]) { swprintf(out, 128, L"%hs", windows_broker_name()); }

// What the first instance's member tells the test: itself, and the file it holds.
typedef struct {
    DWORD pid;
    int32_t result;
    uint64_t file;
} Report;

// A member that holds a file at an offset and imports it from itself, through its broker: the
// import reaches the same open file. It reports, and holds the file until told to end.
static int member(const char *section, const char *pipe, const char *report, const char *done) {
    KernelLocalInstance local;
    join(&local, section, pipe);
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(NULL, path, MAX_PATH);
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    LARGE_INTEGER offset = {.QuadPart = 2}, moved;
    int result = 0;
    int64_t imported = -1;
    if (file == INVALID_HANDLE_VALUE || !SetFilePointerEx(file, offset, NULL, FILE_BEGIN)) result = 10;
    else if (local.instance.import_handle(&local.instance, local.processes.self, (int64_t)(uintptr_t)file, &imported) ||
             (HANDLE)(uintptr_t)imported == file)
        result = 11;
    else if (!SetFilePointerEx((HANDLE)(uintptr_t)imported, (LARGE_INTEGER){0}, &moved, FILE_CURRENT) ||
             moved.QuadPart != 2)
        result = 12; // not the same open file
    else if (local.instance.import_handle(&local.instance, 4242, (int64_t)(uintptr_t)file, &imported) !=
             -LINUX_ESRCH)
        result = 13;
    Report message = {GetCurrentProcessId(), result, (uint64_t)(uintptr_t)file};
    DWORD bytes;
    char byte;
    if (!WriteFile(handle_from(report), &message, sizeof(message), &bytes, NULL)) return 14;
    ReadFile(handle_from(done), &byte, 1, &bytes, NULL);
    return result;
}

// The second instance: its own broker, which is not in the first instance's job, and its member.
static int second_broker(const char *victim, const char *handle, const char *first_pipe) {
    if (windows_broker_open(NULL)) return 20;
    wchar_t arguments[512], pipe[128];
    pipe_name(pipe);
    swprintf(arguments, 512, L"intruder %llu %ls %hs %hs %hs",
             (unsigned long long)(uintptr_t)windows_broker_section(), pipe, victim, handle, first_pipe);
    return (int)finish(start(arguments, 1));
}

static int intruder(const char *section, const char *pipe, const char *victim, const char *handle,
                    const char *first_pipe) {
    KernelLocalInstance local;
    join(&local, section, pipe);
    // A forged record: the first instance's member under a pid of this instance.
    int32_t forged = kernel_ptable_add_process(&local.processes, 0, local.processes.self, 17, strtoll(victim, NULL, 10),
                                               0, "forged");
    int64_t out = -1;
    int error = local.instance.import_handle(&local.instance, forged, strtoll(handle, NULL, 10), &out);
    if (error != -LINUX_ESRCH || out != -1) return 30;
    // The first instance's broker, asked directly by a member of this instance (a child of this
    // one, and so in this instance's job), which names the forged record.
    wchar_t arguments[512];
    swprintf(arguments, 512, L"direct %hs %hs %ld %hs", section, first_pipe, (long)forged, handle);
    return (int)finish(start(arguments, 0));
}

static int direct(const char *section, const char *first_pipe, const char *forged, const char *handle) {
    KernelLocalInstance local;
    join(&local, section, first_pipe);
    int64_t out = -1;
    int error = local.instance.import_handle(&local.instance, (int32_t)strtol(forged, NULL, 10),
                                             strtoll(handle, NULL, 10), &out);
    return error == -LINUX_EPERM && out == -1 ? 0 : 40;
}

int main(int argc, char **argv) {
    if (argc == 6 && !strcmp(argv[1], "member")) return member(argv[2], argv[3], argv[4], argv[5]);
    if (argc == 5 && !strcmp(argv[1], "broker2")) return second_broker(argv[2], argv[3], argv[4]);
    if (argc == 6 && !strcmp(argv[1], "direct")) return direct(argv[2], argv[3], argv[4], argv[5]);
    if (argc == 7 && !strcmp(argv[1], "intruder")) return intruder(argv[2], argv[3], argv[4], argv[5], argv[6]);
    DWORD error = windows_broker_open(NULL);
    SECURITY_ATTRIBUTES inherit = {sizeof(inherit), NULL, TRUE};
    HANDLE report[2], done[2];
    if (error || !CreatePipe(&report[0], &report[1], &inherit, 0) || !CreatePipe(&done[0], &done[1], &inherit, 0)) {
        printf("FAIL setup: 0x%lx\n", error ? error : GetLastError());
        return 1;
    }
    wchar_t arguments[512], pipe[128];
    pipe_name(pipe);
    swprintf(arguments, 512, L"member %llu %ls %llu %llu", (unsigned long long)(uintptr_t)windows_broker_section(),
             pipe, (unsigned long long)(uintptr_t)report[1], (unsigned long long)(uintptr_t)done[0]);
    HANDLE first = start(arguments, 1);
    Report told = {0, 15, 0};
    DWORD bytes;
    if (!first || !ReadFile(report[0], &told, sizeof(told), &bytes, NULL) || bytes != sizeof(told)) told.result = 16;
    DWORD second = 99;
    if (!told.result) {
        swprintf(arguments, 512, L"broker2 %lu %llu %ls", told.pid, (unsigned long long)told.file, pipe);
        second = finish(start(arguments, 0));
    }
    WriteFile(done[1], "x", 1, &bytes, NULL);
    DWORD code = finish(first);
    int passed = !told.result && !code && !second;
    printf("%s (member %d/%lu, second instance %lu)\n", passed ? "PASSED" : "FAILED", told.result, code, second);
    return !passed;
}
