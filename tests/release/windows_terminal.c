// Give VMIA an actual Windows console even in a service session. Drive two independent
// consoles so exec cannot accidentally read from or write to the original launcher.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    HPCON console;
    HANDLE input, output, process;
    char seen[16384];
    size_t used;
} Session;

static _Noreturn void fail(const char *why) {
    fprintf(stderr, "ConPTY: %s (Windows error %lu)\n", why, GetLastError());
    exit(1);
}

static void start(Session *s, wchar_t *command) {
    HANDLE in, out;
    if (!CreatePipe(&in, &s->input, NULL, 0) || !CreatePipe(&s->output, &out, NULL, 0)) fail("create pipes");
    if (FAILED(CreatePseudoConsole((COORD){91, 27}, in, out, 0, &s->console))) fail("create console");
    CloseHandle(in);
    CloseHandle(out);
    STARTUPINFOEXW si = {.StartupInfo.cb = sizeof(si)};
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &bytes);
    si.lpAttributeList = malloc(bytes);
    if (!si.lpAttributeList || !InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &bytes) ||
        !UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE,
                                   s->console, sizeof(s->console), NULL, NULL)) fail("attach console");
    PROCESS_INFORMATION child;
    if (!CreateProcessW(NULL, command, NULL, NULL, FALSE, EXTENDED_STARTUPINFO_PRESENT, NULL, NULL,
                        &si.StartupInfo, &child)) fail("start vmia");
    DeleteProcThreadAttributeList(si.lpAttributeList);
    free(si.lpAttributeList);
    CloseHandle(child.hThread);
    s->process = child.hProcess;
}

static void send_keys(Session *s, const char *keys) {
    DWORD n;
    if (!WriteFile(s->input, keys, (DWORD)strlen(keys), &n, NULL) || n != strlen(keys)) fail("send keys");
}

static void expect(Session *s, const char *marker) {
    if (strstr(s->seen, marker)) return;
    ULONGLONG until = GetTickCount64() + 12000;
    while (GetTickCount64() < until) {
        DWORD n;
        if (!PeekNamedPipe(s->output, NULL, 0, NULL, &n, NULL)) break;
        if (n) {
            if (n >= sizeof(s->seen) - s->used) fail("output overflow");
            if (!ReadFile(s->output, s->seen + s->used, n, &n, NULL)) break;
            s->used += n;
            s->seen[s->used] = 0;
            if (strstr(s->seen, marker)) {
                printf("observed %s\n", marker);
                return;
            }
        } else if (WaitForSingleObject(s->process, 10) == WAIT_OBJECT_0) break;
    }
    DWORD code = 0;
    GetExitCodeProcess(s->process, &code);
    fprintf(stderr, "waiting for %s, process status %lu, received [%s]\n", marker, code, s->seen);
    exit(1);
}

static void exercise(Session *s) {
    expect(s, "KEY_READY");
    expect(s, "SIZE=91x27");
    send_keys(s, "k");
    expect(s, "KEY_OK");
    send_keys(s, "\033[A\t");
    expect(s, "ARROW_TAB_OK");
    send_keys(s, "\xe4\xb8\xad\xe6\x96\x87");
    expect(s, "UTF8=\xe4\xb8\xad\xe6\x96\x87");
    send_keys(s, "\003");
    expect(s, "INT_OK");
    if (FAILED(ResizePseudoConsole(s->console, (COORD){103, 33}))) fail("resize");
    expect(s, "RESIZED=103x33");
}

static void finish(Session *s) {
    send_keys(s, "q");
    expect(s, "TTY_DONE");
    DWORD status;
    if (WaitForSingleObject(s->process, 10000) != WAIT_OBJECT_0 ||
        !GetExitCodeProcess(s->process, &status) || status) fail("guest exit");
    CloseHandle(s->process);
    CloseHandle(s->input);
    CloseHandle(s->output);
    ClosePseudoConsole(s->console);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    Session run = {0}, exec = {0};
    wchar_t first[] = L".\\vmia-windows-x86_64\\vmia.exe run -it --name term --root counter.pack /usr/bin/terminal";
    wchar_t second[] = L".\\vmia-windows-x86_64\\vmia.exe exec -it term /usr/bin/terminal";
    puts("run -it");
    start(&run, first);
    exercise(&run);
    puts("exec -it");
    start(&exec, second);
    exercise(&exec);
    finish(&exec);
    finish(&run);
    puts("ConPTY passed");
    return 0;
}
