// vtrace_darwin: macOS ARM64e syscall tracer & LLDB/GDB remote debugger.
#include "vtrace.h"
#include "host/posix/record_file.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

VtraceState g_vtrace;

static void print_usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s [options] [--] PROGRAM [ARGS...]\n"
            "\n"
            "Options:\n"
            "  --engine MODE  Run with shadow (default) or experimental hv\n"
            "  --gdb PORT   Start a GDB/LLDB remote stub on 127.0.0.1:PORT\n"
            "  --record PATH  Write VMIA syscall events (HV only)\n"
            "  --session ID --audit-log PATH  Append attributed filesystem events in JSONL\n"
            "  -q, --quiet  Suppress syscall trace output\n"
            "  -h, --help   Show this help\n",
            prog);
}

static int resolve_program_path(const char *prog, char *out, size_t cap) {
    if (strchr(prog, '/')) {
        if (realpath(prog, out) != NULL) return 0;
        if (strlen(prog) + 1 > cap) return -1;
        strcpy(out, prog);
        return access(out, R_OK) == 0 ? 0 : -1;
    }
    const char *path_env = getenv("PATH");
    if (!path_env) path_env = "/usr/bin:/bin:/usr/sbin:/sbin";
    const char *p = path_env;
    while (*p) {
        const char *colon = strchr(p, ':');
        size_t dir_len = colon ? (size_t)(colon - p) : strlen(p);
        if (dir_len + 1 + strlen(prog) + 1 < cap) {
            memcpy(out, p, dir_len);
            out[dir_len] = '/';
            strcpy(out + dir_len + 1, prog);
            if (access(out, X_OK) == 0) {
                char resolved[PATH_MAX];
                if (realpath(out, resolved) != NULL && strlen(resolved) < cap) {
                    strcpy(out, resolved);
                }
                return 0;
            }
        }
        if (!colon) break;
        p = colon + 1;
    }
    return -1;
}

int main(int argc, char **argv, char **envp) {
    const char *record_path = NULL;
    memset(&g_vtrace, 0, sizeof(g_vtrace));
    g_vtrace.opts.trace_enabled = 1;
    g_vtrace.opts.trace_fd = STDERR_FILENO;

    int i = 1;
    const char *override_argv0 = NULL;
    while (i < argc) {
        if (strcmp(argv[i], "--") == 0) {
            i++;
            break;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "-q") == 0 || strcmp(argv[i], "--quiet") == 0) {
            g_vtrace.opts.quiet = 1;
            i++;
        } else if (!strcmp(argv[i], "--record") && i + 1 < argc) {
            record_path = argv[i + 1];
            i += 2;
        } else if (!strcmp(argv[i], "--session") || !strcmp(argv[i], "--audit-log")) {
            if (i + 1 >= argc) {
                print_usage(argv[0]);
                return 2;
            }
            if (!strcmp(argv[i], "--session")) g_vtrace.opts.session = argv[i + 1];
            else g_vtrace.opts.audit_path = argv[i + 1];
            i += 2;
        } else if (strcmp(argv[i], "--argv0") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "vtrace_darwin: --argv0 requires a value\n");
                return 2;
            }
            override_argv0 = argv[i + 1];
            i += 2;
        } else if (!strcmp(argv[i], "--engine")) {
            if (++i >= argc || (strcmp(argv[i], "shadow") && strcmp(argv[i], "hv"))) {
                fprintf(stderr, "vtrace_darwin: --engine requires shadow or hv\n");
                return 2;
            }
            g_vtrace.opts.use_hv = !strcmp(argv[i++], "hv");
        } else if (strcmp(argv[i], "--gdb") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "vtrace_darwin: --gdb requires a port number\n");
                return 2;
            }
            g_vtrace.opts.gdb_port = atoi(argv[i + 1]);
            if (g_vtrace.opts.gdb_port <= 0 || g_vtrace.opts.gdb_port > 65535) {
                fprintf(stderr, "vtrace_darwin: invalid --gdb port: %s\n", argv[i + 1]);
                return 2;
            }
            i += 2;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "vtrace_darwin: unknown option: %s\n", argv[i]);
            print_usage(argv[0]);
            return 2;
        } else {
            break;
        }
    }

    if (i >= argc) {
        print_usage(argv[0]);
        return 2;
    }

    if (g_vtrace.opts.use_hv && g_vtrace.opts.gdb_port) {
        fprintf(stderr, "vtrace_darwin: --gdb currently requires --engine shadow\n");
        return 2;
    }

    const char *session = g_vtrace.opts.session;
    const char *audit_path = g_vtrace.opts.audit_path;
    char absolute_log[PATH_MAX];
    if (session || audit_path) {
        if (!audit_path || !session || !*session || strlen(session) > 128 ||
            session[strspn(session, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.")]) {
            fprintf(stderr, "vtrace_darwin: --audit-log requires a --session ID of 1 to 128 letters, digits, '.', '_' or '-'\n");
            return 2;
        }
        if (vtrace_prepare_audit_log(audit_path, absolute_log)) {
            fprintf(stderr, "vtrace_darwin: cannot open audit log '%s' as a regular file\n", audit_path);
            return 1;
        }
        g_vtrace.opts.audit_path = absolute_log;
        g_vtrace.opts.quiet = 1; // The diagnostic trace previews write buffers.
    }

    char resolved[PATH_MAX];
    if (resolve_program_path(argv[i], resolved, sizeof(resolved)) != 0) {
        fprintf(stderr, "vtrace_darwin: cannot find program '%s'\n", argv[i]);
        return 127;
    }

    char **guest_argv = &argv[i];
    if (override_argv0) guest_argv[0] = (char *)override_argv0;

    uint64_t entry_pc = 0, initial_sp = 0, main_header = 0;
    if (vtrace_load_program(resolved, argc - i, guest_argv, envp,
                            &entry_pc, &initial_sp, &main_header) != 0) {
        fprintf(stderr, "vtrace_darwin: failed to load '%s'\n", resolved);
        return 1;
    }
    g_vtrace.main_header = main_header;
    g_vtrace.dyld_entry = entry_pc;
    g_vtrace.initial_sp = initial_sp;

    if (record_path) {
        if (!g_vtrace.opts.use_hv) {
            fputs("vtrace_darwin: --record requires --engine hv\n", stderr);
            return 2;
        }
        int fd;
        int error = record_file_create(record_path, 1, 0, &fd);
        if (error) {
            fprintf(stderr, "vtrace_darwin: cannot create recording (%s)\n", strerror(error));
            return 1;
        }
        g_vtrace.opts.record = record_file_map(fd);
        close(fd);
        if (!g_vtrace.opts.record) return 1;
    }
    if (g_vtrace.opts.use_hv) vtrace_hv_run(entry_pc, initial_sp);

    if (vtrace_dbt_init(g_vtrace.opts.gdb_port) != 0) {
        fprintf(stderr, "vtrace_darwin: failed to initialize DBT runtime\n");
        return 1;
    }

    vtrace_dbt_run(entry_pc, initial_sp);
}
