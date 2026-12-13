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
    char seen[65536];
    size_t used;
} Session;

static _Noreturn void fail(const char *why) {
    fprintf(stderr, "ConPTY: %s (Windows error %lu)\n", why, GetLastError());
    exit(1);
}

// Run inside the pseudoconsole. The service's own standard streams may be
// redirected. Open the actual console, and compare its settings after VMIA exits.
static int client(wchar_t *command, int standalone) {
    SECURITY_ATTRIBUTES inherit = {.nLength = sizeof(inherit), .bInheritHandle = TRUE};
    DWORD access = GENERIC_READ | GENERIC_WRITE, share = FILE_SHARE_READ | FILE_SHARE_WRITE;
    HANDLE in = CreateFileW(L"CONIN$", access, share, &inherit, OPEN_EXISTING, 0, NULL);
    HANDLE out = CreateFileW(L"CONOUT$", access, share, &inherit, OPEN_EXISTING, 0, NULL);
    DWORD before_in, before_out, after_in = 0, after_out = 0;
    if (!GetConsoleMode(in, &before_in) || !GetConsoleMode(out, &before_out)) fail("inspect console");
    UINT in_cp = GetConsoleCP(), out_cp = GetConsoleOutputCP();
    STARTUPINFOW si = {.cb = sizeof(si), .dwFlags = STARTF_USESTDHANDLES,
                       .hStdInput = in, .hStdOutput = out, .hStdError = out};
    PROCESS_INFORMATION child;
    DWORD flags = standalone ? CREATE_SUSPENDED : 0;
    if (!CreateProcessW(NULL, command, NULL, NULL, TRUE, flags, NULL, NULL, &si, &child)) fail("start vmia");
    // For the Explorer case leave the new console to VMIA alone. It must
    // still inherit CONIN$ and CONOUT$, not the CI service's log pipes.
    if (standalone && (!FreeConsole() || ResumeThread(child.hThread) == (DWORD)-1)) fail("leave console");
    CloseHandle(child.hThread);
    DWORD status;
    if (WaitForSingleObject(child.hProcess, 90000) != WAIT_OBJECT_0 ||
        !GetExitCodeProcess(child.hProcess, &status)) fail("wait for vmia");
    CloseHandle(child.hProcess);
    if (standalone) return (int)status;
    if (!GetConsoleMode(in, &after_in) || !GetConsoleMode(out, &after_out) ||
        before_in != after_in || before_out != after_out || in_cp != GetConsoleCP() || out_cp != GetConsoleOutputCP()) {
        fprintf(stderr, "console changed in=%lx/%lx out=%lx/%lx cp=%u/%u -> %u/%u status=%lu\n",
                before_in, after_in, before_out, after_out, in_cp, out_cp, GetConsoleCP(), GetConsoleOutputCP(), status);
        return 1;
    }
    return (int)status;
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

static void expect_within(Session *s, const char *marker, DWORD timeout) {
    if (strstr(s->seen, marker)) return;
    ULONGLONG until = GetTickCount64() + timeout;
    int exited = 0;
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
        } else if (exited) {
            Sleep(10);
        } else if (WaitForSingleObject(s->process, 10) == WAIT_OBJECT_0) {
            // ConPTY may still have the last screen update queued.
            exited = 1;
            until = GetTickCount64() + 1000;
        }
    }
    DWORD code = 0;
    GetExitCodeProcess(s->process, &code);
    fprintf(stderr, "waiting for %s, process status %lu, received [%s]\n", marker, code, s->seen);
    exit(1);
}

static void expect(Session *s, const char *marker) {
    expect_within(s, marker, 12000);
}

