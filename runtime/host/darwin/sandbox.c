// macOS non-privileged Seatbelt user-mode sandbox (core/host_sandbox.h, refactor/45-sandbox.md).
// Enforces a `(version 1) (deny default)` SBPL profile on macOS workers (including Apple Silicon
// Hypervisor.framework workers and Rosetta x86-64 workers) when not already inside an App Sandbox
// container and when --unsafe is not set.

#include "core/host_sandbox.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// libSystem Seatbelt entry points (stable across macOS 10.5..26; declared directly to avoid SDK
// deprecation warnings under -Werror).
extern int sandbox_init_with_parameters(const char *profile, uint64_t flags, const char *const parameters[],
                                        char **errorbuf);
extern void sandbox_free_error(char *errorbuf);
extern int sandbox_check(pid_t pid, const char *operation, int type, ...);

static int append_str(char **buf, size_t *len, size_t *cap, const char *s) {
    size_t n = strlen(s);
    if (*len + n + 1 > *cap) {
        size_t ncap = *cap ? *cap * 2 : 2048;
        while (ncap < *len + n + 1) ncap *= 2;
        char *grown = realloc(*buf, ncap);
        if (!grown) return -1;
        *buf = grown;
        *cap = ncap;
    }
    memcpy(*buf + *len, s, n + 1);
    *len += n;
    return 0;
}

static int append_escaped_path_rule(char **buf, size_t *len, size_t *cap, const char *op, const char *path) {
    if (!path || !*path) return 0;
    if (append_str(buf, len, cap, "(allow ") || append_str(buf, len, cap, op) ||
        append_str(buf, len, cap, " (subpath \""))
        return -1;
    for (const char *p = path; *p; ++p) {
        if ((unsigned char)*p < 0x20 || *p == 0x7f) return -1; // reject control chars (SBPL injection defense)
        char esc[3] = {*p, 0, 0};
        if (*p == '\\' || *p == '"') {
            esc[0] = '\\';
            esc[1] = *p;
        }
        if (append_str(buf, len, cap, esc)) return -1;
    }
    return append_str(buf, len, cap, "\"))\n");
}

int host_sandbox_enter(const HostSandboxPolicy *policy) {
    if (!policy) return 0;
    // If already confined (e.g. ELFRuntimeWorker.app App Sandbox bundle), do not stack a second
    // Seatbelt profile (macOS forbids nested sandbox_init calls).
    if (sandbox_check(getpid(), NULL, 0) > 0) return 0;

    char *profile = NULL;
    size_t len = 0, cap = 0;
    int err = 0;
    // Deny-by-default base profile: workers receive mounted root/dirs as pre-opened directory fds
    // from the launcher, so arbitrary host paths (~/.ssh, ~/Documents, Keychain, etc.) stay denied.
    err |= append_str(&profile, &len, &cap,
                      "(version 1)\n"
                      "(deny default)\n"
                      "(allow process-fork)\n"
                      "(allow process-info-pidinfo (target self))\n"
                      "(allow signal (target self))\n"
                      "(allow sysctl-read)\n"
                      "(allow file-read-metadata)\n"
                      "(allow file-read* (literal \"/dev/null\") (literal \"/dev/urandom\") (literal \"/dev/random\"))\n"
                      "(allow file-write* (literal \"/dev/null\"))\n"
                      "(allow file-read* file-write* (regex #\"^/(private/)?tmp/vmia-tmpfs\\.\"))\n"
                      "(allow file-read* (subpath \"/System/Library\") (subpath \"/usr/lib\") (subpath \"/Library/Apple\"))\n"
                      "(allow file-ioctl)\n");
    if (policy->allow_hypervisor) {
        // Restrict IOKit strictly to AppleHVClient; do NOT grant broad mach-lookup (which would
        // expose Keychain, Pasteboard, and LaunchServices to a compromised worker).
        err |= append_str(&profile, &len, &cap,
                          "(allow iokit-open (iokit-user-client-class \"AppleHVClient\"))\n");
    }
    if (policy->allow_network) {
        // Allow IP networking only (not arbitrary host AF_UNIX sockets such as ssh-agent/docker.sock).
        err |= append_str(&profile, &len, &cap,
                          "(allow network-outbound (remote ip))\n"
                          "(allow network-inbound (local ip))\n"
                          "(allow network-bind (local ip))\n");
    }
    for (size_t i = 0; !err && i < policy->read_count; ++i)
        err |= append_escaped_path_rule(&profile, &len, &cap, "file-read*", policy->read_paths[i]);
    for (size_t i = 0; !err && i < policy->write_count; ++i) {
        err |= append_escaped_path_rule(&profile, &len, &cap, "file-read*", policy->write_paths[i]);
        err |= append_escaped_path_rule(&profile, &len, &cap, "file-write*", policy->write_paths[i]);
    }
    if (err) {
        free(profile);
        errno = ENOMEM;
        return -1;
    }

    char *errorbuf = NULL;
    int rc = sandbox_init_with_parameters(profile, 0, NULL, &errorbuf);
    free(profile);
    if (rc != 0) {
        if (errorbuf) {
            fprintf(stderr, "vmia: darwin sandbox_init failed: %s\n", errorbuf);
            sandbox_free_error(errorbuf);
        }
        errno = EPERM;
        return -1;
    }
    return 0;
}
