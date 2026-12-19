#include "core/task/sys_exec.h"
#include "core/fs/binfmt_misc.h"
#include "core/task/task.h"
#include "core/instance/instance.h"
#include "core/instance/instance_limits.h"
#include "core/linux_errno.h"
#include "core/guest.h"
#include "core/fd/sys_file.h"
#include "core/task/sys_cred.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef HOST_EXEC_ARG_BYTES
#define HOST_EXEC_ARG_BYTES (2u << 20)
#endif

enum {
    // Linux's limits: how many "#!" interpreters may follow one another (BINPRM_MAX_RECURSION),
    // and the bytes of the "#!" line it reads (BINPRM_BUF_SIZE).
    SCRIPT_DEPTH = 4,
    SCRIPT_LINE = 256,
    // What execve copies from the guest: Linux allows a quarter of the stack limit, 2 MiB with the
    // usual 8 MiB (hosts with tight RAM can override via HOST_EXEC_ARG_BYTES).
    ARGUMENT_BYTES = HOST_EXEC_ARG_BYTES,
    ARGUMENT_SLOTS = ARGUMENT_BYTES / 8,
};

int kernel_exec_shebang(const char *head, size_t size, char interpreter[256], char argument[256], int *has_argument) {
    if (size < 3 || head[0] != '#' || head[1] != '!') return 0;
    char line[SCRIPT_LINE];
    size_t length = size < sizeof(line) - 1 ? size : sizeof(line) - 1;
    memcpy(line, head, length);
    line[length] = 0;
    char *end = memchr(line, '\n', length);
    if (end) *end = 0;
    length = strlen(line);
    while (length > 2 && (line[length - 1] == '\r' || line[length - 1] == ' ' || line[length - 1] == '\t'))
        line[--length] = 0;
    char *start = line + 2;
    while (*start == ' ' || *start == '\t') ++start;
    char *stop = start;
    while (*stop && *stop != ' ' && *stop != '\t') ++stop;
    size_t name = (size_t)(stop - start);
    if (!name || name >= 256) return 0;
    memcpy(interpreter, start, name);
    interpreter[name] = 0;
    while (*stop == ' ' || *stop == '\t') ++stop;
    // The rest of the line is one argument, spaces and all, as on Linux.
    *has_argument = *stop != 0;
    if (*has_argument) {
        size_t rest = strlen(stop);
        if (rest > 255) rest = 255;
        memcpy(argument, stop, rest);
        argument[rest] = 0;
    }
    return 1;
}

static void free_vector(char **vector) {
    if (!vector) return;
    for (char **item = vector; *item; ++item) free(*item);
    free(vector);
}

void kernel_exec_release(KernelExec *exec) {
    kernel_file_bytes_release(&exec->contents);
    if (exec->file) guest_file_release(exec->file);
    free_vector(exec->argv);
    free_vector(exec->envp);
    *exec = (KernelExec){0};
}

// A NULL-terminated copy of `count` strings, the first `skip` of them left out.
static char **copy_vector(size_t count, char *const strings[], size_t skip) {
    if (skip > count) skip = count;
    char **vector = calloc(count - skip + 1, sizeof(*vector));
    if (!vector) return NULL;
    for (size_t i = skip; i < count; ++i) {
        if (!(vector[i - skip] = strdup(strings[i]))) {
            free_vector(vector);
            return NULL;
        }
    }
    return vector;
}

// Puts `front` before the arguments, dropping the first `drop` of them.
static int prepend(KernelExec *exec, size_t count, char *const front[], size_t drop) {
    if (drop > exec->argc) drop = exec->argc;
    char **vector = calloc(count + exec->argc - drop + 1, sizeof(*vector));
    if (!vector) return -LINUX_ENOMEM;
    for (size_t i = 0; i < count; ++i) {
        if (!(vector[i] = strdup(front[i]))) {
            free_vector(vector);
            return -LINUX_ENOMEM;
        }
    }
    for (size_t i = drop; i < exec->argc; ++i) vector[count + i - drop] = exec->argv[i];
    for (size_t i = 0; i < drop; ++i) free(exec->argv[i]);
    free(exec->argv);
    exec->argv = vector;
    exec->argc = count + exec->argc - drop;
    return 0;
}