// Use shell expansions so an echoed command cannot satisfy its own check.
static void editing(Session *s) {
    send_keys(s, "n=0\rn=$((n+1)); echo history=$n\r");
    expect(s, "history=1");
    send_keys(s, "\033[A\r");
    expect(s, "history=2");
    send_keys(s, "echo edXit\033[D\033[D\177-ok\005\r");
    expect(s, "ed-okit");
    send_keys(s, "echo bad\025echo good''line\r");
    expect(s, "goodline");
    // Let the foreground child signal readiness. Sending the next line
    // before ash has regained the terminal can lose it to a queue flush.
    send_keys(s, "PS1=NEXT''PROMPT; sh -c 'echo inter\"\"ruptible; sleep 30'\r");
    expect(s, "interruptible");
    send_keys(s, "\003");
    expect(s, "NEXTPROMPT");
    send_keys(s, "echo shell''alive\r");
    expect(s, "shellalive");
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

static int finish(Session *s, DWORD expected) {
    DWORD status;
    if (WaitForSingleObject(s->process, 10000) != WAIT_OBJECT_0 ||
        !GetExitCodeProcess(s->process, &status)) fail("guest exit");
    printf("terminal client exited with %lu (0x%lx)\n", status, status);
    if (status != expected) fprintf(stderr, "terminal output [%s]\n", s->seen);
    CloseHandle(s->process);
    CloseHandle(s->input);
    CloseHandle(s->output);
    ClosePseudoConsole(s->console);
    return status != expected;
}

// Drive the programs from the login shell with their normal configuration.
// Check on-disk edits and the restored PTY, not just the first frame.
static int fullscreen(const char *app) {
    Session sh = {0};
    wchar_t command[] = L".\\terminal.exe login";
    start(&sh, command);
    expect(&sh, "#");
    send_keys(&sh, "before=$(stty -g); echo terminal=$TERM\r");
    expect(&sh, "terminal=xterm-256color");
    if (!strcmp(app, "vim")) {
        send_keys(&sh, "echo VIM_''SEED > v.txt; vim v.txt && echo vim''done\r");
        expect(&sh, "VIM_SEED");
        // Let Vim redraw the dimensions on SIGWINCH instead of racing a
        // one-shot query against the console's asynchronous resize.
        send_keys(&sh, ":set laststatus=2 statusline=%{&columns}by%{&lines}\r");
        expect(&sh, "91by27");
        if (FAILED(ResizePseudoConsole(sh.console, (COORD){104, 32}))) fail("resize vim");
        expect(&sh, "104by32");
        send_keys(&sh, "A-saved\033:wq\r");
        expect(&sh, "vimdone");
        send_keys(&sh, "test \"$(cat v.txt)\" = VIM_SEED-saved && echo file''ok\r");
        expect(&sh, "fileok");
    } else if (!strcmp(app, "nano")) {
        send_keys(&sh, "echo NANO_''SEED > n.txt; nano n.txt && echo nano''done\r");
        expect(&sh, "NANO_SEED");
        if (FAILED(ResizePseudoConsole(sh.console, (COORD){103, 31}))) fail("resize nano");
        send_keys(&sh, "\005-saved\017");
        expect(&sh, "File Name to Write");
        send_keys(&sh, "\r");
        expect(&sh, "Wrote");
        send_keys(&sh, "\030");
        expect(&sh, "nanodone");
        send_keys(&sh, "test \"$(cat n.txt)\" = NANO_SEED-saved && echo file''ok\r");
        expect(&sh, "fileok");
    } else {
        send_keys(&sh, "top -d 1 && echo top''done\r");
        expect(&sh, "PID");
        expect(&sh, "COMMAND");
        if (FAILED(ResizePseudoConsole(sh.console, (COORD){108, 35}))) fail("resize top");
        sh.used = 0;
        sh.seen[0] = 0;
        expect(&sh, "PID");
        send_keys(&sh, "q");
        expect(&sh, "topdone");
    }
    send_keys(&sh, "test \"$(stty -g)\" = \"$before\" && echo restored''tty\r");
    expect(&sh, "restoredtty");
    send_keys(&sh, "exit 0\r");
    return finish(&sh, 0);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    wchar_t first[] = L".\\vmia-windows-x86_64\\vmia.exe run -it --name term --root counter.pack /usr/bin/terminal";
    wchar_t second[] = L".\\vmia-windows-x86_64\\vmia.exe exec -it term /usr/bin/terminal";
    wchar_t shell[] = L".\\vmia-windows-x86_64\\vmia.exe run -it --root alpine.pack -e PS1=VMIA_READY /bin/sh -i";
    wchar_t bare[] = L".\\vmia-windows-x86_64\\vmia.exe";
    wchar_t login[] = L".\\vmia-windows-x86_64\\vmia.exe shell";
    if (argc == 2) {
        if (!strcmp(argv[1], "vim") || !strcmp(argv[1], "nano") || !strcmp(argv[1], "top"))
            return fullscreen(argv[1]);
        if (!strcmp(argv[1], "alone")) return client(bare, 1);
        if (!strcmp(argv[1], "bare")) return client(bare, 0);
        if (!strcmp(argv[1], "setup-error")) {
            Session sh = {0};
            wchar_t command[] = L".\\terminal.exe alone";
            start(&sh, command);
            expect(&sh, "Press Enter to close");
            send_keys(&sh, "\r");
            return finish(&sh, 125);
        }
        if (!strcmp(argv[1], "first")) {
            Session sh = {0};
            wchar_t command[] = L".\\terminal.exe bare";
            start(&sh, command);
            expect_within(&sh, "downloading Alpine", 75000);
            expect_within(&sh, "verifying SHA-256", 75000);
            expect(&sh, "#");
            send_keys(&sh, "echo version=$(cat /etc/alpine-release)\r");
            expect(&sh, "version=3.21.3");
            send_keys(&sh, "echo home-ok > /root/vmia-note && echo saved''note\r");
            expect(&sh, "savednote");
            send_keys(&sh, "\004");
            if (finish(&sh, 0)) return 1;
            puts("No-argument first launch and Ctrl+D passed");
            return 0;
        }
        if (!strcmp(argv[1], "login")) return client(login, 0);
        if (!strcmp(argv[1], "default")) {
            Session sh = {0};
            wchar_t command[] = L".\\terminal.exe login";
            start(&sh, command);
            expect(&sh, "#");
            send_keys(&sh, "cat vmia-no\t\r");
            expect(&sh, "home-ok");
            send_keys(&sh, "exit 23\r");
            if (finish(&sh, 23)) return 1;
            puts("Default login shell reopened the saved home");
            return 0;
        }
        if (!strcmp(argv[1], "run")) return client(first, 0);
        if (!strcmp(argv[1], "exec")) return client(second, 0);
        if (!strcmp(argv[1], "shell")) return client(shell, 0);
        if (strcmp(argv[1], "alpine")) return 2;
        Session sh = {0};
        wchar_t command[] = L".\\terminal.exe shell";
        start(&sh, command);
        expect(&sh, "VMIA_READY");
        send_keys(&sh, "cat /etc/alpine-rel\t\r");
        expect(&sh, "3.21.3");
        editing(&sh);
        send_keys(&sh, "exit 37\r");
        if (finish(&sh, 37)) return 1;
        puts("Alpine interactive shell and filename completion passed");
        return 0;
    }
    Session run = {0}, exec = {0};
    wchar_t a[] = L".\\terminal.exe run", b[] = L".\\terminal.exe exec";
    puts("run -it");
    start(&run, a);
    exercise(&run);
    puts("exec -it");
    start(&exec, b);
    exercise(&exec);
    send_keys(&exec, "q");
    expect(&exec, "TTY_DONE");
    int failed = finish(&exec, 0);
    send_keys(&run, "q");
    expect(&run, "TTY_DONE");
    if (finish(&run, 0) || failed) return 1;
    puts("ConPTY passed");
    return 0;
}
