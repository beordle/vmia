// Metadata-only filesystem events from successful Darwin syscalls.
#include "vtrace.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

static int open_log(const char *path, int extra_flags) {
    int fd = open(path, O_WRONLY | O_APPEND | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | extra_flags, 0600);
    if (fd < 0) return -1;

    struct stat status;
    if (fstat(fd, &status) || !S_ISREG(status.st_mode)) {
        close(fd);
        return -1;
    }
    return fd;
}

int vtrace_prepare_audit_log(const char *path, char *absolute) {
    int fd = open_log(path, O_CREAT);
    if (fd < 0) return -1;
    int error = fcntl(fd, F_GETPATH, absolute);
    close(fd);
    return error;
}

static int fd_path(int fd, char out[PATH_MAX]) {
    struct stat status;
    return !fstat(fd, &status) && S_ISREG(status.st_mode) && !fcntl(fd, F_GETPATH, out);
}

static int path_at(int fd, uint64_t address, char out[PATH_MAX]) {
    if (!address) return 0;
    const char *path = (const void *)(uintptr_t)address;
    if (path[0] == '/') return strlcpy(out, path, PATH_MAX) < PATH_MAX;

    char directory[PATH_MAX];
    if (fd == AT_FDCWD) {
        if (!getcwd(directory, sizeof(directory))) return 0;
    } else if (fcntl(fd, F_GETPATH, directory)) {
        return 0;
    }
    int length = snprintf(out, PATH_MAX, "%s/%s", directory, path);
    return length >= 0 && length < PATH_MAX;
}

static void escape_path(const char *path, char out[6 * PATH_MAX]) {
    size_t length = 0;
    for (const unsigned char *at = (const unsigned char *)path; *at; ++at) {
        if (*at == '"' || *at == '\\') out[length++] = '\\';
        if (*at < 0x20) length += (size_t)snprintf(out + length, 7, "\\u%04x", *at);
        else out[length++] = (char)*at;
    }
    out[length] = '\0';
}

void vtrace_audit_file(int64_t number, const uint64_t args[8], uint64_t result) {
    char path[PATH_MAX], destination[PATH_MAX] = {0};
    const char *operation = "write";
    uint64_t bytes = 0;

    switch (number) {
    case SYS_write:
    case SYS_write_nocancel:
    case SYS_writev:
    case SYS_writev_nocancel:
    case SYS_pwrite:
    case SYS_pwrite_nocancel:
    case SYS_pwritev:
    case SYS_pwritev_nocancel:
    case SYS_guarded_write_np:
    case SYS_guarded_pwrite_np:
    case SYS_guarded_writev_np:
        if (!result || !fd_path((int)args[0], path)) return;
        bytes = result;
        break;
    case SYS_open:
    case SYS_open_nocancel:
    case SYS_openat:
    case SYS_openat_nocancel: {
        unsigned flags = (unsigned)args[number == SYS_openat || number == SYS_openat_nocancel ? 2 : 1];
        if (flags & O_TRUNC) operation = "truncate";
        else if (flags & O_CREAT) operation = "open_create";
        else return;
        if (!fd_path((int)result, path)) return;
        break;
    }
    case SYS_truncate:
        operation = "truncate";
        if (!path_at(AT_FDCWD, args[0], path)) return;
        break;
    case SYS_ftruncate:
        operation = "truncate";
        if (!fd_path((int)args[0], path)) return;
        break;
    case SYS_rename:
        operation = "rename";
        if (!path_at(AT_FDCWD, args[0], path) || !path_at(AT_FDCWD, args[1], destination)) return;
        break;
    case SYS_renameat:
    case SYS_renameatx_np:
        operation = "rename";
        if (!path_at((int)args[0], args[1], path) || !path_at((int)args[2], args[3], destination)) return;
        break;
    case SYS_unlink:
        operation = "unlink";
        if (!path_at(AT_FDCWD, args[0], path)) return;
        break;
    case SYS_unlinkat:
        operation = "unlink";
        if (!path_at((int)args[0], args[1], path)) return;
        break;
    default:
        return;
    }

    char source_json[6 * PATH_MAX], destination_json[6 * PATH_MAX];
    escape_path(path, source_json);
    escape_path(destination, destination_json);
    char record[12 * PATH_MAX + 512];
    int length = snprintf(record, sizeof(record),
                          "{\"session\":\"%s\",\"pid\":%d,\"ppid\":%d,\"op\":\"%s\","
                          "\"path\":\"%s\",\"destination\":\"%s\",\"bytes\":%" PRIu64 "}\n",
                          g_vtrace.opts.session, getpid(), getppid(), operation, source_json, destination_json, bytes);
    if (length < 0 || (size_t)length >= sizeof(record)) return;
    // Do not retain a descriptor in the guest's descriptor table between syscalls.
    // One append per event keeps records from separate processes together.
    int fd = open_log(g_vtrace.opts.audit_path, 0);
    ssize_t written = -1;
    if (fd >= 0) {
        do written = write(fd, record, (size_t)length); while (written < 0 && errno == EINTR);
        close(fd);
    }
    if (written != length) {
        fputs("vtrace_darwin: could not append a filesystem event\n", stderr);
        _exit(125);
    }
}