// get_file_caps: the capabilities of the ELF file exec->file, read only where they may count (the
// instance honors set-ID bits and file capabilities, and the mount is not nosuid), and whether
// execve may go on with them. 0, or the error execve fails with: -LINUX_EINVAL for a value Linux
// cannot read, -LINUX_EPERM for capabilities the bounding set withholds from a program that relies
// on its effective bit. Linux fails on any other error reading the attribute too; here the host's
// errors (a file whose attribute the host cannot read) leave the file without capabilities.
static int exec_caps(KernelExec *exec) {
    exec->has_caps = 0;
    if (!kernel_identity()->allow_setuid || exec->nosuid) return 0;
    const GuestFdResource *resource = guest_file_resource(exec->file);
    unsigned char value[64];
    int64_t got = -LINUX_EOPNOTSUPP;
    if (resource && resource->ops && resource->ops->getxattr)
        got = resource->ops->getxattr(resource->metadata, KERNEL_FILE_CAPS_XATTR, value, sizeof(value));
    else if (resource && resource->ops && resource->ops->xattr)
        got = resource->ops->xattr(resource->metadata, KXATTR_GET, KERNEL_FILE_CAPS_XATTR, value, sizeof(value), 0);
    if (got == -LINUX_ERANGE) return -LINUX_EINVAL; // larger than any revision
    if (got < 0) return 0;
    int owned = kernel_cred_file_caps(kernel_current, value, (size_t)got, &exec->caps);
    if (owned <= 0) return owned;
    exec->has_caps = 1;
    KernelStat status;
    if (kernel_file_stat(exec->file, &status)) return 0;
    return kernel_cred_exec_check(kernel_current, &status, exec->nosuid, &exec->caps);
}

// Reads the file at exec->path, or exec->file when it is already open, then each "#!"
// interpreter in turn, until a binary. Authorize the retained file before reading it.
static int load(KernelFiles *files, KernelExec *exec) {
    char current[KERNEL_PATH_MAX];
    strcpy(current, exec->path);
    for (int depth = 0;; ++depth) {
        int opened = !exec->file;
        int error = opened ? kernel_files_open(files, current, KOPEN_RDONLY, &exec->file) : 0;
        uint16_t release_policy = 0;
        if (!error) error = kernel_files_check_exec(files, exec->file, depth != 0, &release_policy);
        if (!error) error = kernel_file_load(exec->file, &exec->contents);
        if (error) return error;
        if (kernel_path_normalize(files->fs->cwd.path, current, exec->program,
                                  sizeof(exec->program), NULL))
            return -LINUX_ENAMETOOLONG;
        char interpreter[256], argument[256];
        int has_argument = 0;
        uint32_t bm_flags = 0;
        KernelBinfmtMisc *bm = (kernel_current && kernel_current->process && kernel_current->process->instance)
                                   ? kernel_current->process->instance->binfmt
                                   : NULL;
        int matched_bm = bm && kernel_binfmt_match(bm, current, exec->contents.data, exec->contents.size,
                                                   interpreter, &bm_flags);
        if (!matched_bm &&
            !kernel_exec_shebang((const char *)exec->contents.data, exec->contents.size, interpreter, argument,
                                 &has_argument)) {
            exec->darwin_release_policy = release_policy;
            exec->nosuid = (kernel_files_mount_flags(files, guest_file_resource(exec->file)) & KERNEL_MOUNT_NOSUID) != 0;
            if ((error = exec_caps(exec))) return error;
            // A file opened here is named as Linux names it, by the path its links lead to: that of
            // /bin/busybox for /bin/sh, of the program itself for /proc/self/exe.
            char named[KERNEL_PATH_MAX];
            if (opened && !kernel_files_describe_file(files, guest_file_resource(exec->file), named, sizeof(named)))
                strcpy(exec->program, named);
            return 0;
        }
        if (depth == SCRIPT_DEPTH) return -LINUX_ELOOP;
        // argv[0] gives way to the interpreter, its argument (for #!) and the target path,
        // unless binfmt_misc 'P' (preserve argv[0]) is set.
        char *front[3] = {interpreter};
        size_t count = 1;
        if (!matched_bm && has_argument) front[count++] = argument;
        front[count++] = current;
        size_t drop = (matched_bm && (bm_flags & KERNEL_BINFMT_PRESERVE_ARGV0)) ? 0 : 1;
        if ((error = prepend(exec, count, front, drop))) return error;
        kernel_file_bytes_release(&exec->contents);
        guest_file_release(exec->file);
        exec->file = NULL;
        strcpy(current, interpreter);
    }
}

int kernel_exec_open(KernelFiles *files, const char *path, size_t argc, char *const argv[], size_t envc,
                     char *const envp[], KernelExec *out) {
    return kernel_exec_file(files, NULL, path, argc, argv, envc, envp, out);
}

int kernel_exec_search(KernelFiles *files, const char *name, size_t argc, char *const argv[], size_t envc,
                       char *const envp[], KernelExec *out) {
    if (!*name) return -LINUX_ENOENT;
    if (strchr(name, '/')) return kernel_exec_open(files, name, argc, argv, envc, envp, out);
    const char *search = "/bin:/usr/bin";
    for (size_t i = 0; i < envc; ++i)
        if (!strncmp(envp[i], "PATH=", 5)) {
            search = envp[i] + 5;
            break;
        }
    // As execvp: a directory that does not hold the name, or that cannot be searched, is passed
    // over; EACCES is the answer when no directory had it and one refused.
    int denied = 0;
    for (const char *directory = search;;) {
        size_t length = strcspn(directory, ":");
        char candidate[KERNEL_PATH_MAX];
        int size = snprintf(candidate, sizeof(candidate), "%.*s%s%s", (int)length, directory, length ? "/" : "", name);
        if (size > 0 && (size_t)size < sizeof(candidate)) {
            int error = kernel_exec_open(files, candidate, argc, argv, envc, envp, out);
            if (!error) return 0;
            if (error == -LINUX_EACCES) denied = 1;
            else if (error != -LINUX_ENOENT && error != -LINUX_ENOTDIR) return error;
        }
        if (!directory[length]) break;
        directory += length + 1;
    }
    return denied ? -LINUX_EACCES : -LINUX_ENOENT;
}

int kernel_exec_file(KernelFiles *files, GuestFileDescription *file, const char *path, size_t argc,
                     char *const argv[], size_t envc, char *const envp[], KernelExec *out) {
    *out = (KernelExec){.file = file};
    if (strlen(path) >= sizeof(out->path)) {
        kernel_exec_release(out);
        return -LINUX_ENAMETOOLONG;
    }
    strcpy(out->path, path);
    out->argc = argc;
    out->envc = envc;
    int error = (out->argv = copy_vector(argc, argv, 0)) && (out->envp = copy_vector(envc, envp, 0)) ?
        load(files, out) : -LINUX_ENOMEM;
    if (error) kernel_exec_release(out);
    return error;
}

int kernel_exec_copy(KernelFiles *files, const GuestMemory *memory, uint64_t path, uint64_t argv, uint64_t envp,
                     size_t pointer_bytes, KernelExec *out) {
    char name[KERNEL_PATH_MAX];
    int error = guest_copy_string(memory, path, name, sizeof(name));
    if (error) return error;
    if (!*name) return -LINUX_ENOENT;
    char *buffer = malloc(ARGUMENT_BYTES);
    char **arguments = malloc(ARGUMENT_SLOTS * sizeof(*arguments));
    char **environment = malloc(ARGUMENT_SLOTS * sizeof(*environment));
    size_t argc = 0, envc = 0, remaining = ARGUMENT_BYTES;
    char *cursor = buffer;
    error = buffer && arguments && environment ? 0 : -LINUX_ENOMEM;
    if (!error) error = guest_copy_string_vector(memory, argv, pointer_bytes, arguments, ARGUMENT_SLOTS, &cursor, &remaining, &argc);
    if (!error)
        error = guest_copy_string_vector(memory, envp, pointer_bytes, environment, ARGUMENT_SLOTS, &cursor, &remaining, &envc);
    if (!error) {
        const char *oslog = getenv("ELFRUN_OSLOG_STDERR");
        if (oslog && *oslog && (!strcmp(oslog, "*") || strstr(name, oslog)) && envc + 1 < ARGUMENT_SLOTS) {
            int has_var = 0;
            for (size_t i = 0; i < envc; ++i)
                if (!strncmp(environment[i], "ACTIVITY_LOG_STDERR=", 20)) { has_var = 1; break; }
            if (!has_var) environment[envc++] = "ACTIVITY_LOG_STDERR=1";
        }
    }
    if (!error) error = kernel_exec_open(files, name, argc, arguments, envc, environment, out);
    if (linux_trace_mask() & TRACE_CAT_PROC)
        fprintf(stderr, "[trace:proc %d] execve path=\"%s\" argc=%zu -> %d\n",
                kernel_current ? (int)kernel_current->tid : 0, name, argc, error);
    free(environment);
    free(arguments);
    free(buffer);
    return error;
}
